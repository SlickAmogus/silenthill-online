/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pc_lights.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "game.h"
#include "bodyprog/gfx/world.h"
#include "PsyX/PsyX_public.h"
#include "pc_config.h"
#include "sh_log.h"

extern s_WorldEnvWork g_WorldEnvWork;
extern int g_PsyX_FlashlightActive;

#define MAX_MAP_LIGHTS 512
#define DEG (3.14159265f / 180.0f)

typedef struct
{
    float pos[3]; /* Q8 world units, what the world-to-screen matrix takes */
    float reach;
    float color[3];
} MapLight;

static MapLight s_lights[MAX_MAP_LIGHTS];
static int      s_count;
static float    s_sunDir[3];
static float    s_sunColor[3];
static float    s_sunStrength;
static int      s_sunFromMap;

static void DefaultSun(void)
{
    /* High and off to one side: straight overhead would light every floor
     * head-on and show no relief on it. */
    Pc_Lights_SetSun(35.0f, 50.0f, 1.0f, 0.30f, 0.30f, 0.30f);
    s_sunFromMap = 0;
}

void Pc_Lights_Clear(void)
{
    s_count = 0;
    DefaultSun();
}

void Pc_Lights_Add(float x, float y, float z, float reachMetres, float r, float g, float b)
{
    MapLight* l;

    if (s_count >= MAX_MAP_LIGHTS || reachMetres <= 0.0f)
        return;
    l           = &s_lights[s_count++];
    l->pos[0]   = x * 256.0f;
    l->pos[1]   = y * 256.0f;
    l->pos[2]   = z * 256.0f;
    l->reach    = reachMetres * 256.0f;
    l->color[0] = r;
    l->color[1] = g;
    l->color[2] = b;
}

void Pc_Lights_SetSun(float yawDeg, float pitchDeg, float strength, float r, float g, float b)
{
    float cp = cosf(pitchDeg * DEG);

    s_sunDir[0]   = sinf(yawDeg * DEG) * cp;
    s_sunDir[1]   = -sinf(pitchDeg * DEG);
    s_sunDir[2]   = cosf(yawDeg * DEG) * cp;
    s_sunColor[0] = r;
    s_sunColor[1] = g;
    s_sunColor[2] = b;
    s_sunStrength = strength < 0.0f ? 0.0f : (strength > 1.0f ? 1.0f : strength);
    s_sunFromMap  = 1;
}

void Pc_Lights_OnMapLoad(const char* mapName)
{
    char  path[512];
    char  line[256];
    FILE* f;

    Pc_Lights_Clear();
    if (mapName == NULL)
        return;
    snprintf(path, sizeof(path), "gamedata/lights/%s.txt", mapName);
    f = fopen(path, "r");
    if (f == NULL)
        return;
    while (fgets(line, sizeof(line), f) != NULL)
    {
        float v[7];

        if (sscanf(line, " light %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7)
            Pc_Lights_Add(v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
        else if (sscanf(line, " sun %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
            Pc_Lights_SetSun(v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    fclose(f);
    SH_DBG("[LIGHTS] %s: %d lights%s\n", path, s_count, s_sunFromMap ? ", own sun" : "");
}

static void ToView(const float* w, float* out, int withTranslation)
{
    int i;

    for (i = 0; i < 3; i++)
    {
        out[i] = ((float)GsWSMATRIX.m[i][0] * w[0] + (float)GsWSMATRIX.m[i][1] * w[1] +
                  (float)GsWSMATRIX.m[i][2] * w[2]) / 4096.0f;
        if (withTranslation)
            out[i] += (float)GsWSMATRIX.t[i];
    }
}

extern int Hires_PbrMapCount(void);

void Pc_Lights_Frame(void)
{
    PsyX_XLight out[PSYX_XLIGHT_MAX];
    float       score[PSYX_XLIGHT_MAX];
    int         n = 0;
    int         i, k;

    if (!g_PcConfig.mapLights)
    {
        PsyX_SetExtraLights(NULL, 0);
        return;
    }
    /* The sun is for scenes the game lights flat. Under the flashlight the
     * beam already shows a surface's relief. */
    /* It adds nothing to a surface without maps, and any extra light costs the
     * world its lean shaders, so with no maps loaded it stays out. */
    if (s_sunStrength > 0.0f && Hires_PbrMapCount() > 0 && !g_PsyX_FlashlightActive && g_WorldEnvWork.field_0 != 1)
    {
        float len;

        memset(&out[0], 0, sizeof(out[0]));
        ToView(s_sunDir, out[0].pos, 0);
        len = sqrtf(out[0].pos[0] * out[0].pos[0] + out[0].pos[1] * out[0].pos[1] + out[0].pos[2] * out[0].pos[2]);
        if (len > 1e-6f)
        {
            for (k = 0; k < 3; k++)
                out[0].pos[k] /= len;
            out[0].reach = s_sunStrength;
            memcpy(out[0].color, s_sunColor, sizeof(s_sunColor));
            out[0].sun = 1;
            score[0]   = -1.0f;
            n          = 1;
        }
    }
    /* Nearest first by how much of its reach is left at the camera's place,
     * so a far lamp with a long reach outranks a near one that cannot be seen. */
    for (i = 0; i < s_count; i++)
    {
        PsyX_XLight c;
        float       d, s;
        int         at;

        memset(&c, 0, sizeof(c));
        ToView(s_lights[i].pos, c.pos, 1);
        d = sqrtf(c.pos[0] * c.pos[0] + c.pos[1] * c.pos[1] + c.pos[2] * c.pos[2]);
        s = d - s_lights[i].reach;
        if (n == PSYX_XLIGHT_MAX && s >= score[n - 1])
            continue;
        c.reach = s_lights[i].reach;
        memcpy(c.color, s_lights[i].color, sizeof(c.color));
        at = (n < PSYX_XLIGHT_MAX) ? n++ : n - 1;
        while (at > 0 && score[at - 1] > s)
        {
            out[at]   = out[at - 1];
            score[at] = score[at - 1];
            at--;
        }
        out[at]   = c;
        score[at] = s;
    }
    PsyX_SetExtraLights(out, n);
}
