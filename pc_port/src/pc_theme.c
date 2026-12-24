/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Seasonal themes (online build).
 *
 * A theme is a pack of small models (tools/theme_bake.py) plus one text file
 * of placements per map. The models are drawn as ordinary textured triangles
 * in the world's ordering table, the way the wide character drawer emits its
 * own: so they sort, fog and take the flashlight like everything around them.
 * Nothing here is known to collision, the hit tests or the co-op sync. */

#include "game.h"
#include "inline_no_dmpsx.h"

#include <psyq/gtemac.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#include "bodyprog/bodyprog.h"
#include "bodyprog/math/arithmetic.h"
#include "bodyprog/math/math.h"
#include "bodyprog/gfx/world.h"
#include "bodyprog/view/vw_calc.h"

#include "hires_override.h"
#include "map_registry.h"
#include "pc_config.h"
#include "pc_theme.h"
#include "sh_log.h"
#include "stb_image.h"

extern s_WorldEnvWork g_WorldEnvWork;
extern int            g_PsyX_EmissiveDraw;
extern float          g_PsyX_FogStrength;
extern void           PsyX_SetNextPrimSzActor(unsigned short s0, unsigned short s1, unsigned short s2,
                                              unsigned short s3, int n);
extern PACKET*        Pc_PacketBuf_End(void);
extern void           Shadow_Copy(void* dst, const void* src);
extern void           Pc_Lights_ThemeClear(void);
extern void           Pc_Lights_ThemeAdd(float x, float y, float z, float reachMetres, float r, float g, float b);

static void Theme_MkDir(const char* p)
{
#ifdef _WIN32
    _mkdir(p);
#else
    mkdir(p, 0755);
#endif
}

/* ---- the pack ---------------------------------------------------------- */

#define THEME_MAGIC 0x48544853u /* "SHTH" */

typedef struct
{
    char  name[32];
    u32   vertOff, vertCount;
    u32   triOff, triCount;
    u32   pngOff, pngSize;
    s16   radius, top; /* Q8 */
    float lightHeight, lightReach, lightR, lightG, lightB;
} ThemeProp;

typedef struct
{
    s16 x, y, z;
    u8  shade, pad;
} ThemeVert;

typedef struct
{
    u16 i[3];
    u8  uv[6];
    u8  flags; /* 1 = a light: drawn at full brightness, its texels glow */
    u8  pad;
} ThemeTri;

/* Four pool slots of sixteen rows: one row per model that has been drawn. They
 * sit above the chara range, so a map load does not free them. */
#define THEME_SLOT_BASE 500
#define THEME_ROWS      64
#define THEME_VERT_MAX  4096
#define THEME_OT_SHIFT  1 /* what world objects and characters pass */
#define THEME_BOUND     1024
#define THEME_EMIS      (1 + 10)

static unsigned char* s_pack;
static u32            s_packSize;
static u32            s_propCount;
static const ThemeProp* s_props;
static int            s_packTried;
static signed char*   s_rowOf;    /* per prop: its texture row, -1 none yet, -2 failed */
static int            s_rowsUsed;

static const char* Theme_Name(void)
{
    return "winter";
}

static int Theme_LoadPack(void)
{
    char  path[256];
    FILE* f;
    long  size;

    if (s_pack != NULL) return 1;
    if (s_packTried) return 0;
    s_packTried = 1;
    snprintf(path, sizeof(path), "gamedata/theme/%s.shtheme", Theme_Name());
    f = fopen(path, "rb");
    if (f == NULL)
    {
        SH_DBG("[THEME] %s not found: no theme props", path);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    s_pack = (size > 12) ? (unsigned char*)malloc((size_t)size) : NULL;
    if (s_pack == NULL || fread(s_pack, 1, (size_t)size, f) != (size_t)size || *(u32*)s_pack != THEME_MAGIC ||
        *(u32*)(s_pack + 4) != 1u)
    {
        fclose(f);
        free(s_pack);
        s_pack = NULL;
        SH_DBG("[THEME] %s unreadable", path);
        return 0;
    }
    fclose(f);
    s_packSize  = (u32)size;
    s_propCount = *(u32*)(s_pack + 8);
    if (12u + s_propCount * sizeof(ThemeProp) > s_packSize)
    {
        free(s_pack);
        s_pack = NULL;
        return 0;
    }
    s_props = (const ThemeProp*)(s_pack + 12);
    s_rowOf = (signed char*)malloc(s_propCount);
    memset(s_rowOf, -1, s_propCount);
    SH_DBG("[THEME] %s: %u props", path, (unsigned)s_propCount);
    return 1;
}

static int Theme_PropByName(const char* name)
{
    u32 i;
    for (i = 0; i < s_propCount; i++)
    {
        if (strncmp(s_props[i].name, name, sizeof(s_props[i].name)) == 0) return (int)i;
    }
    return -1;
}

static int Theme_PropOk(int p)
{
    const ThemeProp* e;
    if (p < 0 || (u32)p >= s_propCount) return 0;
    e = &s_props[p];
    return e->vertCount > 0 && e->vertCount <= THEME_VERT_MAX && e->triCount > 0 &&
           e->vertOff + e->vertCount * sizeof(ThemeVert) <= s_packSize &&
           e->triOff + e->triCount * sizeof(ThemeTri) <= s_packSize && e->pngOff + e->pngSize <= s_packSize;
}

/* The clut word that selects this model's atlas, or 0 while it has none. */
static u16 Theme_PropClut(int p)
{
    int row, slot, sub;

    if (s_rowOf[p] == -2) return 0;
    if (s_rowOf[p] == -1)
    {
        if (s_rowsUsed >= THEME_ROWS)
        {
            s_rowOf[p] = -2;
            SH_DBG("[THEME] no texture row left for '%s'", s_props[p].name);
            return 0;
        }
        s_rowOf[p] = (signed char)s_rowsUsed++;
    }
    row  = s_rowOf[p];
    slot = THEME_SLOT_BASE + row / HIRES_POOL_MAX_ROWS;
    sub  = row % HIRES_POOL_MAX_ROWS;
    if (!HiresOverride_PoolSlotRowLive(slot, sub))
    {
        int            w = 0, h = 0, comp = 0;
        unsigned char* rgba = stbi_load_from_memory(s_pack + s_props[p].pngOff, (int)s_props[p].pngSize, &w, &h, &comp, 4);
        int            rc   = -1;

        if (rgba != NULL)
        {
            rc = HiresOverride_PoolSlotRegisterRGBA(slot, sub, rgba, w, h, 256, 256);
            stbi_image_free(rgba);
        }
        if (rc != 0)
        {
            s_rowOf[p] = -2;
            SH_DBG("[THEME] texture of '%s' did not load", s_props[p].name);
            return 0;
        }
    }
    return (u16)((((HIRES_POOL_CLUT_ROW_BASE + (slot / 64) * HIRES_POOL_MAX_ROWS) + sub) << 6) | (slot % 64));
}

/* ---- when a theme is on ------------------------------------------------- */

/* The date, whatever the player has switched on. */
static int Theme_InSeason(void)
{
    static time_t s_at;
    static int    s_season;
    time_t        now;

    if (g_PcConfig.onlineThemeTest[0] != '\0')
    {
        return strcmp(g_PcConfig.onlineThemeTest, Theme_Name()) == 0;
    }
    if (!g_PcConfig.onlineEnabled) return 0;
    now = time(NULL);
    if (s_at == 0 || now - s_at > 60)
    {
        const struct tm* t = localtime(&now);
        s_at     = now;
        s_season = t != NULL && (t->tm_mon == 11 || (t->tm_mon == 0 && t->tm_mday <= 6));
    }
    return s_season;
}

int Pc_Theme_Active(void)
{
    return g_PcConfig.onlineThemes && Theme_InSeason();
}

/* ---- placements ---------------------------------------------------------- */

typedef struct
{
    int     prop;
    VECTOR3 pos;   /* Q12 */
    s16     yaw;   /* Q12 angle */
    s16     scale; /* Q12 */
    u8      user;  /* from the .user.txt file */
} ThemePlace;

#define THEME_PLACE_MAX 256

static ThemePlace s_places[THEME_PLACE_MAX];
static int        s_placeCount;
static char       s_mapName[32];

static void Theme_ReadFile(const char* path, int user)
{
    char  line[256];
    FILE* f = fopen(path, "r");

    if (f == NULL) return;
    while (fgets(line, sizeof(line), f) != NULL && s_placeCount < THEME_PLACE_MAX)
    {
        char  name[40];
        float x, y, z, yaw = 0.0f, scale = 1.0f;
        int   n, p;

        if (line[0] == '#') continue;
        n = sscanf(line, " %39s %f %f %f %f %f", name, &x, &y, &z, &yaw, &scale);
        if (n < 4) continue;
        p = Theme_PropByName(name);
        if (!Theme_PropOk(p))
        {
            SH_DBG("[THEME] %s: no prop '%s'", path, name);
            continue;
        }
        if (scale < 0.05f) scale = 0.05f;
        if (scale > 7.9f) scale = 7.9f;
        s_places[s_placeCount].prop   = p;
        s_places[s_placeCount].pos.vx = (s32)(x * 4096.0f);
        s_places[s_placeCount].pos.vy = (s32)(y * 4096.0f);
        s_places[s_placeCount].pos.vz = (s32)(z * 4096.0f);
        s_places[s_placeCount].yaw    = (s16)(yaw * 4096.0f / 360.0f);
        s_places[s_placeCount].scale  = (s16)(scale * 4096.0f);
        s_places[s_placeCount].user   = (u8)user;
        s_placeCount++;
    }
    fclose(f);
}

static void Theme_Lights(void)
{
    int i;

    Pc_Lights_ThemeClear();
    if (!Pc_Theme_Active()) return;
    for (i = 0; i < s_placeCount; i++)
    {
        const ThemeProp* e = &s_props[s_places[i].prop];
        float            k = (float)s_places[i].scale / 4096.0f;

        if (e->lightReach <= 0.0f) continue;
        Pc_Lights_ThemeAdd((float)s_places[i].pos.vx / 4096.0f, (float)s_places[i].pos.vy / 4096.0f - e->lightHeight * k,
                           (float)s_places[i].pos.vz / 4096.0f, e->lightReach * k, e->lightR, e->lightG, e->lightB);
    }
}

static void Theme_LoadPlaces(void)
{
    char path[256];

    s_placeCount = 0;
    if (s_mapName[0] == '\0' || !Theme_LoadPack()) return;
    snprintf(path, sizeof(path), "gamedata/theme/%s/%s.txt", Theme_Name(), s_mapName);
    Theme_ReadFile(path, 0);
    snprintf(path, sizeof(path), "gamedata/theme/%s/%s.user.txt", Theme_Name(), s_mapName);
    Theme_ReadFile(path, 1);
    SH_DBG("[THEME] %s: %d props placed", s_mapName, s_placeCount);
    Theme_Lights();
}

void Pc_Theme_OnMapLoad(const char* mapName)
{
    snprintf(s_mapName, sizeof(s_mapName), "%s", mapName != NULL ? mapName : "");
    Theme_LoadPlaces();
}

void Pc_Theme_Refresh(void)
{
    Theme_Lights();
}

/* ---- drawing -------------------------------------------------------------- */

static DVECTOR s_xy[THEME_VERT_MAX + 4];
static s16     s_z[THEME_VERT_MAX + 4];

static u8 Theme_Fog(s32 z)
{
    s32 fb;

    if (!g_WorldEnvWork.isFogEnabled) return 0;
    if (z < (1 << g_WorldEnvWork.fog.depthShift))
    {
        s32 idx = (z << 7) >> g_WorldEnvWork.fog.depthShift;
        if (idx < 0) idx = 0;
        if (idx > 127) idx = 127;
        fb = g_WorldEnvWork.fogRamp[idx];
    }
    else
    {
        fb = 255;
    }
    return (u8)((fb * 127) >> 8);
}

static int Theme_Oob(s32 packed)
{
    s16 x = (s16)(packed & 0xFFFF);
    s16 y = (s16)((packed >> 16) & 0xFFFF);
    return x < -THEME_BOUND || x > THEME_BOUND || y < -THEME_BOUND || y > THEME_BOUND;
}

/* One model through `mat` (model space to screen), into the world's table. */
static void Theme_Emit(int p, MATRIX* mat, GsOT* ot)
{
    const ThemeProp* e     = &s_props[p];
    const ThemeVert* verts = (const ThemeVert*)(s_pack + e->vertOff);
    const ThemeTri*  tris  = (const ThemeTri*)(s_pack + e->triOff);
    const u16        clut  = Theme_PropClut(p);
    POLY_GT3*        poly  = (POLY_GT3*)GsOUT_PACKET_P;
    u8*              end   = (u8*)Pc_PacketBuf_End();
    s32              farcap = Pc_WorldVisCap(g_WorldEnvWork.fog.farDistance);
    s32              amb[3];
    u32              i;

    if (clut == 0) return;
    if (Pc_WholeMapDrawActive()) farcap = 0x7FFFFFFF;

    SetRotMatrix(mat);
    SetTransMatrix(mat);
    for (i = 0; i < e->vertCount; i += 3)
    {
        SVECTOR tri[3];
        u32     j;

        for (j = 0; j < 3; j++)
        {
            const ThemeVert* v = &verts[(i + j < e->vertCount) ? i + j : e->vertCount - 1];
            tri[j].vx  = v->x;
            tri[j].vy  = v->y;
            tri[j].vz  = v->z;
            tri[j].pad = 0;
        }
        gte_ldv3c(tri);
        gte_rtpt();
        gte_FetchScreen0_1_2_XYZ(&s_xy[i], &s_z[i]);
    }

    /* The room's own light level, as the decals and billboards take it, with a
     * floor: a decoration nobody can see is not one. */
    amb[0] = Q12_MULT(g_WorldEnvWork.worldTintColor.r, g_WorldEnvWork.field_20);
    amb[1] = Q12_MULT(g_WorldEnvWork.worldTintColor.g, g_WorldEnvWork.field_20);
    amb[2] = Q12_MULT(g_WorldEnvWork.worldTintColor.b, g_WorldEnvWork.field_20);
    for (i = 0; i < 3; i++)
    {
        if (amb[i] < 44) amb[i] = 44;
        if (amb[i] > 128) amb[i] = 128;
    }

    for (i = 0; i < e->triCount; i++)
    {
        const ThemeTri* t  = &tris[i];
        const u32       c0 = t->i[0], c1 = t->i[1], c2 = t->i[2];
        s32             depth, nearest;
        int             k;

        if (c0 >= e->vertCount || c1 >= e->vertCount || c2 >= e->vertCount) continue;
        if ((u8*)poly + sizeof(POLY_GT3) > end) break;

        depth   = (s_z[c0] + s_z[c1] + s_z[c2] + s_z[c2]) >> 2;
        nearest = MIN(s_z[c0], MIN(s_z[c1], s_z[c2]));
        if (depth <= 0 || nearest <= 0) continue;
        if (farcap < ((g_WorldEnvWork.isFogEnabled && nearest < depth) ? nearest : depth)) continue;
        if (Theme_Oob(*(s32*)&s_xy[c0]) || Theme_Oob(*(s32*)&s_xy[c1]) || Theme_Oob(*(s32*)&s_xy[c2])) continue;

        *(s32*)&poly->x0 = *(s32*)&s_xy[c0];
        *(s32*)&poly->x1 = *(s32*)&s_xy[c1];
        *(s32*)&poly->x2 = *(s32*)&s_xy[c2];
        Shadow_Copy(&poly->x0, &s_xy[c0]);
        Shadow_Copy(&poly->x1, &s_xy[c1]);
        Shadow_Copy(&poly->x2, &s_xy[c2]);

        {
            u8 rgb[3][3];
            for (k = 0; k < 3; k++)
            {
                const s32 sh = verts[t->i[k]].shade;
                const int lit = (t->flags & 1) != 0;
                rgb[k][0] = lit ? 128 : (u8)((amb[0] * sh) >> 7);
                rgb[k][1] = lit ? 128 : (u8)((amb[1] * sh) >> 7);
                rgb[k][2] = lit ? 128 : (u8)((amb[2] * sh) >> 7);
            }
            setRGB0(poly, rgb[0][0], rgb[0][1], rgb[0][2]);
            setRGB1(poly, rgb[1][0], rgb[1][1], rgb[1][2]);
            setRGB2(poly, rgb[2][0], rgb[2][1], rgb[2][2]);
        }
        setPolyGT3(poly);
        poly->u0    = t->uv[0];
        poly->v0    = t->uv[1];
        poly->clut  = clut;
        poly->u1    = t->uv[2];
        poly->v1    = t->uv[3];
        poly->tpage = 0; /* the clut word alone selects a pool slot's texture */
        poly->u2    = t->uv[4];
        poly->v2    = t->uv[5];
        poly->pad2  = (u16)(0x8000u | Theme_Fog(s_z[c0]));
        poly->p1    = Theme_Fog(s_z[c1]);
        poly->p2    = Theme_Fog(s_z[c2]);

        if ((((depth) >> THEME_OT_SHIFT) >> 2) >= ORDERING_TABLE_SIZE)
        {
            depth = (ORDERING_TABLE_SIZE - 1) << (THEME_OT_SHIFT + 2);
        }
        /* Always: nothing sets g_PsxActorDepth around these draws, and an
         * unarmed prim takes the GTE's last SZ, one depth for the whole prop. */
        PsyX_SetNextPrimSzActor((u16)s_z[c0], (u16)s_z[c1], (u16)s_z[c2], (u16)s_z[c2], 3);
        if (t->flags & 1) g_PsyX_EmissiveDraw = THEME_EMIS;
        addPrim(&ot->org[(depth >> THEME_OT_SHIFT) >> 2], poly);
        g_PsyX_EmissiveDraw = 0;
        poly++;
    }
    GsOUT_PACKET_P = (PACKET*)poly;
}

static void Theme_ScaleRot(MATRIX* m, s32 scale)
{
    int r, c;
    if (scale == Q12(1.0f)) return;
    for (r = 0; r < 3; r++)
    {
        for (c = 0; c < 3; c++)
        {
            m->m[r][c] = (s16)(((s32)m->m[r][c] * scale) >> 12);
        }
    }
}

void Pc_Theme_Draw(void* otIn)
{
    GsOT* ot = (GsOT*)otIn;
    s32   farcap;
    int   i;

    if (s_placeCount == 0 || ot == NULL || !Pc_Theme_Active()) return;
    farcap = Pc_WorldVisCap(g_WorldEnvWork.fog.farDistance);

    for (i = 0; i < s_placeCount; i++)
    {
        const ThemePlace* pl = &s_places[i];
        const ThemeProp*  e  = &s_props[pl->prop];
        GsCOORDINATE2     coord;
        SVECTOR           rot;
        MATRIX            world, view;
        s32               reach = ((s32)e->radius * pl->scale) >> 12;
        s32               tall  = ((s32)(-e->top) * pl->scale) >> 12;

        if (tall > reach) reach = tall;
        coord.flg        = false;
        coord.super      = NULL;
        coord.coord.t[0] = Q12_TO_Q8(pl->pos.vx);
        coord.coord.t[1] = Q12_TO_Q8(pl->pos.vy);
        coord.coord.t[2] = Q12_TO_Q8(pl->pos.vz);
        rot.vx           = 0;
        rot.vy           = pl->yaw;
        rot.vz           = 0;
        Math_RotMatrixZxyNeg(&rot, &coord.coord);
        Theme_ScaleRot(&coord.coord, pl->scale);
        Vw_CoordToWorldAndViewMatrices(&coord, &world, &view);

        /* Wholly behind the camera or wholly past what the fog leaves. */
        if (view.t[2] + reach <= 0) continue;
        if (!Pc_WholeMapDrawActive() && view.t[2] - reach > farcap) continue;
        Theme_Emit(pl->prop, &view, ot);
    }
}

/* ---- the hat ---------------------------------------------------------------- */

typedef struct
{
    u8  charaId;
    u8  bone;
    s16 ox, oy, oz; /* Q8, in the head bone's space */
    s16 scale;      /* Q12 */
    s16 pitch;      /* Q12 angle about the bone's x */
} ThemeHat;

/* The eighteen-bone human rig keeps its head at bone 2. */
#define HAT_HUMAN(id) { id, 2, 0, -38, -4, Q12(0.82f), 0 }
#define HAT_NURSE(id) { id, 2, 0, -48, -4, Q12(0.82f), 0 }

static const ThemeHat s_hats[] = {
    HAT_HUMAN(Chara_MonsterCybil), HAT_HUMAN(Chara_Cybil), HAT_HUMAN(Chara_EndingCybil), HAT_HUMAN(Chara_Cheryl),
    HAT_HUMAN(Chara_Dahlia), HAT_HUMAN(Chara_EndingDahlia), HAT_HUMAN(Chara_Lisa), HAT_HUMAN(Chara_BloodyLisa),
    HAT_HUMAN(Chara_Alessa), HAT_HUMAN(Chara_GhostChildAlessa), HAT_HUMAN(Chara_Incubator),
    HAT_HUMAN(Chara_BloodyIncubator), HAT_HUMAN(Chara_Kaufmann), HAT_HUMAN(Chara_EndingKaufmann),
    /* The nurses and doctors are the human rig with four bones more. */
    HAT_NURSE(Chara_PuppetNurse), HAT_NURSE(Chara_DummyNurse), HAT_NURSE(Chara_PuppetDoctor), HAT_NURSE(Chara_DummyDoctor),
    /* The other upright monsters: the bone that stands highest and central in each rig. */
    { Chara_Stalker, 3, 0, -40, 0, Q12(0.75f), 0 },
    { Chara_GreyChild, 3, 0, -40, 0, Q12(0.75f), 0 },
    { Chara_Mumbler, 3, 0, -40, 0, Q12(0.75f), 0 },
    { Chara_LarvalStalker, 2, 0, -30, 0, Q12(0.6f), 0 },
    { Chara_HangedScratcher, 3, 0, -40, 0, Q12(0.82f), 0 },
    { Chara_Romper, 3, 0, -40, 0, Q12(0.9f), 0 },
};

static int s_hatProp = -2;

void Pc_Theme_CharaDraw(int charaId, GsCOORDINATE2* boneCoords)
{
    const ThemeHat* h = NULL;
    MATRIX          world, view, local, out;
    SVECTOR         rot;
    VECTOR          t;
    unsigned        i;

    if (boneCoords == NULL || !g_PcConfig.onlineHats || !Theme_InSeason() || !Theme_LoadPack()) return;
    if (s_hatProp == -2)
    {
        s_hatProp = Theme_PropByName("santa_hat");
        if (!Theme_PropOk(s_hatProp)) s_hatProp = -1;
    }
    if (s_hatProp < 0) return;

    if (g_PcConfig.onlineThemeBones)
    {
        /* Finding a rig's head: every bone's height, a few times per character. */
        static u8 s_seen[Chara_Count];
        if (charaId >= 0 && charaId < Chara_Count && s_seen[charaId] < 3 &&
            g_WorldGfxWork.registeredCharaModels[charaId] != NULL)
        {
            const int n = g_WorldGfxWork.registeredCharaModels[charaId]->skeleton.boneCount;
            int       b;
            s_seen[charaId]++;
            for (b = 0; b < n && b < 40; b++)
            {
                Vw_CoordToWorldAndViewMatrices(&boneCoords[b], &world, &view);
                SH_DBG("[THEME] chara %d bone %d/%d world (%d, %d, %d)", charaId, b, n, (int)world.t[0], (int)world.t[1],
                       (int)world.t[2]);
            }
        }
    }

    for (i = 0; i < sizeof(s_hats) / sizeof(s_hats[0]); i++)
    {
        if (s_hats[i].charaId == charaId)
        {
            h = &s_hats[i];
            break;
        }
    }
    if (g_PcConfig.onlineThemeHat[0] != '\0')
    {
        static ThemeHat s_try;
        static int      s_tryOk = -1;
        if (s_tryOk < 0)
        {
            int v[7];
            s_tryOk = sscanf(g_PcConfig.onlineThemeHat, "%d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7;
            if (s_tryOk)
            {
                s_try.charaId = (u8)v[0];
                s_try.bone    = (u8)v[1];
                s_try.ox      = (s16)v[2];
                s_try.oy      = (s16)v[3];
                s_try.oz      = (s16)v[4];
                s_try.scale   = (s16)(v[5] * 4096 / 100);
                s_try.pitch   = (s16)(v[6] * 4096 / 360);
            }
        }
        if (s_tryOk && s_try.charaId == charaId) h = &s_try;
    }
    if (h == NULL) return;

    Vw_CoordToWorldAndViewMatrices(&boneCoords[h->bone], &world, &view);
    rot.vx = h->pitch;
    rot.vy = 0;
    rot.vz = 0;
    Math_RotMatrixZxyNeg(&rot, &local);
    Theme_ScaleRot(&local, h->scale);
    local.t[0] = h->ox;
    local.t[1] = h->oy;
    local.t[2] = h->oz;
    /* view * local, by hand: the library's compose clamps a translation to 16 bits. */
    MulMatrix0(&view, &local, &out);
    t.vx = local.t[0];
    t.vy = local.t[1];
    t.vz = local.t[2];
    ApplyMatrixLV(&view, &t, &t);
    out.t[0] = view.t[0] + t.vx;
    out.t[1] = view.t[1] + t.vy;
    out.t[2] = view.t[2] + t.vz;
    Theme_Emit(s_hatProp, &out, &g_OrderingTable0[g_ActiveBufferIdx]);
}

/* ---- the placement tool ------------------------------------------------------ */

static int s_toolProp = -1;
static int s_toolYaw;            /* degrees */
static int s_toolScalePct = 100;
static int s_toolLiftCm;         /* above Harry's feet; a counter or shelf has no floor to stand on */

static int Theme_ToolReady(void)
{
    if (!Theme_LoadPack()) return 0;
    if (s_toolProp < 0)
    {
        s_toolProp = Theme_PropByName("christmas_tree_decorated");
        if (s_toolProp < 0) s_toolProp = 0;
    }
    return 1;
}

static void Theme_UserPath(char* out, size_t cap)
{
    snprintf(out, cap, "gamedata/theme/%s/%s.user.txt", Theme_Name(), s_mapName);
}

void Pc_Theme_ToolNextProp(int dir)
{
    if (!Theme_ToolReady()) return;
    do
    {
        s_toolProp = (int)(((u32)s_toolProp + s_propCount + (dir < 0 ? -1 : 1)) % s_propCount);
    } while (!Theme_PropOk(s_toolProp));
    SH_DBG_ECHO("THEME PROP: %s (size %d%%, height %d cm)", s_props[s_toolProp].name, s_toolScalePct, s_toolLiftCm);
}

void Pc_Theme_ToolTurn(void)
{
    s_toolYaw = (s_toolYaw + 45) % 360;
    SH_DBG_ECHO("THEME PROP TURN: Harry's facing + %d degrees", s_toolYaw);
}

void Pc_Theme_ToolScale(void)
{
    static const int steps[] = { 100, 125, 150, 200, 50, 75 };
    unsigned         i;
    for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
    {
        if (steps[i] == s_toolScalePct) break;
    }
    s_toolScalePct = steps[(i + 1) % (sizeof(steps) / sizeof(steps[0]))];
    SH_DBG_ECHO("THEME PROP SIZE: %d%%", s_toolScalePct);
}

void Pc_Theme_ToolLift(int dirCm)
{
    s_toolLiftCm += dirCm;
    if (s_toolLiftCm > 400) s_toolLiftCm = 400;
    if (s_toolLiftCm < -100) s_toolLiftCm = -100;
    SH_DBG_ECHO("THEME PROP HEIGHT: %d cm above Harry's feet", s_toolLiftCm);
}

/* One line into the map's .user.txt, and on screen at once. */
int Pc_Theme_PlaceAt(const char* prop, s32 x, s32 y, s32 z, float yawDeg, float scale)
{
    char  path[256], dir[256];
    FILE* f;

    if (!Theme_LoadPack() || s_mapName[0] == '\0' || !Theme_PropOk(Theme_PropByName(prop))) return 0;
    snprintf(dir, sizeof(dir), "gamedata/theme/%s", Theme_Name());
    Theme_MkDir("gamedata/theme");
    Theme_MkDir(dir);
    Theme_UserPath(path, sizeof(path));
    f = fopen(path, "a");
    if (f == NULL) return 0;
    fprintf(f, "%s %.2f %.2f %.2f %.0f %.2f\n", prop, (float)x / 4096.0f, (float)y / 4096.0f, (float)z / 4096.0f, yawDeg,
            scale);
    fclose(f);
    Theme_LoadPlaces();
    return 1;
}

void Pc_Theme_ToolPlace(void)
{
    const s_SubCharacter* p = &g_SysWork.playerWork.player;
    const s32             y = p->position.vy - (s_toolLiftCm * 4096) / 100;

    if (!Theme_ToolReady() || s_mapName[0] == '\0') return;
    if (!Pc_Theme_PlaceAt(s_props[s_toolProp].name, p->position.vx, y, p->position.vz,
                          (float)p->rotation.vy * 360.0f / 4096.0f + (float)s_toolYaw, (float)s_toolScalePct / 100.0f))
    {
        SH_DBG_ECHO("THEME PROP: cannot write the placement file");
        return;
    }
    SH_DBG_ECHO("THEME PROP PLACED: %s, size %d%%, height %d cm, at (%.1f, %.1f, %.1f) in %s", s_props[s_toolProp].name,
                s_toolScalePct, s_toolLiftCm, (float)p->position.vx / 4096.0f, (float)y / 4096.0f,
                (float)p->position.vz / 4096.0f, s_mapName);
}

/* Only what the tool put down: the shipped file is not rewritten from the game. */
void Pc_Theme_ToolRemoveNearest(void)
{
    const s_SubCharacter* p    = &g_SysWork.playerWork.player;
    int                   best = -1, i, nth = 0, line = 0;
    s64                   bestD = 0;
    static char           keep[THEME_PLACE_MAX][160];
    int                   kept = 0;
    char                  path[256];
    FILE*                 in;
    FILE*                 out;

    for (i = 0; i < s_placeCount; i++)
    {
        const s64 dx = s_places[i].pos.vx - p->position.vx;
        const s64 dz = s_places[i].pos.vz - p->position.vz;
        const s64 d  = dx * dx + dz * dz;
        if (!s_places[i].user) continue;
        if (best < 0 || d < bestD)
        {
            best  = i;
            bestD = d;
        }
    }
    if (best < 0 || bestD > (s64)Q12(6.0f) * Q12(6.0f))
    {
        SH_DBG_ECHO("THEME PROP: none of yours within 6 m");
        return;
    }
    for (i = 0; i < best; i++) nth += s_places[i].user;

    /* Read whole, written back in place: deleting the file and renaming a copy
     * over it lost the file when the rename was refused. */
    Theme_UserPath(path, sizeof(path));
    in = fopen(path, "r");
    if (in == NULL) return;
    while (kept < (int)(sizeof(keep) / sizeof(keep[0])) && fgets(keep[kept], sizeof(keep[0]), in) != NULL)
    {
        char  name[40];
        float a, b, c;
        if (keep[kept][0] != '#' && sscanf(keep[kept], " %39s %f %f %f", name, &a, &b, &c) == 4 &&
            Theme_PropOk(Theme_PropByName(name)))
        {
            if (line++ == nth) continue;
        }
        kept++;
    }
    fclose(in);
    out = fopen(path, "w");
    if (out == NULL) return;
    for (i = 0; i < kept; i++) fputs(keep[i], out);
    fclose(out);
    SH_DBG_ECHO("THEME PROP REMOVED: %s", s_props[s_places[best].prop].name);
    Theme_LoadPlaces();
}
