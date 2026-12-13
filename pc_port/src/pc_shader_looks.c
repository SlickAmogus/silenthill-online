/* The post-process looks: which RetroArch preset (or built-in filter) each
 * post_process value runs, its scanline resolution and the settings the quick
 * menu offers for it. See pc_shader_looks.h. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pc_config.h"
#include "pc_shader_looks.h"
#include "sh_log.h"

extern int  g_cfg_postProcess;
extern int  g_windowHeight;
extern int  GR_RaAvailable(void);
extern void GR_RaSetPreset(const char* path, int inputLines);
extern void GR_RaParamSet(const char* name, float value);
extern int  GR_RaParamFind(const char* name, float* initial, float* mn, float* mx, float* step);
extern void GR_PortSetLook(int look, int lines);
extern void GR_PortParamSet(int slot, float value);

/* How a look takes its scanline resolution. */
enum {
    LN_NONE = 0,
    LN_SHRINK, /* the frame is shrunk to that many lines before the shader */
    LN_GUEST,  /* crt-guest-advanced-hd's own Internal Resolution Y (intres) */
    LN_FAUX    /* res-independent-scanlines' Simulated Image Height (fauxRes) */
};

typedef struct {
    const char* param;
    const char* label;
    const char* link;      /* moved with it, at linkRatio times its value */
    float       linkRatio;
} LookOpt;

typedef struct {
    const char* param;
    float       value;
} LookDefault;

typedef struct {
    const char* label;     /* Options-screen label */
    const char* id;        /* config key part: shader.<id>.<param> */
    const char* preset;    /* under gamedata/shaders/; NULL = built-in only */
    int         builtin;   /* built-in filter run before the preset (0 = none) */
    int         lineMode;  /* LN_* */
    int         lines[3];  /* scanline resolutions offered, first = default; 0 = full */
    LookDefault defs[4];
    LookOpt     opts[PC_SHADER_OPTS];
} Look;

/* 1-8 keep the meaning they had with the built-in filters, so a saved choice
 * moves to the new version of the same look. Vignette, Color Grade and PSX
 * Retro have no better preset and stay built-in. Built-in 9 is Cinematic's
 * grade and vignette without its grain, which the preset adds. */
static const Look s_looks[] = {
    { "Off" },
    { "CRT", "crt", "slang/crt/crt-guest-advanced-hd.slangp", 0, LN_GUEST, { 240, 0 },
      { { "warpX", 0.03f }, { "warpY", 0.04f } },
      { { "maskstr", "Mask Strength" }, { "warpX", "Curvature", "warpY", 4.0f / 3.0f },
        { "glow", "Glow" }, { "brightboost", "Brightness" }, { "addnoised", "Noise" } } },
    { "Scanlines", "scan", "slang/scanlines/res-independent-scanlines.slangp", 0, LN_FAUX, { 240, 480 },
      { { 0 } },
      { { "amp", "Scanline Strength" }, { "mask_weight", "Mask Strength" } } },
    { "Vignette", NULL, NULL, 3 },
    { "Color_Grade", NULL, NULL, 4 },
    { "Film_Grain", "grain", "slang/film/film-grain.slangp", 0, LN_NONE, { 0 },
      { { 0 } },
      { { "GRAIN_AMOUNT", "Grain Amount" }, { "GRAIN_SIZE", "Grain Size" }, { "COLORED", "Coloured Grain" } } },
    { "Sharpen", "sharpen", "slang/sharpen/adaptive-sharpen.slangp", 0, LN_NONE, { 0 },
      { { 0 } },
      { { "CURVE_HEIGHT", "Sharpness" } } },
    { "PSX_Retro", NULL, NULL, 7 },
    { "Cinematic", "cine", "slang/film/film-grain.slangp", 9, LN_NONE, { 0 },
      { { "GRAIN_AMOUNT", 0.015f } },
      { { "GRAIN_AMOUNT", "Grain Amount" }, { "GRAIN_SIZE", "Grain Size" } } },
    { "CRT_Lite", "crtlite", "slang/crt/crt-lottes.slangp", 0, LN_SHRINK, { 240, 480 },
      { { 0 } },
      { { "hardScan", "Scanline Hardness" }, { "warpX", "Curvature", "warpY", 4.0f / 3.0f },
        { "bloomAmount", "Bloom" }, { "brightBoost", "Brightness" } } },
    { "CRT_Royale", "royale", "slang/crt/crt-royale.slangp", 0, LN_SHRINK, { 240, 480 } },
    { "CRT_Curved", "geom", "slang/crt/crt-geom.slangp", 0, LN_SHRINK, { 240, 480 },
      { { 0 } },
      { { "R", "Curvature Radius" }, { "DOTMASK", "Mask Strength" }, { "scanline_weight", "Scanline Weight" } } },
    { "Light_Sharpen", "sharplite", "slang/sharpen/cheap-sharpen.slangp", 0, LN_NONE, { 0 },
      { { 0 } },
      { { "CS_SHARPNESS", "Sharpness" } } },
    { "VHS", "vhs", "slang/vhs/vhs_mpalko.slangp", 0, LN_NONE, { 0 } },
    { "VHS_Soft", "vhssoft", "slang/vhs/gristleVHS.slangp", 0, LN_NONE, { 0 } },
    { "VCR", "vcr", "slang/vhs/ntsc-vcr.slangp", 0, LN_NONE, { 0 },
      { { 0 } },
      { { "magnitude", "Tracking Distortion" }, { "ia_saturation", "Saturation" }, { "ia_GRAIN_STR", "Grain" } } },
    { "PAL_VHS", "palvhs", "slang/vhs/mudlord-pal-vhs.slangp", 0, LN_NONE, { 0 },
      { { 0 } },
      { { "TVNoise", "Signal Noise" }, { "phosphors", "Phosphor Mask" }, { "border", "Border" } } },
};
#define LOOK_COUNT   ((int)(sizeof(s_looks) / sizeof(s_looks[0])))
#define LEGACY_COUNT 9

/* Looks the quick menu shows as one entry with a Type row under it. A look
 * not listed is an entry of its own, named by its label. */
static const struct {
    int         look;
    const char* group;
    const char* type;
} s_groups[] = {
    { 1, "CRT", "Guest Advanced" }, { 9, "CRT", "Lottes" }, { 10, "CRT", "Royale" }, { 11, "CRT", "Curved" },
    { 6, "Sharpen", "Adaptive" }, { 12, "Sharpen", "Light" },
    { 13, "VHS", "Tape" }, { 14, "VHS", "Soft Tape" }, { 15, "VHS", "VCR" }, { 16, "VHS", "PAL" },
};
#define GROUP_COUNT ((int)(sizeof(s_groups) / sizeof(s_groups[0])))

/* Where librashader cannot run, these looks run as single-pass ports of the
 * same presets (PsyX_postport.inc); the others there fall back to one of
 * their group. Param names match the presets', so a saved value carries
 * between the two. Port ids are PsyCross's PORT_*. */
typedef struct {
    const char* param;
    float       def, mn, mx, step;
    int         slot;
} PortParam;

typedef struct {
    int       look;
    int       port;
    PortParam p[8];
} PortLook;

#define PORT_GRAIN_PARAMS                                                                     \
    { { "GRAIN_AMOUNT", 0.02f, 0.01f, 0.2f, 0.01f, 0 }, { "GRAIN_SIZE", 1.6f, 1.5f, 2.5f, 0.1f, 1 }, \
      { "COLORED", 0.0f, 0.0f, 1.0f, 1.0f, 2 } }

static const PortLook s_ports[] = {
    { 9, 1, { { "hardScan", -8.0f, -20.0f, 0.0f, 1.0f, 0 }, { "warpX", 0.031f, 0.0f, 0.125f, 0.01f, 1 },
              { "warpY", 0.041f, 0.0f, 0.125f, 0.01f, 2 }, { "bloomAmount", 0.15f, 0.0f, 1.0f, 0.05f, 3 },
              { "brightBoost", 1.0f, 0.0f, 2.0f, 0.05f, 4 }, { "maskDark", 0.5f, 0.0f, 2.0f, 0.1f, 5 },
              { "maskLight", 1.5f, 0.0f, 2.0f, 0.1f, 6 }, { "shadowMask", 3.0f, 0.0f, 4.0f, 1.0f, 7 } } },
    { 2, 2, { { "amp", 1.25f, 0.0f, 2.0f, 0.05f, 0 }, { "fauxRes", 240.0f, 144.0f, 480.0f, 1.0f, 1 } } },
    { 5, 3, PORT_GRAIN_PARAMS },
    { 8, 3, PORT_GRAIN_PARAMS },
    { 12, 4, { { "CS_SHARPNESS", 0.4f, 0.0f, 1.0f, 0.1f, 0 } } },
    { 16, 5, { { "TVNoise", 1.0f, 0.0f, 1.0f, 1.0f, 0 }, { "phosphors", 1.0f, 0.0f, 1.0f, 1.0f, 1 },
               { "border", 1.0f, 0.0f, 1.0f, 1.0f, 2 } } },
};
#define PORT_LOOKS ((int)(sizeof(s_ports) / sizeof(s_ports[0])))

/* The player's values, from config "shader.<id>.<param>" (param "lines" is
 * the scanline resolution). */
#define MAX_SAVED 96
typedef struct {
    char  id[16];
    char  param[40];
    float value;
} Saved;
static Saved s_saved[MAX_SAVED];
static int   s_savedCount = 0;

static int s_appliedAvail = -1;
static int s_appliedHeight = -1;

enum { MODE_LEGACY = 0, MODE_PRESET, MODE_PORT };

static int look_mode(void)
{
    if (g_PcConfig.postProcessLegacy)
        return MODE_LEGACY;
    return GR_RaAvailable() ? MODE_PRESET : MODE_PORT;
}

static const PortLook* port_find(int idx)
{
    for (int i = 0; i < PORT_LOOKS; i++)
        if (s_ports[i].look == idx)
            return &s_ports[i];
    return NULL;
}

static int look_avail(int idx)
{
    switch (look_mode())
    {
        case MODE_LEGACY: return idx >= 0 && idx < LEGACY_COUNT;
        case MODE_PRESET: return idx >= 0 && idx < LOOK_COUNT;
        default:          return idx >= 0 && idx < LOOK_COUNT && (!s_looks[idx].preset || port_find(idx));
    }
}

static const char* group_of(int idx)
{
    for (int i = 0; i < GROUP_COUNT; i++)
        if (s_groups[i].look == idx)
            return s_groups[i].group;
    return NULL;
}

/* The look that runs for a saved choice: itself, else the first of its group
 * this renderer has (a CRT saved on desktop runs as the ported CRT on Xbox). */
static int look_resolve(int idx)
{
    const char* g;

    if (look_avail(idx))
        return idx;
    g = group_of(idx);
    if (g)
        for (int i = 0; i < GROUP_COUNT; i++)
            if (strcmp(s_groups[i].group, g) == 0 && look_avail(s_groups[i].look))
                return s_groups[i].look;
    return 0;
}

static int cur_idx(void)
{
    return look_resolve(g_PcConfig.postProcess);
}

static const Look* look_cur(void)
{
    if (look_mode() == MODE_LEGACY)
        return NULL;
    return &s_looks[cur_idx()];
}

static const PortParam* port_param(const char* param)
{
    const PortLook* pl = port_find(cur_idx());

    if (pl)
        for (int i = 0; i < 8 && pl->p[i].param; i++)
            if (strcmp(pl->p[i].param, param) == 0)
                return &pl->p[i];
    return NULL;
}

static void param_set(const char* param, float value)
{
    const PortParam* pp;

    if (look_mode() == MODE_PRESET)
        GR_RaParamSet(param, value);
    else if ((pp = port_param(param)) != NULL)
        GR_PortParamSet(pp->slot, value);
}

static int param_find(const char* param, float* initial, float* mn, float* mx, float* step)
{
    const PortParam* pp;

    if (look_mode() == MODE_PRESET)
        return GR_RaParamFind(param, initial, mn, mx, step);
    pp = port_param(param);
    if (!pp)
        return 0;
    if (initial) *initial = pp->def;
    if (mn) *mn = pp->mn;
    if (mx) *mx = pp->mx;
    if (step) *step = pp->step;
    return 1;
}

static Saved* saved_find(const char* id, const char* param)
{
    for (int i = 0; i < s_savedCount; i++)
        if (strcmp(s_saved[i].id, id) == 0 && strcmp(s_saved[i].param, param) == 0)
            return &s_saved[i];
    return NULL;
}

static void saved_set(const char* id, const char* param, float value, int save)
{
    Saved* s = saved_find(id, param);

    if (!s)
    {
        if (s_savedCount == MAX_SAVED)
            return;
        s = &s_saved[s_savedCount++];
        snprintf(s->id, sizeof(s->id), "%s", id);
        snprintf(s->param, sizeof(s->param), "%s", param);
    }
    s->value = value;
    if (save)
    {
        char key[64], val[32];

        snprintf(key, sizeof(key), "shader.%s.%s", id, param);
        snprintf(val, sizeof(val), "%g", value);
        PcConfig_SaveKeyValue(key, val);
    }
}

void PcShaderLooks_ConfigKey(const char* key, const char* value)
{
    char        id[16];
    const char* dot = strchr(key, '.');

    if (!dot || dot - key >= (int)sizeof(id))
        return;
    memcpy(id, key, (size_t)(dot - key));
    id[dot - key] = 0;
    /* An empty value is a setting put back to its default. */
    if (*value)
        saved_set(id, dot + 1, (float)atof(value), 0);
}

static int look_lines(const Look* L)
{
    const Saved* s = saved_find(L->id, "lines");

    if (s)
        for (int i = 0; i < 3 && (i == 0 || L->lines[i]); i++)
            if (L->lines[i] == (int)s->value)
                return (int)s->value;
    return L->lines[0];
}

/* A value the menu shows: the player's, else the look's default, else the
 * preset's own. */
static int look_value(const Look* L, const char* param, float* out)
{
    const Saved* s = saved_find(L->id, param);

    if (s)
    {
        *out = s->value;
        return 1;
    }
    for (int i = 0; i < 4 && L->defs[i].param; i++)
        if (strcmp(L->defs[i].param, param) == 0)
        {
            *out = L->defs[i].value;
            return 1;
        }
    return param_find(param, out, NULL, NULL, NULL);
}

void PcShaderLooks_Apply(void)
{
    const Look* L = look_cur();
    char        path[256];
    int         lines;

    s_appliedAvail = GR_RaAvailable();
    s_appliedHeight = g_windowHeight;
    if (!L)
    {
        int idx = g_PcConfig.postProcess;

        g_cfg_postProcess = (idx >= 0 && idx < LEGACY_COUNT) ? idx : 0;
        GR_RaSetPreset(NULL, 0);
        GR_PortSetLook(0, 0);
        return;
    }
    g_cfg_postProcess = L->builtin;
    if (look_mode() == MODE_PORT)
    {
        const PortLook* pl = port_find(cur_idx());

        GR_RaSetPreset(NULL, 0);
        if (!pl)
        {
            GR_PortSetLook(0, 0);
            return;
        }
        lines = look_lines(L);
        GR_PortSetLook(pl->port, L->lineMode == LN_SHRINK ? lines : 0);
        for (int i = 0; i < 8 && pl->p[i].param; i++)
            GR_PortParamSet(pl->p[i].slot, pl->p[i].def);
        for (int i = 0; i < 4 && L->defs[i].param; i++)
            param_set(L->defs[i].param, L->defs[i].value);
        for (int i = 0; i < s_savedCount; i++)
            if (strcmp(s_saved[i].id, L->id) == 0 && strcmp(s_saved[i].param, "lines") != 0)
                param_set(s_saved[i].param, s_saved[i].value);
        if (L->lineMode == LN_FAUX)
            param_set("fauxRes", (float)(lines > 0 ? lines : 240));
        return;
    }
    GR_PortSetLook(0, 0);
    if (!L->preset)
    {
        GR_RaSetPreset(NULL, 0);
        return;
    }

    lines = look_lines(L);
    snprintf(path, sizeof(path), "gamedata/shaders/%s", L->preset);
    GR_RaSetPreset(path, L->lineMode == LN_SHRINK ? lines : 0);
    for (int i = 0; i < 4 && L->defs[i].param; i++)
        GR_RaParamSet(L->defs[i].param, L->defs[i].value);
    for (int i = 0; i < s_savedCount; i++)
        if (strcmp(s_saved[i].id, L->id) == 0 && strcmp(s_saved[i].param, "lines") != 0)
            GR_RaParamSet(s_saved[i].param, s_saved[i].value);

    if (L->lineMode == LN_GUEST)
    {
        /* intres 1 is the shader's automatic mode, about 224 lines whatever
         * the input; above 1 it divides the input height, in halves. */
        float intres = 0.0f;

        if (lines == 240)
            intres = 1.0f;
        else if (lines > 0 && g_windowHeight > 0)
        {
            intres = floorf((float)g_windowHeight / (float)lines * 2.0f + 0.5f) * 0.5f;
            if (intres < 1.5f)
                intres = 0.0f;
        }
        GR_RaParamSet("intres", intres);
    }
    else if (L->lineMode == LN_FAUX)
        GR_RaParamSet("fauxRes", (float)(lines > 0 ? lines : 240));
}

void PcShaderLooks_Tick(void)
{
    const Look* L;

    if (s_appliedAvail != GR_RaAvailable())
    {
        PcShaderLooks_Apply();
        return;
    }
    L = look_cur();
    if (L && L->lineMode == LN_GUEST && g_windowHeight != s_appliedHeight)
        PcShaderLooks_Apply();
}

int PcShaderLooks_Count(void)
{
    return look_mode() == MODE_LEGACY ? LEGACY_COUNT : LOOK_COUNT;
}

const char* PcShaderLooks_Label(int idx)
{
    if (idx < 0 || idx >= PcShaderLooks_Count())
        return "Off";
    return s_looks[idx].label;
}

void PcShaderLooks_Step(int dir)
{
    const int n = PcShaderLooks_Count();
    char      b[8];
    int       v = g_PcConfig.postProcess;

    if (v < 0 || v >= n)
        v = 0;
    v = look_resolve(v);
    do
        v = (v + dir + n) % n;
    while (!look_avail(v));
    g_PcConfig.postProcess = v;
    snprintf(b, sizeof(b), "%d", v);
    PcConfig_SaveKeyValue("post_process", b);
    PcShaderLooks_Apply();
}

/* The entry look `idx` is shown under, and its name inside it (NULL when the
 * entry has only this look). */
static const char* look_group(int idx, const char** type)
{
    static char name[32];
    int         i, members = 0;
    const char* group = NULL;

    for (i = 0; i < GROUP_COUNT; i++)
        if (s_groups[i].look == idx)
        {
            group = s_groups[i].group;
            if (type)
                *type = s_groups[i].type;
        }
    if (group)
    {
        for (i = 0; i < GROUP_COUNT; i++)
            if (strcmp(s_groups[i].group, group) == 0 && look_avail(s_groups[i].look))
                members++;
        if (members == 1 && type)
            *type = NULL;
        if (members >= 1)
            return group;
    }
    if (type)
        *type = NULL;
    snprintf(name, sizeof(name), "%s", PcShaderLooks_Label(idx));
    for (i = 0; name[i]; i++)
        if (name[i] == '_')
            name[i] = ' ';
    return name;
}

static void look_set(int idx)
{
    char b[8];

    g_PcConfig.postProcess = idx;
    snprintf(b, sizeof(b), "%d", idx);
    PcConfig_SaveKeyValue("post_process", b);
    PcShaderLooks_Apply();
}

/* Next entry: the type last picked in it, else its first look. */
static void group_step(int dir)
{
    const int   n = PcShaderLooks_Count();
    char        cur[32];
    int         idx = cur_idx(), k;

    snprintf(cur, sizeof(cur), "%s", look_group(idx, NULL));
    for (k = 0; k < n; k++)
    {
        idx = (idx + dir + n) % n;
        if (look_avail(idx) && strcmp(look_group(idx, NULL), cur) != 0)
            break;
    }
    {
        char         g[32];
        const Saved* last;

        snprintf(g, sizeof(g), "%s", look_group(idx, NULL));
        /* Stepping back lands on the entry's last look; start it from its first. */
        for (k = 0; k < n; k++)
            if (look_avail(k) && strcmp(look_group(k, NULL), g) == 0)
            {
                idx = k;
                break;
            }
        last = saved_find("type", g);
        if (last && look_avail((int)last->value) && strcmp(look_group((int)last->value, NULL), g) == 0)
            idx = (int)last->value;
    }
    look_set(idx);
}

static void type_step(int dir)
{
    const int n = PcShaderLooks_Count();
    char      g[32];
    int       idx = cur_idx(), k;

    snprintf(g, sizeof(g), "%s", look_group(idx, NULL));
    for (k = 0; k < n; k++)
    {
        idx = (idx + dir + n) % n;
        if (look_avail(idx) && strcmp(look_group(idx, NULL), g) == 0)
            break;
    }
    saved_set("type", g, (float)idx, 1);
    look_set(idx);
}

const char* PcShaderLooks_RowName(int row)
{
    const Look* L = look_cur();
    const char* type;

    if (row == 0)
        return "Post Process";
    if (row == 1)
    {
        look_group(cur_idx(), &type);
        return type ? "Type" : NULL;
    }
    if (!L || !L->preset)
        return NULL;
    if (row == 2)
        return L->lineMode != LN_NONE ? "Scanline Resolution" : NULL;
    if (row < 3 || row >= PC_SHADER_ROWS)
        return NULL;
    if (!L->opts[row - 3].param || (look_mode() == MODE_PORT && !port_param(L->opts[row - 3].param)))
        return NULL;
    return L->opts[row - 3].label;
}

static const char* lines_label(const Look* L, int lines)
{
    if (lines == 0)
        return "Full";
    if (lines == 240)
        return L->lineMode == LN_GUEST ? "Native" : "240 Lines";
    return "480 Lines";
}

const char* PcShaderLooks_RowValue(int row, char* buf, int bufsz)
{
    const Look* L = look_cur();
    const char* type = NULL;
    float       v, mn, mx, step;

    if (!PcShaderLooks_RowName(row))
        return "";
    if (row == 0)
    {
        snprintf(buf, (size_t)bufsz, "%s", look_group(cur_idx(), NULL));
        return buf;
    }
    if (row == 1)
    {
        look_group(cur_idx(), &type);
        return type ? type : "";
    }
    if (row == 2)
        return lines_label(L, look_lines(L));
    if (!param_find(L->opts[row - 3].param, NULL, &mn, &mx, &step) ||
        !look_value(L, L->opts[row - 3].param, &v))
        return "...";
    if (mn == 0.0f && mx == 1.0f && step == 1.0f)
        return v >= 0.5f ? "On" : "Off";
    snprintf(buf, (size_t)bufsz, "%.*f", step >= 1.0f ? 0 : (step >= 0.1f ? 1 : (step >= 0.01f ? 2 : 3)), v);
    return buf;
}

void PcShaderLooks_RowAdjust(int row, int dir)
{
    const Look*    L = look_cur();
    const LookOpt* o;
    float          v, mn, mx, step;

    if (!PcShaderLooks_RowName(row))
        return;
    if (row == 0)
    {
        group_step(dir);
        return;
    }
    if (row == 1)
    {
        type_step(dir);
        return;
    }
    if (row == 2)
    {
        int cur = look_lines(L), i, n = 0;

        while (n < 3 && (n == 0 || L->lines[n]))
            n++;
        for (i = 0; i < n && L->lines[i] != cur; i++)
            ;
        i = (i + dir + n) % n;
        saved_set(L->id, "lines", (float)L->lines[i], 1);
        PcShaderLooks_Apply();
        return;
    }
    o = &L->opts[row - 3];
    if (!param_find(o->param, NULL, &mn, &mx, &step) || !look_value(L, o->param, &v))
        return;
    v += (float)dir * step;
    if (v < mn) v = mn;
    if (v > mx) v = mx;
    /* Steps are decimal; summing floats drifts off them. */
    v = roundf(v / step) * step;
    saved_set(L->id, o->param, v, 1);
    param_set(o->param, v);
    if (o->link)
    {
        saved_set(L->id, o->link, v * o->linkRatio, 1);
        param_set(o->link, v * o->linkRatio);
    }
}

void PcShaderLooks_ResetSettings(void)
{
    const Look* L = look_cur();
    int         i = 0;

    if (!L || !L->id)
        return;
    while (i < s_savedCount)
    {
        if (strcmp(s_saved[i].id, L->id) == 0)
        {
            char key[64];

            snprintf(key, sizeof(key), "shader.%s.%s", s_saved[i].id, s_saved[i].param);
            PcConfig_SaveKeyValue(key, "");
            s_saved[i] = s_saved[--s_savedCount];
        }
        else
            i++;
    }
    PcShaderLooks_Apply();
}
