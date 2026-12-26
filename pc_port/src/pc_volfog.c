/* Game side of the volumetric fog (PsyCross PsyX_volfog.cpp): each frame of
 * play, the camera, where Harry stands and every character's place and speed.
 *
 * World units: the game keeps positions in Q12 metres with Y down; the GTE's
 * world space (GsWSMATRIX) is the same divided by 16, so 256 units a metre.
 * The fog works in metres with Y up. */

#include "game.h"

#include <math.h>
#include <string.h>

#include "bodyprog/bodyprog.h"
#include "bodyprog/map/map.h"
#include "bodyprog/collision/collision.h"
#include <psyq/libgs.h>
#include <PsyX/PsyX_public.h>

#include "pc_config.h"

static float s_prev[1 + NPC_COUNT_MAX][3];
static s32   s_prevChara[1 + NPC_COUNT_MAX];
static int   s_prevValid[1 + NPC_COUNT_MAX];

/* The body's own collision cylinder, so what clears the mist is the body and
 * not a ring around it. Some keyframe tables store it negated; a zero (Harry
 * mid get-up, a character between keyframes) keeps a person's width. */
static float VolFog_Radius(const s_SubCharacter* chara)
{
    float r = fabsf((float)chara->collision.cylinder.radius / 4096.0f);

    if (r < 0.05f)
        return 0.3f;
    return (r > 1.5f) ? 1.5f : r;
}

static void VolFog_ToMetres(const VECTOR3* p, float out[3])
{
    out[0] = (float)p->vx / 4096.0f;
    out[1] = -(float)p->vy / 4096.0f;
    out[2] = (float)p->vz / 4096.0f;
}

/* A body for character slot `slot`, its speed from where it stood last frame.
 * A jump of more than two metres is a teleport or a room change, not speed. */
static void VolFog_Body(int slot, s32 chara, const VECTOR3* pos, float radius, float dt, PsyXVolFogBody* b)
{
    float p[3];
    int   k;

    VolFog_ToMetres(pos, p);
    memcpy(b->pos, p, sizeof(p));
    b->radius = radius;
    b->height = 1.8f;
    b->vel[0] = b->vel[1] = b->vel[2] = 0.0f;
    if (s_prevValid[slot] && s_prevChara[slot] == chara && dt > 0.0f)
    {
        float d2 = 0.0f;

        for (k = 0; k < 3; k++)
            d2 += (p[k] - s_prev[slot][k]) * (p[k] - s_prev[slot][k]);
        if (d2 < 4.0f)
        {
            for (k = 0; k < 3; k++)
                b->vel[k] = (p[k] - s_prev[slot][k]) / dt;
        }
    }
    memcpy(s_prev[slot], p, sizeof(p));
    s_prevChara[slot] = chara;
    s_prevValid[slot] = 1;
}

/* The floor the mist lies on, one metre a cell, from the game's own ground
 * lookup (the one the monsters use to find the floor at a point). A column
 * with no ground loaded yet takes Harry's height and is asked again later.
 * Nearest columns first, a limited number a frame. */
#define GROUND_N      PSYX_VOLFOG_GROUND_N
#define GROUND_BUDGET 96

static float s_ground[GROUND_N * GROUND_N];
static s32   s_groundX[GROUND_N * GROUND_N], s_groundZ[GROUND_N * GROUND_N];
static u8    s_groundState[GROUND_N * GROUND_N]; /* 0 unknown, 1 ground, 2 none yet */
static s32   s_groundMap = -1;
static int   s_groundTick;
static float s_lastCenter[3];
static int   s_running;

static int VolFog_Wrap(int i)
{
    i %= GROUND_N;
    return (i < 0) ? i + GROUND_N : i;
}

static void VolFog_Ground(const float feet[3])
{
    const int cx = (int)floorf(feet[0]), cz = (int)floorf(feet[2]);
    int       budget = GROUND_BUDGET, changed = 0, ring, dx, dz;

    if (s_groundMap != g_SavegamePtr->mapIdx)
    {
        memset(s_groundState, 0, sizeof(s_groundState));
        s_groundMap = g_SavegamePtr->mapIdx;
    }
    s_groundTick = (s_groundTick + 1) % 30;

    for (ring = 0; ring < GROUND_N / 2 && budget > 0; ring++)
    {
        for (dz = -ring; dz <= ring && budget > 0; dz++)
        {
            for (dx = -ring; dx <= ring && budget > 0; dx += ((dz == -ring || dz == ring) ? 1 : 2 * ring))
            {
                const int          ix = cx + dx, iz = cz + dz;
                const int          slot = VolFog_Wrap(iz) * GROUND_N + VolFog_Wrap(ix);
                s_CollisionSurface surf;

                if (s_groundState[slot] != 0 && s_groundX[slot] == ix && s_groundZ[slot] == iz &&
                    (s_groundState[slot] == 1 || s_groundTick != 0))
                    continue;

                Collision_SurfaceGet(&surf, ix * 4096 + 2048, iz * 4096 + 2048);
                s_groundX[slot] = ix;
                s_groundZ[slot] = iz;
                if (surf.groundType == GroundType_Default)
                {
                    s_ground[slot]      = feet[1];
                    s_groundState[slot] = 2;
                }
                else
                {
                    s_ground[slot]      = -(float)surf.groundHeight / 4096.0f;
                    s_groundState[slot] = 1;
                }
                budget--;
                changed = 1;
            }
        }
    }
    if (changed)
    {
        /* The lookup gives the top of whatever is there: a car's roof, the
         * 6 m block a building's footprint reads as. Mist lies on the floor
         * around them, so a column standing more than a metre above its
         * lowest neighbour takes that neighbour's height. A building's inner
         * columns keep their own (their neighbours are as high) and hold no
         * fog below it. Kerbs and stairs rise less than that a metre. */
        static float out[GROUND_N * GROUND_N];
        int          x, z, i, j;

        for (z = 0; z < GROUND_N; z++)
        {
            for (x = 0; x < GROUND_N; x++)
            {
                float lo = s_ground[z * GROUND_N + x];

                for (j = -1; j <= 1; j++)
                {
                    for (i = -1; i <= 1; i++)
                    {
                        const float h = s_ground[VolFog_Wrap(z + j) * GROUND_N + VolFog_Wrap(x + i)];

                        if (h < lo)
                            lo = h;
                    }
                }
                out[z * GROUND_N + x] = (s_ground[z * GROUND_N + x] - lo > 1.0f) ? lo : s_ground[z * GROUND_N + x];
            }
        }
        PsyX_VolFog_Ground(out, 1.0f);
    }
}

/* view = R * gte + T; gte = R^-1 * (view - T); metres = (gte.x, -gte.y, gte.z) / 256. */
static int VolFog_ViewToWorld(float m[12])
{
    double r[3][3], inv[3][3], det;
    int    i, j;

    for (i = 0; i < 3; i++)
        for (j = 0; j < 3; j++)
            r[i][j] = (double)GsWSMATRIX.m[i][j] / 4096.0;
    inv[0][0] = r[1][1] * r[2][2] - r[1][2] * r[2][1];
    inv[0][1] = r[0][2] * r[2][1] - r[0][1] * r[2][2];
    inv[0][2] = r[0][1] * r[1][2] - r[0][2] * r[1][1];
    inv[1][0] = r[1][2] * r[2][0] - r[1][0] * r[2][2];
    inv[1][1] = r[0][0] * r[2][2] - r[0][2] * r[2][0];
    inv[1][2] = r[0][2] * r[1][0] - r[0][0] * r[1][2];
    inv[2][0] = r[1][0] * r[2][1] - r[1][1] * r[2][0];
    inv[2][1] = r[0][1] * r[2][0] - r[0][0] * r[2][1];
    inv[2][2] = r[0][0] * r[1][1] - r[0][1] * r[1][0];
    det       = r[0][0] * inv[0][0] + r[0][1] * inv[1][0] + r[0][2] * inv[2][0];
    if (fabs(det) < 1e-9)
        return 0;
    for (i = 0; i < 3; i++)
    {
        const double s = ((i == 1) ? -1.0 : 1.0) / (256.0 * det);
        double       t = 0.0;

        for (j = 0; j < 3; j++)
        {
            m[i * 4 + j] = (float)(inv[i][j] * s);
            t           -= inv[i][j] * s * (double)GsWSMATRIX.t[j];
        }
        m[i * 4 + 3] = (float)t;
    }
    return 1;
}

/* Where the fog runs, and how thick, goes by the light, not by indoors or out:
 * - lit places (the streets by day, a lit interior such as the police
 *   station): Volumetric Fog, at its intensity, standing in for the game's
 *   fog (switched off). On a street that needs World Visibility on; with it
 *   off the game's fog stays there and the volumetric fog lies on top. A lit
 *   interior always switches it off: both together read far too thick in a
 *   room (the Levin house), and the volumetric fog alone at 100% looks like
 *   the original fog there. A lit interior also needs
 *   vol_fog_indoor (on by default, console only);
 * - dark places, which are the rooms the game itself lets the flashlight be
 *   used in (the town at night, the school, the infirmary): Volumetric Fog at
 *   Night, off by default, at its own intensity, where 100%
 *   is a tenth of the lit fog's thickness. There the game's black fog is the
 *   darkness itself and stays: without it the distance it hides would show.
 * Indoors is the cell under Harry (Pc_PlayerOutdoors), so the cafe and the
 * Levin house, hosted inside street maps, count as indoors. */
extern int   g_PsxUsePgxp;
extern int   Pc_PlayerOutdoors(void);

#define VOLFOG_NIGHT_SCALE 0.1f
/* Lying on the game's fog (a street with World Visibility off), the two add up:
 * at the full intensity the street went far thicker than the original fog.
 * A quarter of it there reads as the original fog with a light haze on top
 * (map0_s00, fog strength 1.0); standing in for that fog it stays at full. */
#define VOLFOG_ON_GAME_FOG_SCALE 0.25f

/* Set from the room's lighting preset (map_effects.c): its fog is black. */
int g_PcDarkPreset = 0;

/* The flashlight test alone called the scripted dark scenes lit: they set one
 * black-fog preset for both flashlight states (the end of the intro alley, from
 * the lighter on), so they got the daytime fog. Black fog alone calls rooms
 * such as the infirmary lit, so either one makes a room dark. */
static int VolFog_Dark(void)
{
    return !g_SysWork.field_2388.isFlashlightUnavailable_16 || g_PcDarkPreset;
}

void Pc_VolFog_FrameUpdate(void)
{
    extern int     g_PcWorldDrawnThisFrame;
    PsyXVolFogBody bodies[PSYX_VOLFOG_MAX_BODIES];
    float          m[12], center[3];
    float          dt = (float)g_DeltaTime / 4096.0f;
    int            n = 0, i;

    {
        const int dark = VolFog_Dark();

        g_PsyX_VolFogSetting  = g_PcConfig.volFog;
        /* Kept out of the final boss arena (map7_s03), where it broke the fight's look. */
        g_PsyX_VolFog         = g_PcConfig.volFog && g_SavegamePtr->mapIdx != MapIdx_MAP7_S03 &&
                                (dark ? g_PcConfig.volFogNight : (g_PcConfig.volFogIndoor || Pc_PlayerOutdoors()));
        g_PsyX_VolFogDensity  = dark ? g_PcConfig.volFogNightDensity * VOLFOG_NIGHT_SCALE : g_PcConfig.volFogDensity;
        g_PsyX_VolFogTakeover = g_PsyX_VolFog && !dark && (g_PcConfig.worldVisibility || !Pc_PlayerOutdoors()) &&
                                PsyX_VolFog_Supported() && g_PsxUsePgxp;
        if (!dark && !g_PsyX_VolFogTakeover)
            g_PsyX_VolFogDensity *= VOLFOG_ON_GAME_FOG_SCALE;
    }
    extern int g_PcNightmareAtmos;
    if (!g_PsyX_VolFog || !PsyX_VolFog_Supported() ||
        (g_GameWork.gameState != GameState_InGame &&
         !(g_PcNightmareAtmos && g_GameWork.gameState == GameState_MapEvent)) ||
        !g_PcWorldDrawnThisFrame || !VolFog_ViewToWorld(m))
    {
        memset(s_prevValid, 0, sizeof(s_prevValid));
        s_running = 0;
        return;
    }

    VolFog_Body(0, g_SysWork.playerWork.player.model.charaId, &g_SysWork.playerWork.player.position,
                VolFog_Radius(&g_SysWork.playerWork.player), dt,
                &bodies[0]);
    memcpy(center, bodies[0].pos, sizeof(center));
    /* The fog is still laid out around Harry; he just stops being one of the
     * bodies that push it. */
    if (g_PcConfig.volFogPlayerWake)
        n = 1;
    /* A room change moves Harry metres in a frame, often onto ground the last
     * room used at another height (another floor, an interior laid over the
     * street). The floor map kept the old heights and the grid the old fog,
     * and the last room stood in the haze as a silhouette: both start over,
     * as they do when the fog comes back after being off. */
    {
        const float dx = center[0] - s_lastCenter[0], dy = center[1] - s_lastCenter[1], dz = center[2] - s_lastCenter[2];

        if (!s_running || dx * dx + dz * dz > 9.0f || dy * dy > 2.25f)
        {
            memset(s_groundState, 0, sizeof(s_groundState));
            PsyX_VolFog_Reset();
        }
        memcpy(s_lastCenter, center, sizeof(s_lastCenter));
        s_running = 1;
    }
    VolFog_Ground(center);
    for (i = 0; i < NPC_COUNT_MAX; i++)
    {
        s_SubCharacter* npc = &g_SysWork.npcs[i];

        if (npc->model.charaId == Chara_None)
        {
            s_prevValid[1 + i] = 0;
            continue;
        }
        if (n < PSYX_VOLFOG_MAX_BODIES)
            VolFog_Body(1 + i, npc->model.charaId, &npc->position, VolFog_Radius(npc), dt, &bodies[n++]);
    }
    PsyX_VolFog_Frame(m, center, dt, bodies, n);
}
