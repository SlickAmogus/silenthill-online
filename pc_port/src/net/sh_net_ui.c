/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_net_ui.c - every screen-space thing the online client draws.
 *
 * A fourth sibling of pc_quick_options.c / pc_rando_settings.c /
 * pc_confirm_dialog.c, and like them it repeats their hard-won GL constraints
 * rather than sharing code with them. Those constraints, each of which was
 * paid for:
 *
 *   - its OWN program / VAO / textures, with full state save and restore, and
 *     in particular the previously bound PROGRAM must be put back: PsyCross
 *     caches it and skips glUseProgram when it believes the right one is
 *     current, so leaving ours bound blacks out any later pass that never asks
 *     for a different shader.
 *   - LEGACY GLSL (attribute / varying / gl_FragColor, no #version), with
 *     `precision mediump float` under GL_ES so the ANGLE backends accept it.
 *   - ONE atlas texture, created at init and only ever sub-imaged. A texture
 *     created mid-frame inside the game's GL stream gets handed a name the
 *     game then recycles, and the panel starts sampling the game's art.
 *   - the vertex attribute pointers are re-asserted on every draw, not just at
 *     init: a stale a_uv is the "overlay blotches" class, and a 1x1 background
 *     texture hides it by making every uv sample the same texel.
 *   - all GL in Draw (post-capture). The game thread only reads input.
 *   - wall-clock timing, because the draw hook runs after the frame is
 *     captured and keeps running while the game is paused.
 *
 * What it draws:
 *   - the player list (key_online_players, default F11)
 *   - the memo composer (key_online_memo, default M)
 *   - the marker the player is standing on, at the bottom of the screen
 *   - the server's join / leave / death feed, top right
 *   - a connection line while the client is not yet connected
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>
#include <PsyX/common/glad.h>
#include <PsyX/PsyX_backend.h>

#include "stb_truetype.h"

#include "sh_net.h"
#include "sh_net_memo.h"
#include "stb_image.h"       /* the emoji sheet, decoded once */
#include "sh_net_emoji_png.h"
#include "sh_net_chat.h"
#include "sh_net_session.h"
#include "sh_net_social.h"
#include "sh_net_cutscene.h"
#include "sh_net_voice.h"
#include "sh_net_respawn.h" /* "YOU DIED / respawning in N" */
#include "sh_net_rando.h"
#include "pc_coop_menu.h"
#include "pc_mouse_cursor.h"
#include "pc_config.h"
#include "pc_bind_panel.h" /* the vote prompt names the bound key or button */
#if defined(__ANDROID__) || defined(SH_IOS) || defined(__EMSCRIPTEN__)
#include "pc_touch.h"
#define NU_TOUCH 1
#else
#define NU_TOUCH 0
#endif
#include "pc_discord.h" /* Pc_MapAreaName */
#include "sh_log.h"

#define NU_ATLAS_W   1024
#define NU_ATLAS_H   1024
#define NU_ATLAS_PAD 2
#define NU_SLOT_MAX  192
#define NU_CACHE_MAX 128
#define NU_TEXT_MAX  160

/* Rows the player list shows at once before it starts saying "and N more". */
#define NU_LIST_ROWS 14
/* Rows each composer column shows around the selection. */
#define NU_COMPOSER_ROWS 9

#define NU_EVENT_SHOW_MS 6000
#define NU_EVENT_FADE_MS 1200
#define NU_EVENT_SLOTS   5

/* How long the master server has to stay unreachable before the player is
 * told. Long enough that a reconnect nobody noticed stays unnoticed. */
#define NU_LOST_QUIET_MS 15000

int g_ShNetPlayerListOpen;

/* ------------------------------------------------------------------ */
/* GL                                                                  */
/* ------------------------------------------------------------------ */

static GLuint s_prog, s_vao, s_vbo, s_atlas;
static GLint  s_locColor;
static int    s_glReady;   /* 0 = untried, -1 = failed, 1 = ready */

static struct { int x, y, w, h, cw, ch, free; } s_slot[NU_SLOT_MAX];
static int s_slotCount;
/* Set when an upload is refused because the atlas is full. The next Draw resets
 * the atlas and rebuilds from scratch -- one frame's cost, always recovers --
 * instead of silently dropping text forever (which made option values and rows
 * vanish once the varied co-op/memo strings had filled all 192 slots). */
static int s_atlasExhausted;
static int s_atlasX, s_atlasY, s_atlasRowH;

/* The mouse cursor is a fixed bitmap drawn every frame. It is uploaded ONCE into
 * a permanent atlas slot and the handle reused, because the per-frame path does
 * not free its slot the way the text cache does -- re-uploading each frame
 * leaked a slot per frame and ran the 192-slot atlas dry in a few seconds, at
 * which point the cursor AND every text row stopped drawing. Reset to 0 whenever
 * the atlas is rebuilt so it re-uploads. */
static GLuint s_curSlot = 0;

static stbtt_fontinfo s_font;
static unsigned char* s_fontData;
static int            s_fontOk;
static int            s_fontTried;

static struct
{
    char   text[NU_TEXT_MAX];
    int    px;
    GLuint slot;
    int    w, h;
    unsigned lastUse;
} s_cache[NU_CACHE_MAX];
static unsigned s_useClock;

static float s_vpW = 1920.0f, s_vpH = 1080.0f;
static unsigned int s_lostSinceMs;

static GLuint Nu_Shader(GLenum type, const char* src)
{
    GLuint sh = glCreateShader(type);
    GLint  ok = 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512];
        glGetShaderInfoLog(sh, (GLsizei)sizeof(log), NULL, log);
        SH_DBG("[NETUI] shader failed: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static void Nu_AtlasReset(void)
{
    s_atlasX    = NU_ATLAS_PAD + 1 + NU_ATLAS_PAD;
    s_atlasY    = NU_ATLAS_PAD;
    s_atlasRowH = 1;
    /* Slot 0 is the permanent white texel every panel background and divider
     * draws from; handing it to a string would repaint the panel with a word. */
    s_slot[0].x  = NU_ATLAS_PAD;
    s_slot[0].y  = NU_ATLAS_PAD;
    s_slot[0].w  = 1;
    s_slot[0].h  = 1;
    s_slot[0].cw = 1;
    s_slot[0].ch = 1;
    s_slot[0].free = 0;
    s_slotCount = 1;
    s_curSlot   = 0; /* the cursor must re-upload into the rebuilt atlas */
}

static void Nu_GlInit(void)
{
    static const char* vs_src =
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "varying vec2 v_uv;\n"
        "void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
    static const char* fs_src =
        "#ifdef GL_ES\n"
        "precision mediump float;\n"
        "#endif\n"
        "varying vec2 v_uv;\n"
        "uniform sampler2D u_tex;\n"
        "uniform vec4 u_color;\n"
        "void main() { gl_FragColor = texture2D(u_tex, v_uv) * u_color; }\n";

    GLuint vs, fs;
    GLint  ok = 0, prevVao = 0, prevBuf = 0, prevProg = 0, prevTex = 0;

    s_glReady = -1;
    vs = Nu_Shader(GL_VERTEX_SHADER, vs_src);
    fs = Nu_Shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs)
    {
        return;
    }

    s_prog = glCreateProgram();
    glAttachShader(s_prog, vs);
    glAttachShader(s_prog, fs);
    glBindAttribLocation(s_prog, 0, "a_pos");
    glBindAttribLocation(s_prog, 1, "a_uv");
    glLinkProgram(s_prog);
    glGetProgramiv(s_prog, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok)
    {
        char log[512];
        glGetProgramInfoLog(s_prog, (GLsizei)sizeof(log), NULL, log);
        SH_DBG("[NETUI] link failed: %s", log);
        glDeleteProgram(s_prog);
        s_prog = 0;
        return;
    }

    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glUseProgram(s_prog);
    glUniform1i(glGetUniformLocation(s_prog, "u_tex"), 0);
    s_locColor = glGetUniformLocation(s_prog, "u_color");

    glGenTextures(1, &s_atlas);
    if (!s_atlas)
    {
        glUseProgram((GLuint)prevProg);
        return;
    }
    glBindTexture(GL_TEXTURE_2D, s_atlas);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    /* A MIN filter that wants mip levels which do not exist makes the texture
     * INCOMPLETE, and an incomplete texture samples as opaque black whatever
     * else is correct. Pinning the chain at level 0 puts that out of reach. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, NU_ATLAS_W, NU_ATLAS_H, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    {
        const unsigned char one[4] = { 255, 255, 255, 255 };
        glTexSubImage2D(GL_TEXTURE_2D, 0, NU_ATLAS_PAD, NU_ATLAS_PAD, 1, 1,
                        GL_RGBA, GL_UNSIGNED_BYTE, one);
    }
    Nu_AtlasReset();
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    glUseProgram((GLuint)prevProg);

    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);
    glGenVertexArrays(1, &s_vao);
    glBindVertexArray(s_vao);
    glGenBuffers(1, &s_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GL_ARRAY_BUFFER, 6 * 4 * sizeof(float), NULL, GL_DYNAMIC_DRAW);
    glBindVertexArray((GLuint)prevVao);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prevBuf);

    s_glReady = 1;
    SH_DBG("[NETUI] GL ready (atlas %dx%d id=%u)", NU_ATLAS_W, NU_ATLAS_H, (unsigned)s_atlas);
}

/* Returns a slot handle (index + 1), or 0. */
static GLuint Nu_Upload(const unsigned char* rgba, int w, int h)
{
    int idx;

    if (s_glReady != 1 || !s_atlas || w <= 0 || h <= 0)
    {
        return 0;
    }
    if (w > NU_ATLAS_W - 2 * NU_ATLAS_PAD || h > NU_ATLAS_H - 2 * NU_ATLAS_PAD)
    {
        return 0;
    }

    /* Recycle first: a value that re-bakes every frame (a ping in
     * milliseconds) would otherwise burn one slot per frame and the atlas
     * would run dry within a minute of the panel being open. Best fit, so a
     * short string does not claim a long string's rectangle. */
    {
        int best = -1, bestArea = 0;
        for (idx = 1; idx < s_slotCount; idx++)
        {
            int area;
            if (!s_slot[idx].free || s_slot[idx].cw < w || s_slot[idx].ch < h)
            {
                continue;
            }
            area = s_slot[idx].cw * s_slot[idx].ch;
            if (best < 0 || area < bestArea) { best = idx; bestArea = area; }
        }
        if (best >= 0)
        {
            s_slot[best].w    = w;
            s_slot[best].h    = h;
            s_slot[best].free = 0;
            glBindTexture(GL_TEXTURE_2D, s_atlas);
            glTexSubImage2D(GL_TEXTURE_2D, 0, s_slot[best].x, s_slot[best].y, w, h,
                            GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            return (GLuint)(best + 1);
        }
    }

    if (s_slotCount >= NU_SLOT_MAX)
    {
        s_atlasExhausted = 1;
        return 0;
    }
    if (s_atlasX + w + NU_ATLAS_PAD > NU_ATLAS_W)
    {
        s_atlasX     = NU_ATLAS_PAD;
        s_atlasY    += s_atlasRowH + NU_ATLAS_PAD;
        s_atlasRowH  = 0;
    }
    if (s_atlasY + h + NU_ATLAS_PAD > NU_ATLAS_H)
    {
        s_atlasExhausted = 1;
        return 0;
    }

    idx = s_slotCount++;
    s_slot[idx].x  = s_atlasX;
    s_slot[idx].y  = s_atlasY;
    s_slot[idx].w  = w;
    s_slot[idx].h  = h;
    s_slot[idx].cw = w;
    s_slot[idx].ch = h;
    s_slot[idx].free = 0;

    glBindTexture(GL_TEXTURE_2D, s_atlas);
    glTexSubImage2D(GL_TEXTURE_2D, 0, s_atlasX, s_atlasY, w, h,
                    GL_RGBA, GL_UNSIGNED_BYTE, rgba);

    s_atlasX += w + NU_ATLAS_PAD;
    if (h > s_atlasRowH)
    {
        s_atlasRowH = h;
    }
    return (GLuint)(idx + 1);
}

/* Quad in NDC (yTop > yBot). `slot` is an atlas handle, not a texture name. */
static void Nu_Quad(GLuint slot, float x0, float yTop, float x1, float yBot,
                    float r, float g, float b, float a)
{
    float v[6][4];
    float u0, v0, u1, v1;
    int   idx = (int)slot - 1;

    if (slot == 0 || idx < 0 || idx >= s_slotCount || !s_atlas)
    {
        return;
    }

    /* Half-texel inset: with LINEAR filtering an edge tap would otherwise
     * reach into a neighbouring slot's padding. */
    u0 = ((float)s_slot[idx].x + 0.5f) / (float)NU_ATLAS_W;
    v0 = ((float)s_slot[idx].y + 0.5f) / (float)NU_ATLAS_H;
    u1 = ((float)(s_slot[idx].x + s_slot[idx].w) - 0.5f) / (float)NU_ATLAS_W;
    v1 = ((float)(s_slot[idx].y + s_slot[idx].h) - 0.5f) / (float)NU_ATLAS_H;

    v[0][0] = x0; v[0][1] = yTop; v[0][2] = u0; v[0][3] = v0;
    v[1][0] = x0; v[1][1] = yBot; v[1][2] = u0; v[1][3] = v1;
    v[2][0] = x1; v[2][1] = yTop; v[2][2] = u1; v[2][3] = v0;
    v[3][0] = x1; v[3][1] = yTop; v[3][2] = u1; v[3][3] = v0;
    v[4][0] = x0; v[4][1] = yBot; v[4][2] = u0; v[4][3] = v1;
    v[5][0] = x1; v[5][1] = yBot; v[5][2] = u1; v[5][3] = v1;

    glUniform4f(s_locColor, r, g, b, a);
    glBindTexture(GL_TEXTURE_2D, s_atlas);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(v), v);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* Solid fill, straight from the white texel. */
static void Nu_Fill(float x0, float yTop, float x1, float yBot,
                    float r, float g, float b, float a)
{
    Nu_Quad(1, x0, yTop, x1, yBot, r, g, b, a);
}

/* ------------------------------------------------------------------ */
/* Text                                                                */
/* ------------------------------------------------------------------ */

static unsigned char* Nu_ReadFile(const char* path, long* outSize)
{
    FILE*          f = fopen(path, "rb");
    long           n;
    unsigned char* buf;

    if (!f)
    {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    buf = (unsigned char*)malloc((size_t)n);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    if (outSize) *outSize = n;
    return buf;
}

static void Nu_FontInit(void)
{
    static const char* const paths[] = {
        "gamedata/font/Oswald-Regular.ttf",
        "gamedata/font/BarlowSemiCondensed-Regular.ttf",
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/Library/Fonts/Arial.ttf"
    };
    int i;

    if (s_fontTried)
    {
        return;
    }
    s_fontTried = 1;
    for (i = 0; i < (int)(sizeof(paths) / sizeof(paths[0])); i++)
    {
        long           sz   = 0;
        unsigned char* data = Nu_ReadFile(paths[i], &sz);
        if (!data)
        {
            continue;
        }
        if (stbtt_InitFont(&s_font, data, stbtt_GetFontOffsetForIndex(data, 0)))
        {
            /* stb_truetype does not copy the file: it reads this buffer on
             * every glyph, so it must outlive the process. Never freed. */
            s_fontData = data;
            s_fontOk   = 1;
            return;
        }
        free(data);
    }
    SH_DBG("[NETUI] no usable font - the online panels will draw without text");
}

/* Rasterize one line of ASCII to white-with-coverage-alpha, trimmed to the ink
 * so centring and right-alignment use the real width. */
unsigned char* ShNetUi_RasterizeText(const char* text, int px, int* outW, int* outH)
{
    const char*    p;
    float          scale, penX, baseY;
    int            asc, desc, gap, W, H, i, stride, x, y;
    const int      pad = 2;
    int            prev = 0;
    unsigned char *cov, *rgba, *scratch;

    Nu_FontInit();
    if (!s_fontOk || !text || !text[0] || px < 6)
    {
        return NULL;
    }
    scale = stbtt_ScaleForPixelHeight(&s_font, (float)px);
    stbtt_GetFontVMetrics(&s_font, &asc, &desc, &gap);

    W = (int)((float)px * 0.66f * (float)strlen(text)) + 8 * pad;
    /* Past the atlas width the upload is refused; cut the text instead. */
    if (W > NU_ATLAS_W - 2 * NU_ATLAS_PAD) W = NU_ATLAS_W - 2 * NU_ATLAS_PAD;
    H = (int)ceilf((float)px * 1.4f) + 2 * pad;
    if (W <= 0 || H <= 0 || W > 1024 || H > 128)
    {
        return NULL;
    }
    stride = W;
    cov     = (unsigned char*)calloc((size_t)W * H, 1);
    rgba    = (unsigned char*)calloc((size_t)W * H, 4);
    scratch = (unsigned char*)malloc((size_t)W * H);
    if (!cov || !rgba || !scratch) { free(cov); free(rgba); free(scratch); return NULL; }

    penX  = (float)pad;
    baseY = (float)pad + (float)asc * scale;
    p     = text;
    while (*p)
    {
        int   cp = (unsigned char)*p++;
        int   gx0, gy0, gx1, gy1, gw, gh, adv, lsb, sx, sy;
        float shiftX;
        if (prev) penX += (float)stbtt_GetCodepointKernAdvance(&s_font, prev, cp) * scale;
        shiftX = penX - floorf(penX);
        stbtt_GetCodepointBitmapBoxSubpixel(&s_font, cp, scale, scale, shiftX, 0.0f,
                                            &gx0, &gy0, &gx1, &gy1);
        gw = gx1 - gx0; gh = gy1 - gy0;
        if (gw > 0 && gh > 0 && gw <= W && gh <= H)
        {
            memset(scratch, 0, (size_t)gw * gh);
            stbtt_MakeCodepointBitmapSubpixel(&s_font, scratch, gw, gh, gw, scale, scale, shiftX, 0.0f, cp);
            for (sy = 0; sy < gh; sy++)
            {
                int dy = (int)baseY + gy0 + sy;
                if (dy < 0 || dy >= H) continue;
                for (sx = 0; sx < gw; sx++)
                {
                    int dx = (int)penX + gx0 + sx; unsigned char c;
                    if (dx < 0 || dx >= W) continue;
                    c = scratch[sy * gw + sx];
                    if (c > cov[dy * W + dx]) cov[dy * W + dx] = c;
                }
            }
        }
        stbtt_GetCodepointHMetrics(&s_font, cp, &adv, &lsb);
        penX += (float)adv * scale;
        prev = cp;
        if (penX > (float)(W - pad)) break;
    }

    { int inkW = (int)ceilf(penX) + pad; if (inkW > 0 && inkW < W) W = inkW; }

    /* White glyph with a dark halo: alpha is coverage dilated by one pixel,
     * colour is the glyph where it is solid and near-black in the halo ring. */
    for (y = 0; y < H; y++)
    {
        for (x = 0; x < W; x++)
        {
            int   c = cov[y * stride + x];
            int   dil = c, dx, dy;
            int   o = (y * W + x) * 4;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++)
                {
                    int nx = x + dx, ny = y + dy;
                    if (nx >= 0 && nx < W && ny >= 0 && ny < H)
                    {
                        int nc = cov[ny * stride + nx];
                        if (nc > dil) dil = nc;
                    }
                }
            rgba[o + 0] = (unsigned char)c;
            rgba[o + 1] = (unsigned char)c;
            rgba[o + 2] = (unsigned char)c;
            rgba[o + 3] = (unsigned char)dil;
        }
    }

    free(cov); free(scratch);
    if (outW) *outW = W;
    if (outH) *outH = H;
    return rgba;
}

static GLuint Nu_Bake(const char* text, int px, int* outW, int* outH)
{
    const char*    p;
    float          scale, penX, baseY;
    int            asc, desc, gap, W, H, i, stride;
    const int      pad = 1;
    int            prev = 0;
    unsigned char *cov, *rgba, *scratch;
    GLuint         slot;

    if (!s_fontOk || !text || !text[0] || px < 6)
    {
        return 0;
    }

    scale = stbtt_ScaleForPixelHeight(&s_font, (float)px);
    stbtt_GetFontVMetrics(&s_font, &asc, &desc, &gap);

    W = (int)((float)px * 0.66f * (float)strlen(text)) + 8 * pad;
    /* Past the atlas width the upload is refused; cut the text instead. */
    if (W > NU_ATLAS_W - 2 * NU_ATLAS_PAD) W = NU_ATLAS_W - 2 * NU_ATLAS_PAD;
    H = (int)ceilf((float)px * 1.4f) + 2 * pad;
    if (W <= 0 || H <= 0 || W > 2048 || H > 256)
    {
        return 0;
    }
    stride = W;

    cov     = (unsigned char*)calloc((size_t)W * H, 1);
    rgba    = (unsigned char*)calloc((size_t)W * H, 4);
    scratch = (unsigned char*)malloc((size_t)W * H);
    if (!cov || !rgba || !scratch)
    {
        free(cov); free(rgba); free(scratch);
        return 0;
    }

    penX  = (float)pad;
    baseY = (float)pad + (float)asc * scale;
    p     = text;
    while (*p)
    {
        int   cp = (unsigned char)*p++;
        int   gx0, gy0, gx1, gy1, gw, gh, adv, lsb, sx, sy;
        float shiftX;

        if (prev)
        {
            penX += (float)stbtt_GetCodepointKernAdvance(&s_font, prev, cp) * scale;
        }
        shiftX = penX - floorf(penX);
        stbtt_GetCodepointBitmapBoxSubpixel(&s_font, cp, scale, scale, shiftX, 0.0f,
                                            &gx0, &gy0, &gx1, &gy1);
        gw = gx1 - gx0;
        gh = gy1 - gy0;
        if (gw > 0 && gh > 0 && gw <= W && gh <= H)
        {
            memset(scratch, 0, (size_t)gw * gh);
            stbtt_MakeCodepointBitmapSubpixel(&s_font, scratch, gw, gh, gw,
                                              scale, scale, shiftX, 0.0f, cp);
            for (sy = 0; sy < gh; sy++)
            {
                int dy = (int)baseY + gy0 + sy;
                if (dy < 0 || dy >= H) continue;
                for (sx = 0; sx < gw; sx++)
                {
                    int           dx = (int)penX + gx0 + sx;
                    unsigned char c;
                    if (dx < 0 || dx >= W) continue;
                    c = scratch[sy * gw + sx];
                    if (c > cov[dy * W + dx]) cov[dy * W + dx] = c;
                }
            }
        }
        stbtt_GetCodepointHMetrics(&s_font, cp, &adv, &lsb);
        penX += (float)adv * scale;
        prev = cp;
        if (penX > (float)(W - pad)) break;
    }

    {
        int inkW = (int)ceilf(penX) + pad;
        if (inkW > 0 && inkW < W) W = inkW;
    }
    for (i = 0; i < W * H; i++)
    {
        rgba[i * 4 + 0] = 255;
        rgba[i * 4 + 1] = 255;
        rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = cov[(i / W) * stride + (i % W)];
    }

    slot = Nu_Upload(rgba, W, H);
    if (outW) *outW = W;
    if (outH) *outH = H;
    free(cov); free(rgba); free(scratch);
    return slot;
}

/* Baked strings, keyed on (text, size). A ping value re-bakes constantly and a
 * label never does; one cache with LRU eviction handles both without the
 * caller having to know which it is holding. */
static GLuint Nu_Text(const char* text, int px, int* outW, int* outH)
{
    int i, victim = -1;
    unsigned oldest = 0xFFFFFFFFu;

    if (!text || !text[0])
    {
        return 0;
    }
    s_useClock++;

    for (i = 0; i < NU_CACHE_MAX; i++)
    {
        if (s_cache[i].slot && s_cache[i].px == px &&
            strncmp(s_cache[i].text, text, NU_TEXT_MAX - 1) == 0)
        {
            s_cache[i].lastUse = s_useClock;
            if (outW) *outW = s_cache[i].w;
            if (outH) *outH = s_cache[i].h;
            return s_cache[i].slot;
        }
        if (!s_cache[i].slot)
        {
            victim = i;
            oldest = 0;
        }
        else if (s_cache[i].lastUse < oldest)
        {
            victim = i;
            oldest = s_cache[i].lastUse;
        }
    }

    if (victim < 0)
    {
        return 0;
    }
    if (s_cache[victim].slot)
    {
        int idx = (int)s_cache[victim].slot - 1;
        if (idx > 0 && idx < s_slotCount)
        {
            s_slot[idx].free = 1;
        }
    }
    memset(&s_cache[victim], 0, sizeof(s_cache[victim]));

    {
        int w = 0, h = 0;
        GLuint slot = Nu_Bake(text, px, &w, &h);
        if (!slot)
        {
            return 0;
        }
        SDL_strlcpy(s_cache[victim].text, text, NU_TEXT_MAX);
        s_cache[victim].px      = px;
        s_cache[victim].slot    = slot;
        s_cache[victim].w       = w;
        s_cache[victim].h       = h;
        s_cache[victim].lastUse = s_useClock;
        if (outW) *outW = w;
        if (outH) *outH = h;
        return slot;
    }
}

/* Draws `text` with its LEFT edge at viewport pixel x and its TOP at y (y
 * measured down from the top). Returns the drawn width in pixels. */
static float Nu_DrawText(const char* text, float x, float y, int px,
                         float r, float g, float b, float a)
{
    int    w = 0, h = 0;
    GLuint slot = Nu_Text(text, px, &w, &h);
    float  x0, x1, yT, yB;

    if (!slot)
    {
        return 0.0f;
    }
    x0 = (x / s_vpW) * 2.0f - 1.0f;
    x1 = ((x + (float)w) / s_vpW) * 2.0f - 1.0f;
    yT = 1.0f - (y / s_vpH) * 2.0f;
    yB = 1.0f - ((y + (float)h) / s_vpH) * 2.0f;
    Nu_Quad(slot, x0, yT, x1, yB, r, g, b, a);
    return (float)w;
}

static float Nu_TextWidth(const char* text, int px)
{
    int w = 0, h = 0;
    return Nu_Text(text, px, &w, &h) ? (float)w : 0.0f;
}

static void Nu_DrawTextRight(const char* text, float xRight, float y, int px,
                             float r, float g, float b, float a)
{
    Nu_DrawText(text, xRight - Nu_TextWidth(text, px), y, px, r, g, b, a);
}

static void Nu_DrawTextCentered(const char* text, float cx, float y, int px,
                                float r, float g, float b, float a)
{
    Nu_DrawText(text, cx - Nu_TextWidth(text, px) * 0.5f, y, px, r, g, b, a);
}

/* Panel in viewport pixels: a translucent slab with a one-pixel edge. */
static void Nu_Panel(float x, float y, float w, float h, float alpha)
{
    const float x0 = (x / s_vpW) * 2.0f - 1.0f;
    const float x1 = ((x + w) / s_vpW) * 2.0f - 1.0f;
    const float yT = 1.0f - (y / s_vpH) * 2.0f;
    const float yB = 1.0f - ((y + h) / s_vpH) * 2.0f;
    const float px = 2.0f / s_vpW;
    const float py = 2.0f / s_vpH;

    Nu_Fill(x0, yT, x1, yB, 0.04f, 0.045f, 0.05f, 0.86f * alpha);
    Nu_Fill(x0, yT, x1, yT - py, 0.45f, 0.44f, 0.40f, 0.55f * alpha);
    Nu_Fill(x0, yB + py, x1, yB, 0.45f, 0.44f, 0.40f, 0.35f * alpha);
    Nu_Fill(x0, yT, x0 + px, yB, 0.45f, 0.44f, 0.40f, 0.35f * alpha);
    Nu_Fill(x1 - px, yT, x1, yB, 0.45f, 0.44f, 0.40f, 0.35f * alpha);
}

/* ------------------------------------------------------------------ */
/* Event feed                                                          */
/* ------------------------------------------------------------------ */

static struct { char text[SHNET_EVENT_MAX]; unsigned int ms; } s_events[NU_EVENT_SLOTS];
static int s_eventCount;

static void Nu_PumpEvents(void)
{
    char line[SHNET_EVENT_MAX];
    const unsigned int now = SDL_GetTicks();
    int   i;

    while (ShNet_PopEvent(line, (int)sizeof(line)))
    {
        if (s_eventCount == NU_EVENT_SLOTS)
        {
            memmove(&s_events[0], &s_events[1], sizeof(s_events[0]) * (NU_EVENT_SLOTS - 1));
            s_eventCount--;
        }
        SDL_strlcpy(s_events[s_eventCount].text, line, SHNET_EVENT_MAX);
        s_events[s_eventCount].ms = now;
        s_eventCount++;
    }

    i = 0;
    while (i < s_eventCount)
    {
        if (now - s_events[i].ms > NU_EVENT_SHOW_MS + NU_EVENT_FADE_MS)
        {
            memmove(&s_events[i], &s_events[i + 1],
                    sizeof(s_events[0]) * (size_t)(s_eventCount - i - 1));
            s_eventCount--;
        }
        else
        {
            i++;
        }
    }
}

static void Nu_DrawEvents(int px)
{
    const unsigned int now = SDL_GetTicks();
    float y = s_vpH * 0.06f;
    int   i;

    if (!g_PcConfig.onlineEvents)
    {
        return;
    }
    for (i = 0; i < s_eventCount; i++)
    {
        unsigned int age = now - s_events[i].ms;
        float        a   = 1.0f;
        if (age > NU_EVENT_SHOW_MS)
        {
            a = 1.0f - (float)(age - NU_EVENT_SHOW_MS) / (float)NU_EVENT_FADE_MS;
        }
        if (a <= 0.0f)
        {
            continue;
        }
        /* Top right: the room's own news (joins, pickups, doors, the host's
         * actions). Settings hints belong to the co-op menu, top left. */
        Nu_DrawTextRight(s_events[i].text, s_vpW - s_vpH * 0.03f, y, px,
                         0.78f, 0.76f, 0.70f, a);
        y += (float)px * 1.3f;
    }
}

/* ------------------------------------------------------------------ */
/* Player list                                                         */
/* ------------------------------------------------------------------ */

/* The F11 list scrolls when the server has more players than it shows:
 * the wheel, Page Up / Page Down, Home / End. Blocked players are left out. */
static int s_listScroll;

static int Nu_ListVisible(int* idx, int cap)
{
    int i, n = 0, count = ShNet_PeerCount();
    for (i = 0; i < count && n < cap; i++)
    {
        const ShNetPeer* p = ShNet_Peer(i);
        if (!p || (p->playerId != ShNet_SelfId() && ShSocial_BlockedToken(p->token))) continue;
        idx[n++] = i;
    }
    return n;
}

static void Nu_ListScroll(int total, int shown)
{
    static unsigned char s_prev[4];
    const Uint8*         ks   = SDL_GetKeyboardState(NULL);
    const int            maxS = total > shown ? total - shown : 0;
    unsigned char        now[4];
    int                  step = 0;
    if (ShNetChat_IsOpen()) return; /* the wheel and paging belong to the chat history then */
    now[0] = ks[SDL_SCANCODE_PAGEUP];
    now[1] = ks[SDL_SCANCODE_PAGEDOWN];
    now[2] = ks[SDL_SCANCODE_HOME];
    now[3] = ks[SDL_SCANCODE_END];
    step  -= Pc_MouseCursor_WheelNotches() * 3;
    if (now[0] && !s_prev[0]) step -= shown - 1;
    if (now[1] && !s_prev[1]) step += shown - 1;
    if (now[2] && !s_prev[2]) step = -total;
    if (now[3] && !s_prev[3]) step = total;
    memcpy(s_prev, now, sizeof(s_prev));
    s_listScroll += step;
    if (s_listScroll > maxS) s_listScroll = maxS;
    if (s_listScroll < 0) s_listScroll = 0;
}

static void Nu_DrawPlayerList(int px)
{
    static int  vis[SHNET_MAX_PEERS];
    const int   big   = (int)((float)px * 1.25f);
    const int   small = (int)((float)px * 0.78f);
    const float pad   = (float)px * 0.9f;
    const float rowH  = (float)px * 1.45f;
    const int   count = Nu_ListVisible(vis, SHNET_MAX_PEERS);
    const int   shown = (count > NU_LIST_ROWS) ? NU_LIST_ROWS : count;
    const float w     = s_vpW * 0.42f < 420.0f ? 420.0f : s_vpW * 0.42f;
    const int   sess  = ShSession_MemberCount();
    const float h     = pad * 2.0f + (float)big * 1.5f + (float)px * 1.4f +
                        rowH * (float)(shown + 2) +
                        (sess > 0 ? rowH * (float)(sess + 3) : 0.0f);
    const float x     = (s_vpW - w) * 0.5f;
    const float y     = s_vpH * 0.12f;
    float       ty;
    int         i;
    char        buf[128];

    Nu_Panel(x, y, w, h, 1.0f);

    ty = y + pad;
    Nu_DrawText(ShNet_ServerName()[0] ? ShNet_ServerName() : "Silent Hill Online",
                x + pad, ty, big, 0.86f, 0.83f, 0.74f, 1.0f);
    {
        const int st = ShNet_Status();
        if (st == SHNET_ST_CONNECTED)
        {
            snprintf(buf, sizeof(buf), "%d online   %d ms", ShNet_PeerTotal(), ShNet_PingMs());
            Nu_DrawTextRight(buf, x + w - pad, ty, big, 0.55f, 0.62f, 0.55f, 1.0f);
        }
        else
        {
            Nu_DrawTextRight(ShNet_StatusText(), x + w - pad, ty, big,
                             0.72f, 0.52f, 0.42f, 1.0f);
        }
    }
    ty += (float)big * 1.5f;

    if (ShNet_Motd()[0])
    {
        Nu_DrawText(ShNet_Motd(), x + pad, ty, px, 0.58f, 0.56f, 0.52f, 1.0f);
    }
    ty += (float)px * 1.4f;

    {
        const float x0 = (x + pad) / s_vpW * 2.0f - 1.0f;
        const float x1 = (x + w - pad) / s_vpW * 2.0f - 1.0f;
        const float yy = 1.0f - (ty / s_vpH) * 2.0f;
        Nu_Fill(x0, yy, x1, yy - 2.0f / s_vpH, 0.4f, 0.39f, 0.36f, 0.5f);
    }
    ty += rowH * 0.4f;

    if (count == 0)
    {
        Nu_DrawText(ShNet_Status() == SHNET_ST_CONNECTED
                        ? "No one else is here."
                        : "Not connected.",
                    x + pad, ty, px, 0.5f, 0.48f, 0.45f, 1.0f);
    }

    Nu_ListScroll(count, shown);
    if (s_listScroll > 0)
    {
        snprintf(buf, sizeof(buf), "%d above", s_listScroll);
        Nu_DrawTextRight(buf, x + w - pad, ty - rowH * 0.62f, small, 0.45f, 0.45f, 0.43f, 1.0f);
    }
    for (i = 0; i < shown; i++)
    {
        const ShNetPeer* p = ShNet_Peer(vis[s_listScroll + i]);
        float            r, g, b, nw;

        if (!p)
        {
            continue;
        }
        /* Each name in its colour, and the tag after it, small and grey:
         * the name and number that reach exactly this player. */
        ShSocial_Color(p->playerId, &r, &g, &b);
        nw = Nu_DrawText(p->name, x + pad, ty, px, r, g, b, 1.0f);
        if (p->tag)
        {
            char tag[8];
            snprintf(tag, sizeof(tag), "#%04u", p->tag);
            Nu_DrawText(tag, x + pad + nw, ty + (float)(px - small) * 0.55f, small, 0.50f, 0.50f, 0.50f, 1.0f);
        }
        {
            /* Ours: the member of our game this living-world player is. */
            int k, inOurs = 0;
            for (k = 0; k < sess; k++)
            {
                const ShSessionMember* m = ShSession_Member(k);
                if (m && ShSession_WorldIdOf(m) == p->playerId) inOurs = 1;
            }
            snprintf(buf, sizeof(buf), "%s%s", p->mapIdx >= 0 && p->mapIdx < 64 ? Pc_MapAreaName(p->mapIdx) : "-",
                     inOurs ? "   (in your game)" : "");
            Nu_DrawText(buf, x + w * 0.38f, ty, px, 0.56f, 0.56f, 0.54f, 1.0f);
        }
        snprintf(buf, sizeof(buf), "%d ms", p->pingMs);
        Nu_DrawTextRight(buf, x + w - pad, ty, px, 0.45f, 0.45f, 0.43f, 1.0f);
        ty += rowH;
    }

    if (count > shown)
    {
        const int below = count - shown - s_listScroll;
        if (below > 0)
            snprintf(buf, sizeof(buf), "%d more   (wheel or Page Down)", below);
        else
            snprintf(buf, sizeof(buf), "end of the list   (Home: back to the top)");
        Nu_DrawText(buf, x + pad, ty, px, 0.45f, 0.45f, 0.43f, 1.0f);
        ty += rowH;
    }

    /* The Steam session, when there is one. It is a different thing from the
     * roster above -- the people you invited, not everyone who happens to be
     * on the same master server -- so it gets its own block rather than being
     * mixed into the list. */
    if (ShSession_MemberCount() > 0)
    {
        char sline[128];
        int  n = ShSession_MemberCount();
        int  k;

        ty += rowH * 0.5f;
        {
            const float x0 = (x + pad) / s_vpW * 2.0f - 1.0f;
            const float x1 = (x + w - pad) / s_vpW * 2.0f - 1.0f;
            const float yy = 1.0f - (ty / s_vpH) * 2.0f;
            Nu_Fill(x0, yy, x1, yy - 2.0f / s_vpH, 0.4f, 0.39f, 0.36f, 0.5f);
        }
        ty += rowH * 0.4f;

        ShSession_StatusLine(sline, (int)sizeof(sline));
        Nu_DrawText(sline, x + pad, ty, px, 0.62f, 0.66f, 0.58f, 1.0f);
        ty += rowH;

        /* The game in progress: its room, how full, whose it is, and whether
         * the living world sees it. */
        {
            extern int ShNet_CoopLivingWorld(void);
            const char* host = "";
            char        code[24];
            for (k = 0; k < n; k++)
            {
                const ShSessionMember* m = ShSession_Member(k);
                if (m && m->steamId == ShSession_HostId()) host = m->name;
            }
            if (ShSession_LobbyId() != 0 && ShSession_LobbyId() < 100000ull)
                snprintf(code, sizeof(code), "Room %llu   ", ShSession_LobbyId());
            else
                code[0] = '\0';
            snprintf(sline, sizeof(sline), "%s%d player%s   Host: %s   Living World: %s", code, n, n == 1 ? "" : "s",
                     host[0] ? host : "-", ShNet_CoopLivingWorld() ? "shown" : "private");
            Nu_DrawText(sline, x + pad, ty, px, 0.55f, 0.58f, 0.52f, 1.0f);
            ty += rowH;
        }

        for (k = 0; k < n; k++)
        {
            const ShSessionMember* m = ShSession_Member(k);
            float                  mr, mg, mb, nw;
            if (!m)
            {
                continue;
            }
            ShSocial_Color(m->steamId, &mr, &mg, &mb);
            if (!m->linked) { mr *= 0.6f; mg *= 0.6f; mb *= 0.6f; }
            nw = Nu_DrawText(m->name, x + pad + (float)px, ty, px, mr, mg, mb, 1.0f);
            if (m->tag)
            {
                char tag[8];
                snprintf(tag, sizeof(tag), "#%04u", (unsigned)m->tag);
                Nu_DrawText(tag, x + pad + (float)px + nw, ty + (float)(px - small) * 0.55f, small,
                            0.50f, 0.50f, 0.50f, 1.0f);
            }
            if (m->mapIdx >= 0 && m->mapIdx < 64)
            {
                char where[96];
                if (m->healthPct1 > 0)
                    snprintf(where, sizeof(where), "%s   %d%%%s", Pc_MapAreaName(m->mapIdx), m->healthPct1 - 1,
                             m->steamId == ShSession_HostId() ? "   host" : "");
                else
                    snprintf(where, sizeof(where), "%s%s", Pc_MapAreaName(m->mapIdx),
                             m->steamId == ShSession_HostId() ? "   host" : "");
                Nu_DrawText(where, x + w * 0.38f, ty, px, 0.52f, 0.52f, 0.50f, 1.0f);
            }
            if (m->pingMs >= 0)
            {
                snprintf(buf, sizeof(buf), "%d ms", m->pingMs);
            }
            else
            {
                snprintf(buf, sizeof(buf), "%s", m->linked ? "--" : "no link");
            }
            Nu_DrawTextRight(buf, x + w - pad, ty, px, 0.45f, 0.45f, 0.43f, 1.0f);
            ty += rowH;
        }
    }

    ty = y + h - pad - (float)px;
    Nu_DrawText("F11 close     M menu     Y chat (/help for commands)", x + pad, ty, px,
                0.42f, 0.42f, 0.40f, 1.0f);
}

/* ------------------------------------------------------------------ */
/* Memo composer                                                       */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Emoji                                                               */
/* ------------------------------------------------------------------ */

static void Nu_FillPx(float x, float y, float w, float h, float r, float g, float b, float a);

static GLuint s_emojiTex;
static int    s_emojiState; /* 0 not tried, 1 ready, -1 failed */

static int Nu_EmojiReady(void)
{
    if (s_emojiState == 0)
    {
        int            w = 0, h = 0, n = 0;
        unsigned char* rgba = stbi_load_from_memory(s_shnetEmojiPng, (int)sizeof(s_shnetEmojiPng), &w, &h, &n, 4);
        GLint          prevTex = 0;
        s_emojiState = -1;
        if (rgba && w == SHNET_EMOJI_TILE * SHNET_EMOJI_COLS && h == SHNET_EMOJI_TILE * SHNET_EMOJI_ROWS)
        {
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            glGenTextures(1, &s_emojiTex);
            glBindTexture(GL_TEXTURE_2D, s_emojiTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
            s_emojiState = s_emojiTex ? 1 : -1;
        }
        SH_DBG("[NETUI] emoji sheet %s (%dx%d)", s_emojiState == 1 ? "ready" : "FAILED", w, h);
        if (rgba) stbi_image_free(rgba);
    }
    return s_emojiState == 1;
}

/* One emoji, a size x size square with its top-left at (x, y) in viewport
 * pixels. */
static void Nu_DrawEmoji(int e, float x, float y, float size, float a)
{
    float v[6][4];
    float x0, x1, yT, yB, u0, v0, u1, v1;
    const float tw = (float)(SHNET_EMOJI_TILE * SHNET_EMOJI_COLS);
    const float th = (float)(SHNET_EMOJI_TILE * SHNET_EMOJI_ROWS);
    int   col, row;

    if (e < 0 || e >= SHNET_EMOJI_COLS * SHNET_EMOJI_ROWS || !Nu_EmojiReady())
    {
        return;
    }
    col = e % SHNET_EMOJI_COLS;
    row = e / SHNET_EMOJI_COLS;
    u0 = ((float)(col * SHNET_EMOJI_TILE) + 0.5f) / tw;
    u1 = ((float)((col + 1) * SHNET_EMOJI_TILE) - 0.5f) / tw;
    v0 = ((float)(row * SHNET_EMOJI_TILE) + 0.5f) / th;
    v1 = ((float)((row + 1) * SHNET_EMOJI_TILE) - 0.5f) / th;
    x0 = (x / s_vpW) * 2.0f - 1.0f;
    x1 = ((x + size) / s_vpW) * 2.0f - 1.0f;
    yT = 1.0f - (y / s_vpH) * 2.0f;
    yB = 1.0f - ((y + size) / s_vpH) * 2.0f;

    v[0][0] = x0; v[0][1] = yT; v[0][2] = u0; v[0][3] = v0;
    v[1][0] = x0; v[1][1] = yB; v[1][2] = u0; v[1][3] = v1;
    v[2][0] = x1; v[2][1] = yT; v[2][2] = u1; v[2][3] = v0;
    v[3][0] = x1; v[3][1] = yT; v[3][2] = u1; v[3][3] = v0;
    v[4][0] = x0; v[4][1] = yB; v[4][2] = u0; v[4][3] = v1;
    v[5][0] = x1; v[5][1] = yB; v[5][2] = u1; v[5][3] = v1;

    glUniform4f(s_locColor, 1.0f, 1.0f, 1.0f, a);
    glBindTexture(GL_TEXTURE_2D, s_emojiTex);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(v), v);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* Text with an emoji in front of it, the pair centred on cx. */
static void Nu_DrawEmojiLine(int e, const char* text, float cx, float y, int px, float r, float g, float b)
{
    const float size = (float)px * 1.5f;
    const float gap  = (float)px * 0.5f;
    const float tw   = Nu_TextWidth(text, px);
    const float w    = (e >= 0 ? size + gap : 0.0f) + tw;
    float       x    = cx - w * 0.5f;
    if (e >= 0)
    {
        Nu_DrawEmoji(e, x, y + ((float)px - size) * 0.5f, size, 1.0f);
        x += size + gap;
    }
    Nu_DrawText(text, x, y, px, r, g, b, 1.0f);
}

/* A line that says a like and a dislike with the thumbs emoji instead of the
 * words: these two bytes in it are drawn as the pictures. */
#define NU_UP   "\001"
#define NU_DOWN "\002"

/* Walks such a line: measures it, and draws it from x when draw is set. Where
 * the emoji sheet did not load the words stand in, or the line would have
 * holes in it. */
static float Nu_MixedLine(const char* s, float x, float y, int px, float r, float g, float b, int draw)
{
    const float size  = (float)px * 1.35f;
    const float gap   = (float)px * 0.2f;
    const int   icons = Nu_EmojiReady();
    const float x0    = x;
    char        run[128];
    int         n = 0;

    for (;; s++)
    {
        const int thumb = (*s == NU_UP[0] || *s == NU_DOWN[0]);
        if (thumb && !icons)
        {
            const char* w = (*s == NU_UP[0]) ? "like" : "dislike";
            for (; *w && n < (int)sizeof(run) - 1; w++) run[n++] = *w;
            continue;
        }
        if (*s && !thumb && n < (int)sizeof(run) - 1)
        {
            run[n++] = *s;
            continue;
        }
        run[n] = '\0';
        if (n > 0)
        {
            if (draw) Nu_DrawText(run, x, y, px, r, g, b, 1.0f);
            x += Nu_TextWidth(run, px);
            n = 0;
        }
        if (!*s)
        {
            break;
        }
        if (thumb)
        {
            x += gap;
            if (draw)
            {
                Nu_DrawEmoji(*s == NU_UP[0] ? SHNET_EMOJI_THUMBS_UP : SHNET_EMOJI_THUMBS_DOWN, x,
                             y + ((float)px - size) * 0.5f, size, 1.0f);
            }
            x += size + gap;
        }
        else
        {
            run[n++] = *s; /* the run was full: this character starts the next */
        }
    }
    return x - x0;
}

static void Nu_DrawMixedCentered(const char* s, float cx, float y, int px, float r, float g, float b)
{
    Nu_MixedLine(s, cx - Nu_MixedLine(s, 0.0f, y, px, r, g, b, 0) * 0.5f, y, px, r, g, b, 1);
}

/* ------------------------------------------------------------------ */
/* Composer                                                            */
/* ------------------------------------------------------------------ */

/* What Nu_DrawComposer laid out, for the pointer (viewport pixels, y down). */
static struct
{
    int   valid;
    float colX[3], colW[3];
    float listTop, rowH;
    int   half;
    float closeX, closeY, closeS;
    float leaveX, leaveY, leaveW, leaveH;
} s_cmp;

static void Nu_DrawComposer(int px)
{
    const float pad   = (float)px * 0.9f;
    const float rowH  = (float)px * 1.45f;
    const float w     = s_vpW * 0.58f < 560.0f ? (s_vpW - 32.0f < 560.0f ? s_vpW - 32.0f : 560.0f) : s_vpW * 0.58f;
    const float h     = pad * 2.0f + rowH * (1.4f + (float)NU_COMPOSER_ROWS + 0.4f + 2.0f + 1.8f + 1.3f + 0.95f);
    const float x     = (s_vpW - w) * 0.5f;
    const float y     = s_vpH * 0.10f;
    const int   col   = ShNetMemo_ComposerColumn();
    const float usable = w - pad * 4.0f;
    const float colWs[3] = { usable * 0.40f, usable * 0.33f, usable * 0.27f };
    const int   half  = NU_COMPOSER_ROWS / 2;
    float       ty;
    int         i;
    char        buf[128];

    Nu_Panel(x, y, w, h, 1.0f);

    ty = y + pad;
    Nu_DrawText("LEAVE A MESSAGE", x + pad, ty, px, 0.82f, 0.79f, 0.70f, 1.0f);

    /* Close box, top right: the way out for a pointer or a finger. */
    s_cmp.closeS = rowH * 1.05f;
    s_cmp.closeX = x + w - pad * 0.6f - s_cmp.closeS;
    s_cmp.closeY = y + pad * 0.5f;
    Nu_FillPx(s_cmp.closeX, s_cmp.closeY, s_cmp.closeS, s_cmp.closeS, 0.30f, 0.08f, 0.07f, 0.85f);
    Nu_DrawTextCentered("X", s_cmp.closeX + s_cmp.closeS * 0.5f, s_cmp.closeY + (s_cmp.closeS - (float)px) * 0.5f,
                        px, 0.95f, 0.88f, 0.84f, 1.0f);
    ty += rowH * 1.4f;

    s_cmp.listTop = ty;
    s_cmp.rowH    = rowH;
    s_cmp.half    = half;

    for (i = 0; i < 3; i++)
    {
        const int   isPhrase = (i == 0);
        const int   isEmote  = (i == 2);
        const int   sel      = ShNetMemo_ComposerIndex(i);
        const int   total    = ShNetMemo_ComposerCount(i);
        const float colW     = colWs[i];
        const float cx       = x + pad + (i > 0 ? colWs[0] + pad : 0.0f) + (i > 1 ? colWs[1] + pad : 0.0f);
        float       cy       = ty;
        int         k;

        s_cmp.colX[i] = cx - pad * 0.4f;
        s_cmp.colW[i] = colW + pad * 0.8f;

        if (col == i)
        {
            Nu_FillPx(cx - pad * 0.4f, cy - pad * 0.3f, colW + pad * 0.8f, rowH * (float)NU_COMPOSER_ROWS + pad * 0.3f,
                      0.16f, 0.16f, 0.14f, 0.55f);
        }
        /* The entry a click on its row would take. */
        Nu_FillPx(cx - pad * 0.4f, cy + rowH * (float)half - rowH * 0.12f, colW + pad * 0.8f, rowH,
                  0.30f, 0.26f, 0.18f, col == i ? 0.45f : 0.20f);

        for (k = -half; k <= half; k++)
        {
            /* Wrap the visible window so the list reads as a wheel: the entry
             * above the first is the last, which is how it navigates. */
            int idx = ((sel + k) % total + total) % total;
            int on  = (k == 0);
            /* The word column lists "type your own" first where the server
             * takes typed words; the table follows it. */
            const int   wbase   = (i == 1) ? ShNetMemo_ComposerWordBase() : 0;
            const int   isTyped = (i == 1 && wbase && idx == 0);
            const char* label = isPhrase ? ShNetMemo_Phrase(idx)
                              : isEmote  ? (idx == 0 ? "(none)" : ShNetMemo_Emote(idx))
                              : isTyped  ? "" : ShNetMemo_Word(idx - wbase);
            float tx = cx + (on ? (float)px * 0.4f : 0.0f);
            int   lpx = isEmote ? (int)((float)px * 0.85f) : px;

            if (isEmote)
            {
                if (idx > 0)
                {
                    const float isz = rowH * 0.92f;
                    Nu_DrawEmoji(idx - 1, tx, cy - (isz - (float)px) * 0.5f, isz, on ? 1.0f : 0.55f);
                    tx += isz + (float)px * 0.35f;
                }
            }
            else if (isPhrase)
            {
                /* Show the template with its slot filled by a placeholder, so
                 * the player reads a sentence rather than a printf string. */
                const char* p = label;
                int         o = 0;
                while (*p && o < (int)sizeof(buf) - 8)
                {
                    if (p[0] == '%' && p[1] == 's')
                    {
                        buf[o++] = '_'; buf[o++] = '_'; buf[o++] = '_';
                        p += 2;
                        continue;
                    }
                    buf[o++] = *p++;
                }
                buf[o] = '\0';
                label  = buf;
            }
            else if (isTyped)
            {
                /* What was typed, with a caret while the keyboard is up for
                 * it, or the invitation to type. A long word is drawn smaller
                 * rather than across the next column. */
                const char* t = ShNetMemo_ComposerTyped();
                float       avail = colW - (float)px * 0.4f, tw;
                if (ShNetMemo_ComposerTyping())
                    snprintf(buf, sizeof(buf), "%s%s", t, ((SDL_GetTicks() / 400u) & 1u) ? "_" : " ");
                else
                    snprintf(buf, sizeof(buf), "%s", t[0] ? t : "[ type your own ]");
                label = buf;
                tw    = Nu_TextWidth(label, lpx);
                if (tw > avail && tw > 0.0f)
                {
                    lpx = (int)((float)lpx * avail / tw);
                    if (lpx < (int)((float)px * 0.5f)) lpx = (int)((float)px * 0.5f);
                }
            }
            else
            {
                const char* grp = ShNetMemo_WordGroup(idx - wbase);
                if (grp && !on)
                {
                    Nu_DrawTextRight(grp, cx + colW, cy, (int)((float)px * 0.8f),
                                     0.38f, 0.42f, 0.38f, 1.0f);
                }
            }

            Nu_DrawText(label, tx, cy + (float)(px - lpx) * 0.5f * (isEmote ? 0.0f : 1.0f), lpx,
                        on ? 0.92f : 0.46f,
                        on ? 0.88f : 0.45f,
                        on ? 0.72f : 0.43f, on ? 1.0f : 0.85f);
            cy += rowH;
        }
    }

    ty += rowH * (float)NU_COMPOSER_ROWS + rowH * 0.4f;
    ShNetMemo_ComposerPreview(buf, (int)sizeof(buf));
    Nu_DrawEmojiLine(ShNetMemo_ComposerEmoji(), buf, x + w * 0.5f, ty + rowH * 0.3f, (int)((float)px * 1.3f),
                     0.88f, 0.84f, 0.62f);
    ty += rowH * 2.0f;

    s_cmp.leaveW = w * 0.36f;
    s_cmp.leaveH = rowH * 1.35f;
    s_cmp.leaveX = x + (w - s_cmp.leaveW) * 0.5f;
    s_cmp.leaveY = ty;
    Nu_FillPx(s_cmp.leaveX, s_cmp.leaveY, s_cmp.leaveW, s_cmp.leaveH, 0.40f, 0.12f, 0.09f, 0.90f);
    Nu_DrawTextCentered("Leave Message", x + w * 0.5f, s_cmp.leaveY + (s_cmp.leaveH - (float)px) * 0.5f, px,
                        0.98f, 0.93f, 0.86f, 1.0f);
    ty += rowH * 1.8f;

    Nu_DrawTextCentered(ShNetMemo_ComposerTyping()
                            ? "Type the word, then Enter.  Esc gives it up"
                            : "Click or tap an entry, wheel or drag a column to scroll.  Enter next, Cancel close",
                        x + w * 0.5f, ty, (int)((float)px * 0.85f), 0.42f, 0.42f, 0.40f, 1.0f);
    if (ShNetMemo_ComposerWordBase())
    {
        ty += rowH * 0.95f;
        Nu_DrawMixedCentered("A message stays 7 days, and a day longer for each " NU_UP " it gets",
                             x + w * 0.5f, ty, (int)((float)px * 0.85f), 0.42f, 0.42f, 0.40f);
    }
    s_cmp.valid = 1;
}

/* The composer for a mouse or a finger, once a frame from the game while it is
 * open (the layout is the last frame's). A press inside a column that moves
 * more than half a row is a drag and scrolls that column a row per row; one
 * that does not is a tap, acted on at the release: the close box closes, the
 * button leaves the message, an entry is picked (the one already picked moves
 * on to the next column, or leaves the message from the last). */
void ShNetUi_ComposerPointer(void)
{
    static int   s_prevHeld, s_dragCol = -1, s_dragApplied, s_dragging, s_pressOk;
    static float s_pressX, s_pressY;
    float        nx, ny, mx, my;
    int          held, pressed, released, have, c, notches;

    if (!ShNetMemo_ComposerActive() || !s_cmp.valid)
    {
        s_prevHeld = Pc_MouseCursor_LeftHeld();
        s_dragCol  = -1;
        return;
    }
    Pc_MouseCursor_Show();

    have     = Pc_MouseCursor_ViewportPos(&nx, &ny);
    held     = Pc_MouseCursor_LeftHeld();
    pressed  = Pc_MouseCursor_LeftClicked();
    released = s_prevHeld && !held;
    s_prevHeld = held;
    mx = nx * s_vpW;
    my = ny * s_vpH;

#define NU_CMP_COL_AT(px_, py_, out_)                                                                          \
    do {                                                                                                       \
        int q_;                                                                                                \
        (out_) = -1;                                                                                           \
        for (q_ = 0; q_ < 3; q_++)                                                                             \
            if ((px_) >= s_cmp.colX[q_] && (px_) < s_cmp.colX[q_] + s_cmp.colW[q_] &&                          \
                (py_) >= s_cmp.listTop && (py_) < s_cmp.listTop + s_cmp.rowH * (float)NU_COMPOSER_ROWS)        \
                (out_) = q_;                                                                                   \
    } while (0)

    notches = Pc_MouseCursor_WheelNotches();
    if (notches && have)
    {
        NU_CMP_COL_AT(mx, my, c);
        ShNetMemo_ComposerStep(c >= 0 ? c : ShNetMemo_ComposerColumn(), -notches);
    }

    if (pressed && have)
    {
        s_pressOk     = 1;
        s_pressX      = mx;
        s_pressY      = my;
        s_dragging    = 0;
        s_dragApplied = 0;
        NU_CMP_COL_AT(mx, my, s_dragCol);
    }
    if (s_pressOk && held && have && s_dragCol >= 0)
    {
        const float dy = s_pressY - my;
        if (!s_dragging && (dy > s_cmp.rowH * 0.5f || dy < -s_cmp.rowH * 0.5f))
            s_dragging = 1;
        if (s_dragging)
        {
            const int steps = (int)(dy / s_cmp.rowH + (dy >= 0.0f ? 0.5f : -0.5f));
            if (steps != s_dragApplied)
            {
                ShNetMemo_ComposerStep(s_dragCol, steps - s_dragApplied);
                s_dragApplied = steps;
            }
        }
    }
    if (s_pressOk && released)
    {
        const float x = have ? mx : s_pressX, y = have ? my : s_pressY;
        s_pressOk = 0;
        if (!s_dragging)
        {
            const int onClose = x >= s_cmp.closeX && x < s_cmp.closeX + s_cmp.closeS && y >= s_cmp.closeY &&
                                y < s_cmp.closeY + s_cmp.closeS;
            /* A tap anywhere else while the word is being typed takes the
             * word as it stands first: a phone keyboard's own Enter is easy
             * to miss, and the button below it is the obvious thing to press. */
            if (!onClose && ShNetMemo_ComposerTyping())
            {
                ShNetChat_PromptAccept();
            }
            if (onClose)
            {
                ShNetMemo_ComposerClose();
            }
            else if (x >= s_cmp.leaveX && x < s_cmp.leaveX + s_cmp.leaveW && y >= s_cmp.leaveY &&
                     y < s_cmp.leaveY + s_cmp.leaveH)
            {
                ShNetMemo_ComposerPlace();
            }
            else
            {
                NU_CMP_COL_AT(x, y, c);
                if (c >= 0 && c == s_dragCol)
                {
                    const int k = (int)((y - s_cmp.listTop) / s_cmp.rowH) - s_cmp.half;
                    if (k == 0 && ShNetMemo_ComposerColumn() == c)
                    {
                        ShNetMemo_ComposerAdvance(c);
                    }
                    else
                    {
                        ShNetMemo_ComposerSet(c, ShNetMemo_ComposerIndex(c) + k);
                        /* Picking "type your own" with a tap is asking for the
                         * keyboard: one tap on a phone, not two. */
                        if (c == 1 && ShNetMemo_ComposerWordBase() && ShNetMemo_ComposerIndex(1) == 0)
                        {
                            ShNetMemo_ComposerType();
                        }
                    }
                }
            }
        }
        s_dragging = 0;
        s_dragCol  = -1;
    }
#undef NU_CMP_COL_AT
}

/* ------------------------------------------------------------------ */
/* The marker under your feet                                          */
/* ------------------------------------------------------------------ */

/* Where the thumbs a finger can tap were drawn (viewport pixels, y down). */
static struct
{
    int          valid;
    unsigned int ms;
    float        x[2], y, w[2], h;
} s_vote;

/* Touch votes with the thumbs beside the message; a pad or keyboard player
 * reads which button does it. */
static int Nu_TouchVoting(void)
{
#if NU_TOUCH
    return Pc_Touch_UsedRecently();
#else
    return 0;
#endif
}

/* The key or pad button for the game's accept or cancel, by the input used
 * last, through the active control scheme's binds. "" when unbound. */
static void Nu_VoteKey(int like, char* out, int cap)
{
    extern int         g_DebugThirdPersonCam;
    extern int         PsyX_Pad_LastInputWasPad(void);
    extern int         PsyX_Pad_ConnectedControllerType(void);
    /* Accept is Start and Cross (or Circle), cancel up to three face buttons:
     * name a face button, Cross first, then Circle, the two a player expects. */
    static const unsigned short order[] = { 1u << 14, 1u << 13, 1u << 12, 1u << 15, 1u << 11,
                                            1u << 10, 1u << 9,  1u << 8,  1u << 3,  1u << 0 };
    const unsigned int btns = ShNetMemo_VoteButton(like);
    const int          pad  = PsyX_Pad_LastInputWasPad();
    unsigned short     bit  = 0;
    const char*        b;
    size_t             i;

    for (i = 0; i < sizeof(order) / sizeof(order[0]) && !bit; i++)
        if (btns & order[i])
            bit = order[i];
    b = PcConfig_BindName(bit, pad, g_DebugThirdPersonCam ? 1 : 0, 0);
    if (!b[0])
        out[0] = '\0';
    else
        snprintf(out, (size_t)cap, "%s", pad ? Pc_BindPanel_PadLabel(b, PsyX_Pad_ConnectedControllerType())
                                             : Pc_BindPanel_KeyLabel(b));
}

static void Nu_VoteHint(char* out, int cap)
{
    char k[32], up[48], down[48];

    Nu_VoteKey(1, k, (int)sizeof(k));
    if (k[0]) snprintf(up, sizeof(up), "Like (%s)", k);
    else      snprintf(up, sizeof(up), "Like");
    Nu_VoteKey(0, k, (int)sizeof(k));
    if (k[0]) snprintf(down, sizeof(down), "Dislike (%s)", k);
    else      snprintf(down, sizeof(down), "Dislike");
    snprintf(out, (size_t)cap, NU_UP " %s       " NU_DOWN " %s", up, down);
}

/* A finger lifted over a thumb drawn beside the message votes, the way accept
 * and cancel do on a pad. From the game loop, next to the pad's vote. */
void ShNetUi_VoteTouch(void)
{
#if NU_TOUCH
    float nx, ny, mx, my;
    int   x, y, i;

    if (!s_vote.valid || SDL_GetTicks() - s_vote.ms > 250u)
        return;
    if (!Pc_MouseCursor_TouchReleased(&x, &y) || !Pc_MouseCursor_TouchViewportPos(&nx, &ny))
        return;
    mx = nx * s_vpW;
    my = ny * s_vpH;
    for (i = 0; i < 2; i++)
    {
        if (mx >= s_vote.x[i] && mx < s_vote.x[i] + s_vote.w[i] && my >= s_vote.y && my < s_vote.y + s_vote.h)
        {
            ShNetMemo_VoteInput(i == 0, i == 1);
            s_vote.valid = 0;
            return;
        }
    }
#endif
}

static void Nu_DrawNearbyMemo(int px)
{
    const int        idx = ShNetMemo_NearestReadable();
    const ShNetMemo* m;
    char             text[128];
    char             sub[128];
    const char*      hint = "";
    char             hintBuf[128];
    int              thumbs = 0; /* touch: tappable thumbs in place of the hint line */
    int              big = (int)((float)px * 1.4f);
    const int        small = (int)((float)px * 0.9f);
    const float      tsz = (float)small * 2.2f; /* a thumb a fingertip finds */
    const float      tgap = (float)small * 0.4f;
    const float      tw0 = tsz + tgap + Nu_TextWidth("Like", small);
    const float      tw1 = tsz + tgap + Nu_TextWidth("Dislike", small);
    const float      tspan = tw0 + (float)small * 3.0f + tw1;
    float            y;

    s_vote.valid = 0;
    if (idx < 0)
    {
        return;
    }
    m = ShNet_Memo(idx);
    if (!m)
    {
        return;
    }

    ShNetMemo_Text(m, text, (int)sizeof(text));
    y = s_vpH * 0.80f;

    if ((m->kind & 0x0F) == SHNET_MARK_MEMO)
    {
        /* Likes and dislikes are separate counts on a server that keeps them
         * so; an older one has the one number. */
        if (ShNet_ServerFlags() & SHNET_SF_MEMO2)
            snprintf(sub, sizeof(sub), "- %s      " NU_UP " %d    " NU_DOWN " %d", m->owner[0] ? m->owner : "someone",
                     (int)m->likes, (int)m->dislikes);
        else
            snprintf(sub, sizeof(sub), "- %s   (%+d)", m->owner[0] ? m->owner : "someone", (int)m->rating);
        if (ShNetMemo_Votable(m))
        {
            if (Nu_TouchVoting())
                thumbs = 1;
            else
            {
                Nu_VoteHint(hintBuf, (int)sizeof(hintBuf));
                hint = hintBuf;
            }
        }
        else if (m->mine > 0)      hint = "Your vote: " NU_UP;
        else if (m->mine < 0)      hint = "Your vote: " NU_DOWN;
    }
    else
    {
        sub[0] = '\0';
    }

    {
        const float ew   = (ShNetMemo_MemoEmoji(m) >= 0) ? (float)big * 2.0f : 0.0f;
        const float room = s_vpW * 0.94f - (float)px * 2.0f;
        float       tw   = Nu_TextWidth(text, big) + ew;
        float       sw, hw, bw, bx;
        /* A typed word can make a line wider than a phone held upright. */
        if (tw > room && tw > 0.0f)
        {
            big = (int)((float)big * room / tw);
            tw  = Nu_TextWidth(text, big) + ((ew > 0.0f) ? (float)big * 2.0f : 0.0f);
        }
        sw = Nu_MixedLine(sub, 0.0f, 0.0f, small, 0.0f, 0.0f, 0.0f, 0);
        hw = Nu_MixedLine(hint, 0.0f, 0.0f, small, 0.0f, 0.0f, 0.0f, 0);
        bw = tw > sw ? tw : sw;
        if (hw > bw) bw = hw;
        if (thumbs && tspan > bw) bw = tspan;
        bx = (s_vpW - bw) * 0.5f - (float)px;
        Nu_Panel(bx, y - (float)px * 0.5f, bw + (float)px * 2.0f,
                 (float)big * 2.6f + (float)small * 0.3f +
                     (thumbs ? tsz + (float)small * 0.8f : hint[0] ? (float)small * 1.8f : 0.0f), 0.85f);
    }

    {
        const int kind = m->kind & 0x0F;
        if (kind == SHNET_MARK_DEATH)
            Nu_DrawTextCentered(text, s_vpW * 0.5f, y, big, 0.80f, 0.42f, 0.40f, 1.0f);
        else
            Nu_DrawEmojiLine(ShNetMemo_MemoEmoji(m), text, s_vpW * 0.5f, y, big, 0.88f, 0.84f, 0.62f);
    }

    if (sub[0])
    {
        Nu_DrawMixedCentered(sub, s_vpW * 0.5f, y + (float)big * 1.3f, small, 0.48f, 0.48f, 0.46f);
    }
    if (hint[0])
    {
        Nu_DrawMixedCentered(hint, s_vpW * 0.5f, y + (float)big * 1.3f + (float)small * 1.8f, small,
                             0.62f, 0.60f, 0.48f);
    }
    if (thumbs)
    {
        const float top = y + (float)big * 1.3f + (float)small * 1.6f;
        const float x0  = s_vpW * 0.5f - tspan * 0.5f;
        const float x1  = x0 + tw0 + (float)small * 3.0f;
        const float ty  = top + (tsz - (float)small) * 0.5f;

        if (Nu_EmojiReady())
        {
            Nu_DrawEmoji(SHNET_EMOJI_THUMBS_UP, x0, top, tsz, 1.0f);
            Nu_DrawEmoji(SHNET_EMOJI_THUMBS_DOWN, x1, top, tsz, 1.0f);
        }
        Nu_DrawText("Like", x0 + tsz + tgap, ty, small, 0.62f, 0.60f, 0.48f, 1.0f);
        Nu_DrawText("Dislike", x1 + tsz + tgap, ty, small, 0.62f, 0.60f, 0.48f, 1.0f);
        /* Half a line of slack round each, for a fingertip. */
        s_vote.x[0]  = x0 - (float)small * 0.5f;
        s_vote.w[0]  = tw0 + (float)small;
        s_vote.x[1]  = x1 - (float)small * 0.5f;
        s_vote.w[1]  = tw1 + (float)small;
        s_vote.y     = top - (float)small * 0.5f;
        s_vote.h     = tsz + (float)small;
        s_vote.ms    = SDL_GetTicks();
        s_vote.valid = 1;
    }
}

/* ------------------------------------------------------------------ */
/* Entry points                                                        */
/* ------------------------------------------------------------------ */

void ShNetUi_PreloadGL(void)
{
    if (s_glReady == 0)
    {
        Nu_GlInit();
        Nu_FontInit();
    }
}

void ShNetUi_TogglePlayerList(void)
{
    if (!g_PcConfig.onlineEnabled && !g_PcConfig.onlineSteam)
    {
        return;
    }
    g_ShNetPlayerListOpen = !g_ShNetPlayerListOpen;
    if (g_ShNetPlayerListOpen)
    {
        ShNet_RequestRoster();
    }
}

static float Nu_DrawTextFit(const char* text, float x, float y, float maxW, int px,
                            float r, float g, float b, float a);

/* Width of the first n bytes of text at px, from the font's metrics alone
 * (no bake), for wrapping. */
static float Nu_MeasureText(const char* text, int n, int px)
{
    float scale, w = 0.0f;
    int   i, prev = 0;
    if (!s_fontOk || px < 6) return 0.0f;
    scale = stbtt_ScaleForPixelHeight(&s_font, (float)px);
    for (i = 0; i < n && text[i]; i++)
    {
        int cp = (unsigned char)text[i], adv, lsb;
        if (prev) w += (float)stbtt_GetCodepointKernAdvance(&s_font, prev, cp) * scale;
        stbtt_GetCodepointHMetrics(&s_font, cp, &adv, &lsb);
        w += (float)adv * scale;
        prev = cp;
    }
    return w + 4.0f;
}

/* Breaks text into rows no wider than maxW, at spaces where it can. Returns
 * the row count; starts[] / lens[] get each row (up to cap rows). */
#define NU_WRAP_MAX 12
static int Nu_Wrap(const char* text, float maxW, int px, int* starts, int* lens, int cap)
{
    const int total = (int)strlen(text);
    int       rows = 0, at = 0;
    while (at < total && rows < cap)
    {
        int n = total - at, sp = -1, k;
        if (n > NU_TEXT_MAX - 1 || Nu_MeasureText(text + at, n, px) > maxW)
        {
            for (k = 1; k <= n && k < NU_TEXT_MAX; k++)
            {
                if (Nu_MeasureText(text + at, k, px) > maxW) break;
                if (text[at + k - 1] == ' ') sp = k;
            }
            n = (k > 1) ? k - 1 : 1;
            if (sp > 0 && at + n < total && text[at + n] != ' ') n = sp;
        }
        starts[rows] = at;
        lens[rows]   = n;
        rows++;
        at += n;
        while (at < total && text[at] == ' ') at++;
    }
    return rows;
}

static void Nu_DrawWrapped(const char* text, const int* starts, const int* lens, int rows, float x, float* y,
                           float lh, int px, float r, float g, float b, float a)
{
    int k;
    for (k = 0; k < rows; k++)
    {
        char seg[NU_TEXT_MAX];
        int  len = lens[k] < NU_TEXT_MAX - 1 ? lens[k] : NU_TEXT_MAX - 1;
        memcpy(seg, text + starts[k], (size_t)len);
        seg[len] = '\0';
        if (a > 0.0f) Nu_DrawText(seg, x, *y, px, r, g, b, a);
        *y += lh;
    }
}

/* One colour per channel; a line of the game's own is grey. */
static void Nu_ChatColor(int scope, float* r, float* g, float* b)
{
    switch (scope)
    {
    case SHNET_CHAT_GLOBAL: *r = 0.72f; *g = 0.78f; *b = 0.90f; break;
    case SHNET_CHAT_GAME:   *r = 0.88f; *g = 0.80f; *b = 0.58f; break;
    case SHNET_CHAT_COOP:   *r = 0.64f; *g = 0.88f; *b = 0.66f; break;
    case SHNET_CHAT_ALL:    *r = 0.86f; *g = 0.86f; *b = 0.86f; break;
    case SHNETCHAT_PM:      *r = 0.92f; *g = 0.70f; *b = 0.95f; break;
    default:                *r = 0.70f; *g = 0.70f; *b = 0.70f; break;
    }
}

/* The line as drawn: one from another channel than the chosen one (and on
 * All, every one) says where it came from. */
static const char* Nu_ChatLine(int i, char* buf, int cap)
{
    const char* t  = ShNetChat_LineText(i);
    const int   sc = ShNetChat_LineScope(i);
    if (sc >= 0 && (ShNetChat_Scope() == SHNET_CHAT_ALL || sc != ShNetChat_Scope()))
    {
        snprintf(buf, (size_t)cap, "[%s] %s", ShNetChat_ScopeName(sc), t);
        return buf;
    }
    return t;
}

static void Nu_DrawChat(int px)
{
    const int   n     = ShNetChat_LineCount();
    const int   comp  = ShNetChat_Composing();
    const float lh    = (float)px * 1.32f;
    const float x     = s_vpH * 0.03f;
    /* Typing on a touchscreen the keyboard covers the bottom half, so the box
     * moves up to sit under the top-edge buttons. */
    const float bot   = s_vpH * (ShNetChat_TouchTyping() ? 0.46f : comp ? 0.9f : 0.93f);
    /* Never wider than one atlas slot can hold: a wider row is refused by
     * Nu_Upload and drew as nothing, so a long line vanished as it was typed. */
    const float wrapW = s_vpW * 0.60f < (float)(NU_ATLAS_W - 32) ? s_vpW * 0.60f : (float)(NU_ATLAS_W - 32);
    char        compose[512];
    int         cs[NU_WRAP_MAX], cl[NU_WRAP_MAX];
    int         rows = 0, compRows = 0;
    float       y;
    int         i;

    if (n <= 0 && !comp)
    {
        return;
    }

    /* A line wider than the box wraps: the baker refuses very wide text, so
     * a long line would otherwise draw as nothing. */
    for (i = 0; i < n; i++)
    {
        int  st[NU_WRAP_MAX], ln[NU_WRAP_MAX];
        char lb[512];
        rows += Nu_Wrap(Nu_ChatLine(i, lb, (int)sizeof(lb)), wrapW, px, st, ln, NU_WRAP_MAX);
    }
    if (comp)
    {
        const int sc = ShNetChat_Scope();
        snprintf(compose, sizeof(compose), "[%s] %s_",
                 sc == SHNET_CHAT_ALL ? "All > Global" : ShNetChat_ScopeName(sc), ShNetChat_ComposeText());
        compRows = Nu_Wrap(compose, wrapW, px, cs, cl, NU_WRAP_MAX);
    }

    /* Backing slab only while composing -- idle lines float over the scene the
     * way a console-style feed does, so they never box off the corner. */
    if (comp)
    {
        float top = bot - lh * (float)(rows + compRows) - (float)px * 0.5f;
        Nu_Panel(x - (float)px * 0.5f, top, s_vpW * 0.62f, bot - top + lh,
                 0.85f);
    }

    y = bot - lh * (float)(rows + compRows);
    for (i = 0; i < n; i++)
    {
        char        lb[512];
        const char* t = Nu_ChatLine(i, lb, (int)sizeof(lb));
        float       cr, cg, cb;
        int         st[NU_WRAP_MAX], ln[NU_WRAP_MAX];
        const int   r = Nu_Wrap(t, wrapW, px, st, ln, NU_WRAP_MAX);
        float       nr, ng, nb;
        const int   nameLen = ShNetChat_LineName(i, &nr, &ng, &nb);
        const float y0      = y;
        Nu_ChatColor(ShNetChat_LineScope(i), &cr, &cg, &cb);
        Nu_DrawWrapped(t, st, ln, r, x, &y, lh, px, cr, cg, cb, ShNetChat_LineAlpha(i));
        /* The speaker's name in their colour: the same leading text drawn
         * again over the row, so it lands on the same glyphs, then the
         * channel tag before it put back in the channel's colour. */
        if (nameLen > 0 && r > 0 && ShNetChat_LineAlpha(i) > 0.0f)
        {
            const int pre = (t == lb) ? (int)(strlen(t) - strlen(ShNetChat_LineText(i))) : 0;
            const int end = pre + nameLen;
            if (end <= ln[0] && end < NU_TEXT_MAX)
            {
                char seg[NU_TEXT_MAX];
                memcpy(seg, t, (size_t)end);
                seg[end] = '\0';
                Nu_DrawText(seg, x, y0, px, nr, ng, nb, ShNetChat_LineAlpha(i));
                if (pre > 0)
                {
                    seg[pre] = '\0';
                    Nu_DrawText(seg, x, y0, px, cr, cg, cb, ShNetChat_LineAlpha(i));
                }
            }
        }
    }

    if (comp)
    {
        float cr, cg, cb;
        Nu_ChatColor(ShNetChat_Scope(), &cr, &cg, &cb);
        Nu_DrawWrapped(compose, cs, cl, compRows, x, &y, lh, px,
                       cr + 0.08f, cg + 0.08f, cb + 0.06f, 1.0f);
    }
}

/* Filled rect in viewport pixels (the selected-row highlight). */
static void Nu_FillPx(float x, float y, float w, float h,
                      float r, float g, float b, float a)
{
    const float x0 = (x / s_vpW) * 2.0f - 1.0f;
    const float x1 = ((x + w) / s_vpW) * 2.0f - 1.0f;
    const float yT = 1.0f - (y / s_vpH) * 2.0f;
    const float yB = 1.0f - ((y + h) / s_vpH) * 2.0f;
    Nu_Fill(x0, yT, x1, yB, r, g, b, a);
}

/* A plain white arrow with a black outline, generated once and drawn in the
 * overlay above the modal panel -- the game's own cursor is painted into the PSX
 * frame underneath and so is hidden by the panel. Generated rather than read
 * from VRAM (the earlier sprite path drew nothing on the title screen). The
 * hotspot is the tip at the top-left, placed at the pointer. */
#define NU_CUR_W 20
#define NU_CUR_H 28
static void Nu_DrawCursor(void)
{
    static unsigned char s_cur[NU_CUR_W * NU_CUR_H * 4];
    static int           s_curBuilt = 0;
    float  nx, ny, x, y, cw, ch;
    GLuint slot;

    if (!Pc_MouseCursor_ViewportPos(&nx, &ny))
    {
        return;
    }

    if (!s_curBuilt)
    {
        unsigned char inside[NU_CUR_W * NU_CUR_H];
        /* Arrowhead triangle: tip A(0,0), straight down the left edge to
         * B(0,H-1), across to the point C(0.62W, 0.62H). */
        const float ax = 0, ay = 0, bx = 0, by = NU_CUR_H - 1;
        const float ccx = NU_CUR_W * 0.62f, ccy = NU_CUR_H * 0.62f;
        int px, py, i, dx, dy;

        for (py = 0; py < NU_CUR_H; py++)
            for (px = 0; px < NU_CUR_W; px++)
            {
                float p = (float)px, q = (float)py;
                float d1 = (p - bx)  * (ay - by)  - (ax - bx)  * (q - by);
                float d2 = (p - ccx) * (by - ccy) - (bx - ccx) * (q - ccy);
                float d3 = (p - ax)  * (ccy - ay) - (ccx - ax) * (q - ay);
                int neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
                int pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
                inside[py * NU_CUR_W + px] = (unsigned char)(!(neg && pos));
            }
        for (i = 0; i < NU_CUR_W * NU_CUR_H * 4; i++) s_cur[i] = 0;
        for (py = 0; py < NU_CUR_H; py++)
            for (px = 0; px < NU_CUR_W; px++)
            {
                int o = (py * NU_CUR_W + px) * 4;
                if (inside[py * NU_CUR_W + px])
                {
                    s_cur[o] = s_cur[o + 1] = s_cur[o + 2] = 255; s_cur[o + 3] = 255;
                }
                else
                {
                    int edge = 0;
                    for (dy = -1; dy <= 1 && !edge; dy++)
                        for (dx = -1; dx <= 1; dx++)
                        {
                            int qx = px + dx, qy = py + dy;
                            if (qx >= 0 && qx < NU_CUR_W && qy >= 0 && qy < NU_CUR_H &&
                                inside[qy * NU_CUR_W + qx]) { edge = 1; break; }
                        }
                    if (edge) { s_cur[o] = s_cur[o + 1] = s_cur[o + 2] = 0; s_cur[o + 3] = 255; }
                }
            }
        s_curBuilt = 1;
    }

    /* Upload once into a permanent slot; reuse the handle every frame. Uploading
     * per frame leaked a slot per frame and exhausted the atlas. */
    if (!s_curSlot)
    {
        s_curSlot = Nu_Upload(s_cur, NU_CUR_W, NU_CUR_H);
    }
    slot = s_curSlot;
    if (!slot)
    {
        return;
    }
    ch = s_vpH * 0.055f;
    if (ch < 18.0f) ch = 18.0f;
    cw = ch * ((float)NU_CUR_W / (float)NU_CUR_H);
    x  = nx * s_vpW; /* tip (hotspot) at the pointer */
    y  = ny * s_vpH;
    Nu_Quad(slot,
            (x / s_vpW) * 2.0f - 1.0f, 1.0f - (y / s_vpH) * 2.0f,
            ((x + cw) / s_vpW) * 2.0f - 1.0f, 1.0f - ((y + ch) / s_vpH) * 2.0f,
            1.0f, 1.0f, 1.0f, 1.0f);
}

/* ---- Silent Hill styled co-op front end ----------------------------------
 * The game's own menus (inventory, save dialog) frame things with two nested
 * one-pixel boxes in blue (96,96,255) outside and (32,32,255) inside, and
 * light a selection with a blue gradient that fades into the dark. The layout
 * is the classic PC server-browser one: a framed page with a header, a body
 * of rows or a column table, buttons along the bottom and a key-hint bar. */

#define NU_SH_BLUE_HI_R 0.376f
#define NU_SH_BLUE_HI_G 0.376f
#define NU_SH_BLUE_LO_R 0.125f
#define NU_SH_BLUE_LO_G 0.125f

typedef struct { float x, y, w, h; } NuRect;

static void Nu_LinePx(float x, float y, float w, float h, float r, float g, float b, float a)
{
    Nu_FillPx(x, y, w, h, r, g, b, a);
}

static void Nu_BoxPx(float x, float y, float w, float h, float t, float r, float g, float b, float a)
{
    Nu_LinePx(x, y, w, t, r, g, b, a);
    Nu_LinePx(x, y + h - t, w, t, r, g, b, a);
    Nu_LinePx(x, y + t, t, h - 2.0f * t, r, g, b, a);
    Nu_LinePx(x + w - t, y + t, t, h - 2.0f * t, r, g, b, a);
}

/* The inventory's double frame. */
static void Nu_ShFrame(float x, float y, float w, float h, float t, float a)
{
    Nu_BoxPx(x, y, w, h, t, NU_SH_BLUE_HI_R, NU_SH_BLUE_HI_G, 1.0f, a);
    Nu_BoxPx(x + 2.0f * t, y + 2.0f * t, w - 4.0f * t, h - 4.0f * t, t,
             NU_SH_BLUE_LO_R, NU_SH_BLUE_LO_G, 1.0f, a);
}

/* Horizontal fade: the shader takes one colour per quad, so the gradient is
 * a run of thin strips. */
static void Nu_HFade(float x, float y, float w, float h,
                     float r, float g, float b, float a0, float a1)
{
    const int strips = 24;
    int       i;
    for (i = 0; i < strips; i++)
    {
        float t  = ((float)i + 0.5f) / (float)strips;
        float sx = (float)(int)(x + w * (float)i / (float)strips + 0.5f);
        float ex = (float)(int)(x + w * (float)(i + 1) / (float)strips + 0.5f);
        Nu_FillPx(sx, y, ex - sx, h, r, g, b, a0 + (a1 - a0) * t);
    }
}

static void Nu_VFade(float x, float y, float w, float h,
                     float r, float g, float b, float a0, float a1)
{
    const int strips = 24;
    int       i;
    for (i = 0; i < strips; i++)
    {
        float t  = ((float)i + 0.5f) / (float)strips;
        float sy = (float)(int)(y + h * (float)i / (float)strips + 0.5f);
        float ey = (float)(int)(y + h * (float)(i + 1) / (float)strips + 0.5f);
        Nu_FillPx(x, sy, w, ey - sy, r, g, b, a0 + (a1 - a0) * t);
    }
}

static float Nu_TextH(int px)
{
    int w = 0, h = 0;
    return Nu_Text("Ag", px, &w, &h) ? (float)h : (float)px;
}

/* Text clipped to a width by dropping characters off the end. */
static float Nu_DrawTextFit(const char* text, float x, float y, float maxW, int px,
                           float r, float g, float b, float a)
{
    char buf[128];
    int  n;
    if (Nu_TextWidth(text, px) <= maxW)
    {
        return Nu_DrawText(text, x, y, px, r, g, b, a);
    }
    SDL_strlcpy(buf, text, sizeof(buf));
    for (n = (int)strlen(buf); n > 1; n--)
    {
        buf[n - 1] = '\0';
        buf[n - 2] = '.';
        if (Nu_TextWidth(buf, px) <= maxW) break;
    }
    return Nu_DrawText(buf, x, y, px, r, g, b, a);
}

/* A row's "Label:  Value" text, split for two-column drawing. */
static int Nu_SplitRow(const char* row, char* label, int lcap, char* value, int vcap)
{
    const char* sep = strstr(row, ":  ");
    if (!sep)
    {
        SDL_strlcpy(label, row, (size_t)lcap);
        value[0] = '\0';
        return 0;
    }
    {
        int n = (int)(sep - row);
        if (n >= lcap) n = lcap - 1;
        memcpy(label, row, (size_t)n);
        label[n] = '\0';
    }
    sep += 3;
    while (*sep == ' ') sep++;
    SDL_strlcpy(value, sep, (size_t)vcap);
    return 1;
}

/* Rows that leave a page rather than act on it go on the button bar. */
static int Nu_IsFooterRow(const char* row)
{
    return strcmp(row, "Back") == 0 || strcmp(row, "Refresh") == 0;
}

/* One line beside a plain menu choice, for a player who has never hosted. */
static const char* Nu_RowHint(const char* row)
{
    if (strcmp(row, "Host Game") == 0)             return "Open a room for friends or anyone";
    if (strcmp(row, "Join Game") == 0)             return "Find an open room, or use a code";
    if (strcmp(row, "Browse Server Rooms") == 0)   return "Public rooms on the community server";
    if (strcmp(row, "Join by IP...") == 0)         return "Connect straight to a friend's PC";
    if (strcmp(row, "Enter Room Code...") == 0)    return "The four digits a host shared";
    if (strcmp(row, "Join a Friend (Steam)") == 0) return "Through a Steam invite";
    return NULL;
}

#define NU_COOP_MAX_ROWS 260 /* the room list can run to a few pages */
/* Body rows that do not fit the panel scroll: the window's first row, and how
 * many rows lie outside it either way (for the header's "N-M of T"). */
static int s_bodyTop, s_bodyAbove, s_bodyBelow;

static void Nu_DrawCoopMenu(int px)
{
    const int   n        = Pc_CoopMenu_RowCount() < NU_COOP_MAX_ROWS ? Pc_CoopMenu_RowCount() : NU_COOP_MAX_ROWS;
    const int   view     = Pc_CoopMenu_View();
    const int   editing  = Pc_CoopMenu_Editing();
    /* The chat box open over the menu owns the pointer as a text field does. */
    const int   noPoint  = editing || ShNetChat_IsOpen();
    const int   sel      = Pc_CoopMenu_Selected();
    const int   pxSmall  = (int)((float)px * 0.74f);
    const int   pxTitle  = (int)((float)px * 1.30f);
    /* The PSX frame is one pixel at 240 lines; scaled that far it reads as a
     * slab, so it grows at half that rate. */
    const float t        = (s_vpH / 480.0f) < 1.0f ? 1.0f : (float)(int)(s_vpH / 480.0f + 0.5f);
    const float pad      = (float)px * 1.15f;
    const float rowH     = (float)px * 1.85f;
    const float btnH     = (float)px * 1.75f;
    char        rowText[NU_COOP_MAX_ROWS][96];
    int         footer[NU_COOP_MAX_ROWS];
    NuRect      rect[NU_COOP_MAX_ROWS];
    int         bodyIdx[NU_COOP_MAX_ROWS], bodyN = 0;
    int         footIdx[NU_COOP_MAX_ROWS], footN = 0;
    char        status[160];
    float       panelW, panelH, panelX, panelY, headerH, bodyH, statusH, footerH, hintH;
    float       bodyY, x0, x1, y;
    int         i;

    memset(rect, 0, sizeof(rect)); /* rows scrolled out of the window have no rectangle */
    for (i = 0; i < n; i++)
    {
        Pc_CoopMenu_RowText(i, rowText[i], (int)sizeof(rowText[i]));
        footer[i] = Nu_IsFooterRow(rowText[i]);
        if (footer[i]) footIdx[footN++] = i;
        else           bodyIdx[bodyN++] = i;
    }
    Pc_CoopMenu_StatusText(status, sizeof(status));

    /* ---- geometry ---- */
    panelW = s_vpW * ((view == PC_COOP_VIEW_ROOMS || view == PC_COOP_VIEW_ONLINE) ? 0.62f : 0.54f);
    if (panelW < 440.0f) panelW = (s_vpW - 32.0f < 440.0f) ? s_vpW - 32.0f : 440.0f;
    if (panelW > 980.0f) panelW = 980.0f;
    headerH = pad * 0.8f + Nu_TextH(pxSmall) + (float)pxTitle * 1.15f + pad * 0.35f;
    statusH = (status[0] || editing) ? (editing ? Nu_TextH(pxSmall) + rowH * 1.25f : Nu_TextH(pxSmall) + pad * 0.7f) : 0.0f;
    footerH = footN ? btnH + pad * 0.8f : 0.0f;
    hintH   = Nu_TextH(pxSmall) + pad * 0.7f;
    /* More body rows than the screen holds (a long room list): a window of
     * them that follows the selection, or the mouse wheel, with the selection
     * then following the window. The rows outside it keep no rectangle. */
    {
        const int   table   = (view == PC_COOP_VIEW_ROOMS || view == PC_COOP_VIEW_PLAYERS || view == PC_COOP_VIEW_ONLINE);
        const float colH    = table ? rowH * 0.9f : 0.0f;
        const float avail   = (s_vpH - 24.0f) - (headerH + pad * 0.5f + colH + pad * 0.5f + statusH + footerH + hintH);
        int         maxBody = (int)(avail / rowH);
        if (maxBody < 3) maxBody = 3;
        s_bodyAbove = s_bodyBelow = 0;
        if (bodyN > maxBody)
        {
            const int notches = noPoint ? 0 : Pc_MouseCursor_WheelNotches();
            int       selPos  = -1, k;
            for (k = 0; k < bodyN; k++)
            {
                if (bodyIdx[k] == sel) selPos = k;
            }
            if (notches)
            {
                s_bodyTop -= notches;
            }
            else if (selPos >= 0)
            {
                if (selPos < s_bodyTop)            s_bodyTop = selPos;
                if (selPos >= s_bodyTop + maxBody) s_bodyTop = selPos - maxBody + 1;
            }
            if (s_bodyTop > bodyN - maxBody) s_bodyTop = bodyN - maxBody;
            if (s_bodyTop < 0)               s_bodyTop = 0;
            if (notches && selPos >= 0 && (selPos < s_bodyTop || selPos >= s_bodyTop + maxBody))
            {
                Pc_CoopMenu_SetSelected(bodyIdx[selPos < s_bodyTop ? s_bodyTop : s_bodyTop + maxBody - 1]);
            }
            s_bodyAbove = s_bodyTop;
            s_bodyBelow = bodyN - s_bodyTop - maxBody;
            for (k = 0; k < maxBody; k++)
            {
                bodyIdx[k] = bodyIdx[k + s_bodyTop];
            }
            bodyN = maxBody;
        }
        else
        {
            s_bodyTop = 0;
        }
        bodyH = rowH * (float)bodyN + colH;
        if (table && bodyH < rowH * 6.0f) bodyH = rowH * 6.0f;
    }
    panelH  = headerH + pad * 0.5f + bodyH + pad * 0.5f + statusH + footerH + hintH;
    if (panelH > s_vpH - 24.0f) panelH = s_vpH - 24.0f;
    panelX = (s_vpW - panelW) * 0.5f;
    panelY = (s_vpH - panelH) * 0.5f;
    x0     = panelX + pad;
    x1     = panelX + panelW - pad;
    bodyY  = panelY + headerH + pad * 0.5f;

    /* Row rectangles, shared by hit-testing and drawing so they cannot drift. */
    y = bodyY + ((view == PC_COOP_VIEW_ROOMS || view == PC_COOP_VIEW_PLAYERS || view == PC_COOP_VIEW_ONLINE)
                     ? rowH * 0.9f : 0.0f);
    for (i = 0; i < bodyN; i++)
    {
        rect[bodyIdx[i]].x = x0;
        rect[bodyIdx[i]].y = y;
        rect[bodyIdx[i]].w = x1 - x0;
        rect[bodyIdx[i]].h = rowH;
        y += rowH;
    }
    {
        const float bw = (float)px * 7.5f;
        float       bx = x1;
        const float by = bodyY + bodyH + pad * 0.5f + statusH + pad * 0.4f;
        for (i = footN - 1; i >= 0; i--)
        {
            bx -= bw;
            rect[footIdx[i]].x = bx;
            rect[footIdx[i]].y = by;
            rect[footIdx[i]].w = bw;
            rect[footIdx[i]].h = btnH;
            bx -= (float)px * 0.6f;
        }
    }

    /* ---- pointer ---- */
    {
        float mnx, mny;
        int   hov = -1;
        if (!noPoint && Pc_MouseCursor_ViewportPos(&mnx, &mny))
        {
            const float mx = mnx * s_vpW, my = mny * s_vpH;
            for (i = 0; i < n; i++)
            {
                if (mx >= rect[i].x && mx < rect[i].x + rect[i].w &&
                    my >= rect[i].y && my < rect[i].y + rect[i].h)
                {
                    hov = i;
                    break;
                }
            }
        }
        Pc_CoopMenu_SetHover(hov);
    }

    /* ---- backdrop and panel ---- */
    Nu_FillPx(0.0f, 0.0f, s_vpW, s_vpH, 0.0f, 0.0f, 0.0f, 0.55f);
    Nu_FillPx(panelX, panelY, panelW, panelH, 0.0f, 0.0f, 0.02f, 0.88f);
    Nu_VFade(panelX, panelY, panelW, headerH, 0.05f, 0.08f, 0.30f, 0.55f, 0.0f);
    Nu_ShFrame(panelX, panelY, panelW, panelH, t, 1.0f);

    /* ---- header ---- */
    {
        const float hy = panelY + pad * 0.8f;
        const char* title = Pc_CoopMenu_Title();
        Nu_DrawText(Pc_CoopMenu_IsTopLevel() ? "SILENT HILL  ONLINE" : "MULTIPLAYER", x0, hy, pxSmall,
                    0.55f, 0.60f, 1.00f, 0.95f);
        Nu_DrawText(title, x0, hy + Nu_TextH(pxSmall), pxTitle, 0.92f, 0.91f, 0.88f, 1.0f);
        if (s_bodyAbove || s_bodyBelow)
        {
            char scroll[48];
            const int total = s_bodyAbove + bodyN + s_bodyBelow;
            snprintf(scroll, sizeof(scroll), "%d-%d of %d", s_bodyAbove + 1, s_bodyAbove + bodyN, total);
            Nu_DrawTextRight(scroll, x1, hy + Nu_TextH(pxSmall) + ((float)pxTitle - Nu_TextH(pxSmall)) * 0.5f,
                             pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
        }
        Nu_LinePx(x0, panelY + headerH, x1 - x0, t, NU_SH_BLUE_HI_R, NU_SH_BLUE_HI_G, 1.0f, 0.9f);
        Nu_LinePx(x0, panelY + headerH + 2.0f * t, (x1 - x0) * 0.6f, t, NU_SH_BLUE_LO_R, NU_SH_BLUE_LO_G, 1.0f, 0.9f);
    }

    /* ---- column headers ---- */
    if (view == PC_COOP_VIEW_ROOMS || view == PC_COOP_VIEW_PLAYERS || view == PC_COOP_VIEW_ONLINE)
    {
        const float cy = bodyY + (rowH * 0.9f - Nu_TextH(pxSmall)) * 0.5f;
        const float w  = x1 - x0;
        if (view == PC_COOP_VIEW_ONLINE)
        {
            Nu_DrawText("PLAYER", x0 + px * 0.8f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawText("WHERE", x0 + w * 0.38f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawText("STATUS", x0 + w * 0.62f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawTextRight("PING", x1 - px * 0.8f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
        }
        else if (view == PC_COOP_VIEW_ROOMS)
        {
            Nu_DrawText("GAME", x0 + px * 0.8f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawText("WHERE", x0 + w * 0.44f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawTextRight("PING", x0 + w * 0.84f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawTextRight("PLAYERS", x1 - px * 0.8f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
        }
        else
        {
            Nu_DrawText("PLAYER", x0 + px * 0.8f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
            Nu_DrawTextRight("PING", x1 - px * 0.8f, cy, pxSmall, 0.55f, 0.60f, 1.0f, 0.9f);
        }
        Nu_LinePx(x0, bodyY + rowH * 0.9f - t, w, t, NU_SH_BLUE_LO_R, NU_SH_BLUE_LO_G, 1.0f, 0.8f);
    }

    /* ---- body rows ---- */
    {
        const int roomCount   = (view == PC_COOP_VIEW_ROOMS) ? ShSession_RoomCount() : 0;
        const int memberCount = (view == PC_COOP_VIEW_PLAYERS) ? ShSession_MemberCount() : 0;
        const float textH     = Nu_TextH(px);

        if (view == PC_COOP_VIEW_ROOMS && roomCount == 0)
        {
            Nu_DrawTextCentered("No open rooms yet.  Refresh, or host one yourself.",
                                panelX + panelW * 0.5f, bodyY + bodyH * 0.45f, px,
                                0.55f, 0.56f, 0.62f, 0.9f);
        }
        for (i = 0; i < bodyN; i++)
        {
            const int    k  = bodyIdx[i];
            const NuRect r  = rect[k];
            const int    on = (k == sel) && !editing;
            const float  ty = r.y + (r.h - textH) * 0.5f;
            const float  lt = on ? 1.00f : 0.74f;

            if (on)
            {
                Nu_HFade(r.x, r.y, r.w, r.h, 0.0f, 0.42f, 0.75f, 0.55f, 0.0f);
                Nu_ShFrame(r.x, r.y, r.w, r.h, t, 0.9f);
            }
            else if (view == PC_COOP_VIEW_ROOMS || view == PC_COOP_VIEW_PLAYERS || view == PC_COOP_VIEW_ONLINE)
            {
                if (i & 1) Nu_FillPx(r.x, r.y, r.w, r.h, 0.10f, 0.10f, 0.30f, 0.18f);
            }

            if (view == PC_COOP_VIEW_ROOMS && k < roomCount)
            {
                int  code = 0, players = 0, max = 0, map = -1;
                char host[SHSESSION_NAME_MAX];
                char cell[96];
                host[0] = '\0';
                ShSession_RoomGet(k, &code, &players, &max, &map, host, (int)sizeof(host));
                /* "Name's Game", the room code (or Steam) small beside it. */
                snprintf(cell, sizeof(cell), "%s's Game", host[0] ? host : "Someone");
                {
                    float nw = Nu_DrawTextFit(cell, r.x + px * 0.8f, ty, r.w * 0.36f, px, lt, lt, lt, 1.0f);
                    if (ShSession_RoomLobby(k)) snprintf(cell, sizeof(cell), "Steam");
                    else                        snprintf(cell, sizeof(cell), "#%d", code);
                    Nu_DrawText(cell, r.x + px * 1.3f + nw, ty + (textH - Nu_TextH(pxSmall)) * 0.5f,
                                pxSmall, 0.55f, 0.60f, 1.0f, 0.85f);
                }
                Nu_DrawTextFit(map >= 0 ? Pc_MapAreaName(map) : "In the lobby",
                               r.x + r.w * 0.44f, ty, r.w * 0.27f, px, lt * 0.92f, lt * 0.92f, lt, 1.0f);
                /* The way there and back again: our ping plus the host's. */
                {
                    int hostTag = 0, hostPing = -1, held = 0;
                    ShSession_RoomGetEx(k, &hostTag, &hostPing, &held);
                    if (hostPing >= 0 && ShNet_Status() == SHNET_ST_CONNECTED)
                    {
                        const int ms = hostPing + ShNet_PingMs();
                        snprintf(cell, sizeof(cell), "%d ms", ms);
                        Nu_DrawTextRight(cell, r.x + r.w * 0.84f, ty, px, ms < 120 ? 0.55f : ms < 250 ? 0.95f : 1.0f,
                                         ms < 120 ? 0.85f : ms < 250 ? 0.82f : 0.50f, ms < 120 ? 0.60f : 0.45f, 1.0f);
                    }
                    else
                    {
                        Nu_DrawTextRight("-", r.x + r.w * 0.84f, ty, px, 0.55f, 0.56f, 0.62f, 1.0f);
                    }
                    players += held; /* seats held for invited players are not free */
                }
                snprintf(cell, sizeof(cell), "%d / %d", players, max);
                Nu_DrawTextRight(cell, r.x + r.w - px * 0.8f, ty, px,
                                 players >= max ? 0.75f : 0.62f, players >= max ? 0.45f : 0.72f,
                                 players >= max ? 0.45f : 1.00f, 1.0f);
            }
            else if (view == PC_COOP_VIEW_ONLINE && k < n - 2)
            {
                char               nm[SHNET_NAME_MAX], where[64], status[48], cell[24];
                unsigned int       tag = 0;
                unsigned long long id  = 0;
                int                ping = 0, gray = 0;
                if (Pc_CoopMenu_OnlineEntry(k, nm, (int)sizeof(nm), &tag, &id, where, (int)sizeof(where), status,
                                            (int)sizeof(status), &ping, &gray))
                {
                    /* Someone hosting a game of their own cannot be asked:
                     * the whole row is dimmed. */
                    const float dim = gray ? 0.45f : lt;
                    const float w   = r.w;
                    float       nr, ng, nb, nw;
                    ShSocial_Color(id, &nr, &ng, &nb);
                    nw = Nu_DrawTextFit(nm, r.x + px * 0.8f, ty, w * 0.28f, px, nr * dim, ng * dim, nb * dim, 1.0f);
                    if (tag)
                    {
                        snprintf(cell, sizeof(cell), "#%04u", tag);
                        Nu_DrawText(cell, r.x + px * 0.8f + nw, ty + (textH - Nu_TextH(pxSmall)) * 0.5f, pxSmall,
                                    0.50f * dim / lt, 0.50f * dim / lt, 0.50f * dim / lt, 1.0f);
                    }
                    Nu_DrawTextFit(where, r.x + w * 0.38f, ty, w * 0.23f, px, dim * 0.92f, dim * 0.92f, dim, 1.0f);
                    Nu_DrawTextFit(status, r.x + w * 0.62f, ty, w * 0.25f, px, dim, dim * 0.88f, dim * 0.70f, 1.0f);
                    snprintf(cell, sizeof(cell), "%d ms", ping);
                    Nu_DrawTextRight(cell, r.x + w - px * 0.8f, ty, px, 0.62f * dim, 0.72f * dim, dim, 1.0f);
                }
            }
            else if (view == PC_COOP_VIEW_PLAYERS && k < memberCount)
            {
                const ShSessionMember* m = ShSession_Member(k);
                char                   cell[32];
                if (m)
                {
                    float nr, ng, nb, nw;
                    ShSocial_Color(m->steamId, &nr, &ng, &nb);
                    nw = Nu_DrawText(m->name, r.x + px * 0.8f, ty, px, nr * lt, ng * lt, nb * lt, 1.0f);
                    if (m->tag)
                    {
                        snprintf(cell, sizeof(cell), "#%04u", (unsigned)m->tag);
                        nw += Nu_DrawText(cell, r.x + px * 0.8f + nw, ty + (textH - Nu_TextH(pxSmall)) * 0.5f,
                                          pxSmall, 0.50f, 0.50f, 0.50f, 1.0f);
                    }
                    if (m->steamId == ShSession_HostId())
                    {
                        Nu_DrawText("HOST", r.x + px * 1.4f + nw, ty + (textH - Nu_TextH(pxSmall)) * 0.5f,
                                    pxSmall, 0.55f, 0.60f, 1.0f, 0.95f);
                    }
                    if (m->pingMs >= 0) snprintf(cell, sizeof(cell), "%d ms", m->pingMs);
                    else                snprintf(cell, sizeof(cell), "-");
                    Nu_DrawTextRight(cell, r.x + r.w - px * 0.8f, ty, px, 0.62f, 0.72f, 1.0f, 1.0f);
                }
            }
            else
            {
                char label[96], value[96];
                if (Nu_SplitRow(rowText[k], label, (int)sizeof(label), value, (int)sizeof(value)))
                {
                    Nu_DrawText(label, r.x + px * 0.8f, ty, px, lt, lt, lt, 1.0f);
                    Nu_DrawTextRight(value, r.x + r.w - px * 0.8f, ty, px,
                                     on ? 1.0f : 0.62f, on ? 1.0f : 0.72f, 1.0f, 1.0f);
                }
                else
                {
                    const char* hint = (view == PC_COOP_VIEW_MENU) ? Nu_RowHint(label) : NULL;
                    Nu_DrawText(label, r.x + px * 0.8f, ty, px, lt, lt, lt, 1.0f);
                    if (hint)
                    {
                        Nu_DrawTextRight(hint, r.x + r.w - px * 0.8f, ty + (textH - Nu_TextH(pxSmall)) * 0.5f,
                                         pxSmall, on ? 0.70f : 0.45f, on ? 0.76f : 0.48f, on ? 1.0f : 0.62f, 1.0f);
                    }
                }
            }
        }
    }

    /* ---- status / text entry ---- */
    if (statusH > 0.0f)
    {
        const float sy = bodyY + bodyH + pad * 0.5f;
        Nu_LinePx(x0, sy - pad * 0.25f, x1 - x0, t, NU_SH_BLUE_LO_R, NU_SH_BLUE_LO_G, 1.0f, 0.6f);
        if (editing)
        {
            /* The model's line is "Label:  typed_   [keys]": label above the
             * field, the typed text inside it, the keys on the hint bar. */
            char        label[96], value[96];
            const float fh = rowH;
            const float fy = sy + Nu_TextH(pxSmall) + pad * 0.1f;
            char*       keys;
            Nu_SplitRow(status, label, (int)sizeof(label), value, (int)sizeof(value));
            keys = strstr(value, "   [");
            if (keys) *keys = '\0';
            Nu_DrawText(label, x0, sy, pxSmall, 0.55f, 0.60f, 1.0f, 0.95f);
            Nu_FillPx(x0, fy, x1 - x0, fh, 0.0f, 0.0f, 0.0f, 0.75f);
            Nu_ShFrame(x0, fy, x1 - x0, fh, t, 1.0f);
            Nu_DrawTextFit(value, x0 + px * 0.8f, fy + (fh - Nu_TextH(px)) * 0.5f, x1 - x0 - px * 1.6f, px,
                           1.0f, 1.0f, 1.0f, 1.0f);
        }
        else
        {
            Nu_DrawTextFit(status, x0, sy + pad * 0.2f, x1 - x0, pxSmall, 0.78f, 0.76f, 0.70f, 0.95f);
        }
    }

    /* ---- buttons ---- */
    for (i = 0; i < footN; i++)
    {
        const int    k  = footIdx[i];
        const NuRect r  = rect[k];
        const int    on = (k == sel) && !editing;
        Nu_FillPx(r.x, r.y, r.w, r.h, 0.0f, 0.0f, 0.05f, 0.85f);
        if (on) Nu_VFade(r.x, r.y, r.w, r.h, 0.0f, 0.42f, 0.75f, 0.10f, 0.55f);
        Nu_ShFrame(r.x, r.y, r.w, r.h, t, on ? 1.0f : 0.55f);
        Nu_DrawTextCentered(rowText[k], r.x + r.w * 0.5f, r.y + (r.h - Nu_TextH(px)) * 0.5f, px,
                            on ? 1.0f : 0.74f, on ? 1.0f : 0.74f, on ? 1.0f : 0.78f, 1.0f);
    }

    /* ---- key hints ---- */
    {
        const char* hint = editing ? "Type    [Enter]  Confirm    [Esc]  Cancel"
                         : Pc_CoopMenu_IsTopLevel() ? "[Up/Down]  Select    [Enter] or Click  Choose    [Esc]  Close"
                                                    : "[Up/Down]  Select    [Enter] or Click  Choose    [Esc]  Back";
        Nu_DrawText(hint, x0, panelY + panelH - hintH + pad * 0.15f, pxSmall, 0.45f, 0.47f, 0.60f, 0.95f);
    }

    Nu_DrawCursor();
}

/* ------------------------------------------------------------------ */
/* A game mode's results screen (the randomizer's finale)              */
/* ------------------------------------------------------------------ */

static float Nu_Frac(float v) { return v - floorf(v); }

/* A number counting up to its value over 0.8 s from `start`, in a few steps
 * (every distinct string is a texture in the atlas). */
static int Nu_CountUp(int value, float t, float start)
{
    float u = (t - start) / 0.8f;
    int   step;
    if (u >= 1.0f) return value;
    if (u <= 0.0f) return 0;
    step = (int)(u * 8.0f);
    return (int)((float)value * (float)step / 8.0f);
}

static void Nu_DrawFinale(int px)
{
    static int  s_ticked;
    const float t   = (float)ShNetRando_FinaleAge() / 1000.0f;
    const float W   = s_vpW, H = s_vpH;
    const float cx  = W * 0.5f;
    const int   n   = ShNetRando_FinalCount();
    const int   big = (int)((float)px * 2.2f);
    const int   mid = (int)((float)px * 1.25f);
    float       veil, y, rowH;
    int         i, shown = 0;
    char        line[96];

    /* The world whites out, then settles under a dark veil. */
    if (t < 1.2f)
    {
        Nu_FillPx(0, 0, W, H, 1.0f, 1.0f, 1.0f, t / 1.2f * 0.9f);
        s_ticked = 0;
        return;
    }
    veil = (t < 2.2f) ? (t - 1.2f) : 1.0f;
    Nu_FillPx(0, 0, W, H, 1.0f, 1.0f, 1.0f, (1.0f - veil) * 0.9f);
    Nu_FillPx(0, 0, W, H, 0.02f, 0.02f, 0.03f, veil * 0.84f);

    /* Embers rising for as long as the screen is up. */
    for (i = 0; i < 70; i++)
    {
        const float fi    = (float)i;
        const float speed = 0.05f + 0.09f * Nu_Frac(fi * 0.137f);
        const float yy    = H - Nu_Frac(Nu_Frac(fi * 0.917f) + t * speed) * H * 1.08f;
        const float xx    = Nu_Frac(fi * 0.61803f) * W + sinf(t * 0.8f + fi) * H * 0.012f;
        const float sz    = H * 0.0035f * (1.0f + Nu_Frac(fi * 0.33f) * 1.6f);
        const float a     = veil * (0.20f + 0.55f * fabsf(sinf(t * 1.7f + fi * 2.1f)));
        Nu_FillPx(xx, yy, sz, sz, 1.0f, 0.78f + 0.2f * Nu_Frac(fi * 0.21f), 0.35f, a);
    }
    /* A burst behind the title as it lands. */
    if (t > 2.0f && t < 4.6f)
    {
        const float u = t - 2.0f;
        for (i = 0; i < 48; i++)
        {
            const float fi  = (float)i;
            const float ang = fi * (6.2831853f / 48.0f) + Nu_Frac(fi * 0.37f) * 0.4f;
            const float v   = H * (0.22f + 0.38f * Nu_Frac(fi * 0.71f));
            const float xx  = cx + cosf(ang) * v * u;
            const float yy  = H * 0.17f + sinf(ang) * v * u * 0.6f + H * 0.16f * u * u;
            const float sz  = H * 0.006f;
            const float a   = 1.0f - u / 2.6f;
            if ((i % 3) == 0)      Nu_FillPx(xx, yy, sz, sz, 1.0f, 0.95f, 0.85f, a);
            else if ((i % 3) == 1) Nu_FillPx(xx, yy, sz, sz, 1.0f, 0.78f, 0.30f, a);
            else                   Nu_FillPx(xx, yy, sz, sz, 0.85f, 0.25f, 0.20f, a);
        }
    }

    if (t < 2.0f) return;
    Nu_DrawTextCentered("RUN COMPLETE", cx, H * 0.10f, big, 1.0f, 0.84f, 0.42f, (t - 2.0f < 0.6f) ? (t - 2.0f) / 0.6f : 1.0f);
    {
        const int secs = ShNetRando_FinalSeconds();
        snprintf(line, sizeof(line), "Randomizer   Seed %u   Time %d:%02d", ShNetRando_FinalSeed(), secs / 60, secs % 60);
        if (t > 2.6f) Nu_DrawTextCentered(line, cx, H * 0.10f + (float)big * 1.25f, px, 0.78f, 0.76f, 0.70f, 1.0f);
    }

    /* The table: one player a beat. */
    rowH = (float)px * 1.55f;
    y    = H * 0.30f;
    if (t > 3.0f)
    {
        const float x0 = W * 0.16f;
        Nu_DrawText("Player", x0, y, px, 0.60f, 0.58f, 0.52f, 1.0f);
        Nu_DrawTextRight("Kills", W * 0.50f, y, px, 0.60f, 0.58f, 0.52f, 1.0f);
        Nu_DrawTextRight("Items", W * 0.60f, y, px, 0.60f, 0.58f, 0.52f, 1.0f);
        Nu_DrawTextRight("Damage", W * 0.72f, y, px, 0.60f, 0.58f, 0.52f, 1.0f);
        Nu_DrawTextRight("Score", W * 0.84f, y, px, 0.60f, 0.58f, 0.52f, 1.0f);
        Nu_FillPx(x0, y + rowH * 0.85f, W * 0.68f, 1.0f, 0.45f, 0.44f, 0.40f, 0.6f);
        for (i = 0; i < n; i++)
        {
            const ShNetRandoScore* r  = ShNetRando_Final(i);
            const float            st = 3.4f + 0.7f * (float)i;
            float                  c  = r->self ? 1.0f : 0.86f;
            if (r == NULL || t < st) continue;
            shown++;
            y += rowH;
            Nu_DrawText(r->name, x0, y, px, c, c, c * 0.92f, 1.0f);
            snprintf(line, sizeof(line), "%d", Nu_CountUp(r->kills, t, st));
            Nu_DrawTextRight(line, W * 0.50f, y, px, c, c, c, 1.0f);
            snprintf(line, sizeof(line), "%d", Nu_CountUp(r->items, t, st));
            Nu_DrawTextRight(line, W * 0.60f, y, px, c, c, c, 1.0f);
            snprintf(line, sizeof(line), "%d", Nu_CountUp(r->damage, t, st));
            Nu_DrawTextRight(line, W * 0.72f, y, px, c, c, c, 1.0f);
            snprintf(line, sizeof(line), "%d", Nu_CountUp(r->score, t, st));
            Nu_DrawTextRight(line, W * 0.84f, y, px, 1.0f, 0.84f, 0.42f, 1.0f);
        }
    }
    /* A tick as each row lands, and one for the total. */
    {
        const float totalAt = 3.4f + 0.7f * (float)n + 0.4f;
        int         beats   = shown + (t >= totalAt ? 1 : 0);
        if (beats > s_ticked)
        {
            extern unsigned char Sd_PlaySfx(unsigned short sfxId, signed char balance, unsigned char vol);
            Sd_PlaySfx(t >= totalAt ? 1307 /* Sfx_MenuConfirm */ : 1305 /* Sfx_MenuMove */, 0, 64);
            s_ticked = beats;
        }
        if (t >= totalAt)
        {
            const int   team  = ShNetRando_FinalTeam();
            const int   avg   = n > 0 ? team / n : 0;
            const char* grade = avg >= 4000 ? "S" : avg >= 3000 ? "A" : avg >= 2000 ? "B" : avg >= 1000 ? "C" : "D";
            y = H * 0.30f + rowH * (float)(n + 2);
            snprintf(line, sizeof(line), "Team Score   %d", Nu_CountUp(team, t, totalAt));
            Nu_DrawTextCentered(line, cx, y, mid, 1.0f, 0.84f, 0.42f, 1.0f);
            if (t >= totalAt + 1.0f)
            {
                snprintf(line, sizeof(line), "Rank  %s", grade);
                Nu_DrawTextCentered(line, cx, y + (float)mid * 1.5f, big, 1.0f, 0.95f, 0.80f, 1.0f);
            }
        }
    }
    if (t > 8.0f)
    {
        unsigned int rank = 0, total = 0;
        const int    st   = ShNetRando_FinalRank(&rank, &total);
        if (st == 2)      snprintf(line, sizeof(line), "Leaderboard: place %u of %u", rank, total);
        else if (st == 1) snprintf(line, sizeof(line), "Leaderboard: sending...");
        else if (st == 3) snprintf(line, sizeof(line), "Leaderboard: this score was not taken");
        else              snprintf(line, sizeof(line), "Leaderboard: your score posts when you are back on the server");
        Nu_DrawTextCentered(line, cx, H * 0.82f, px, 0.70f, 0.72f, 0.78f, 1.0f);
    }
    if (ShNetRando_FinaleReady() && ((int)(t * 1.6f) & 1))
    {
        Nu_DrawTextCentered("Press Confirm to return to the title", cx, H * 0.90f, px, 0.80f, 0.78f, 0.70f, 1.0f);
    }
}

void ShNetUi_Draw(void)
{
    GLint     vp[4];
    GLint     prevProg, prevTex, prevVao, prevBuf, prevActive;
    GLint     prevSrcRgb, prevDstRgb, prevSrcA, prevDstA, prevEqRgb, prevEqA;
    GLboolean prevDepth, prevBlend, prevCull, prevScissor;
    int       px;
    int       drawList, drawComposer, drawStatus;

    if (!ShNet_Enabled() && !Pc_CoopMenu_IsOpen() && !ShNetVoice_MenuOpen())
    {
        return;
    }
    if (s_glReady == 0)
    {
        ShNetUi_PreloadGL();
    }
    if (s_glReady != 1)
    {
        return;
    }

    /* Atlas ran dry last frame: reset it and drop every cached handle so this
     * frame rebuilds from an empty atlas. Costs one frame, always recovers --
     * the alternative was text silently vanishing for the rest of the session. */
    if (s_atlasExhausted)
    {
        Nu_AtlasReset();
        memset(s_cache, 0, sizeof(s_cache));
        s_atlasExhausted = 0;
    }

    Nu_PumpEvents();

    drawList     = g_ShNetPlayerListOpen;
    drawComposer = ShNetMemo_ComposerActive();
    /* SEAMLESS BY DESIGN. The living world is not something you connect to,
     * it is something you are in, so the normal path -- resolving, connecting,
     * reconnecting after a blip -- says NOTHING. Two exceptions, both cases
     * where the player has to actually do something:
     *
     *   REJECTED  the server refused us (wrong password, wrong version, full).
     *             It will never resolve itself.
     *   LOST      but only once it has stayed lost. A dropped packet or a map
     *             load should not put a banner on screen; a server that has
     *             genuinely gone away for a quarter of a minute should.
     *
     * F11 always tells the truth for anyone who wants to look. */
    {
        const int st = ShNet_Status();
        if (st == SHNET_ST_LOST)
        {
            if (s_lostSinceMs == 0)
            {
                s_lostSinceMs = SDL_GetTicks();
            }
        }
        else
        {
            s_lostSinceMs = 0;
        }
        drawStatus = (st == SHNET_ST_REJECTED) ||
                     (st == SHNET_ST_LOST && s_lostSinceMs != 0 &&
                      SDL_GetTicks() - s_lostSinceMs > NU_LOST_QUIET_MS);
    }

    /* A co-op game always draws: the door and scene waits, the respawn text,
     * the voice wheel and the health bar below have no flag up here, and a
     * host who saw none of them at a story door looked frozen. The wheel also
     * opens outside co-op, where it showed only when something else on this
     * list happened to be up (picks still worked, unseen). */
    if (!drawList && !drawComposer && !drawStatus && s_eventCount == 0 &&
        ShNetMemo_NearestReadable() < 0 && !ShNetMemo_JustPlaced() &&
        !ShNetChat_DisplayActive() && !Pc_CoopMenu_IsOpen() && !g_PcCoopGame &&
        !ShNetVoice_MenuOpen())
    {
        return;
    }
    /* A Steam-session-only build has no master-server status line to show, so
     * the connection banner must not claim one. */
    if (!g_PcConfig.onlineEnabled)
    {
        drawStatus = 0;
    }

    glGetIntegerv(GL_VIEWPORT, vp);
    if (vp[2] > 0 && vp[3] > 0)
    {
        s_vpW = (float)vp[2];
        s_vpH = (float)vp[3];
    }
    /* Bigger by default than the original 0.022, and scaled by online_ui_scale
     * (default 1.0) so a player can size the co-op/world overlay text to taste. */
    {
        float sc = (g_PcConfig.onlineUiScale > 0.25f) ? g_PcConfig.onlineUiScale : 1.0f;
        px = (int)(s_vpH * 0.032f * sc);
        if (px < 13) px = 13;
        if (px > 72) px = 72;
    }

    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevBuf);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevSrcRgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevDstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevDstA);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &prevEqRgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &prevEqA);
    prevDepth   = glIsEnabled(GL_DEPTH_TEST);
    prevBlend   = glIsEnabled(GL_BLEND);
    prevCull    = glIsEnabled(GL_CULL_FACE);
    prevScissor = glIsEnabled(GL_SCISSOR_TEST);

    glUseProgram(s_prog);
    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    /* Re-asserted every draw, not just at init: a stale a_uv is the overlay
     * blotch class, and it is invisible in testing because a 1x1 background
     * texture makes every uv sample the same texel. */
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void*)(2 * sizeof(float)));

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    /* Explicit equation as well as function: PsyCross leaves the blend
     * EQUATION set to whatever the last world split wanted, and a subtract
     * left behind there is what turns an overlay into a black rectangle. */
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    if (drawStatus && !drawList)
    {
        char line[160];
        snprintf(line, sizeof(line), "Online: %s", ShNet_StatusText());
        /* Only ever a real problem by the time we get here, so it is allowed
         * to sit in the corner until it is fixed. */
        Nu_DrawText(line, s_vpH * 0.03f, s_vpH * 0.03f, (int)((float)px * 0.9f),
                    0.62f, 0.55f, 0.45f, 0.9f);
    }

    Nu_DrawEvents((int)((float)px * 0.9f));

    if (ShNetMemo_JustPlaced())
    {
        Nu_DrawTextCentered("Message left.", s_vpW * 0.5f, s_vpH * 0.74f, px,
                            0.80f, 0.78f, 0.60f, 1.0f);
    }

    if (ShNetRando_FinaleActive())
    {
        Nu_DrawFinale(px);
    }
    else
    /* Co-op death: no game over, a countdown instead. */
    if (ShNetRespawn_Active())
    {
        const float rem  = ShNetRespawn_Remaining();
        const int   big  = (int)((float)px * 1.6f);
        const char* wait = ShNetRespawn_Waiting();
        char        line[64];
        Nu_DrawTextCentered("YOU DIED", s_vpW * 0.5f, s_vpH * 0.38f, big,
                            0.80f, 0.42f, 0.40f, 1.0f);
        if (wait != NULL)
        {
            snprintf(line, sizeof(line), "%s", wait);
        }
        else if (rem > 0.05f)
        {
            snprintf(line, sizeof(line), "Respawning in %d", (int)ceilf(rem));
        }
        else
        {
            snprintf(line, sizeof(line), "Respawning...");
        }
        Nu_DrawTextCentered(line, s_vpW * 0.5f, s_vpH * 0.38f + (float)big * 1.3f, px,
                            0.88f, 0.84f, 0.62f, 1.0f);
    }

    /* Co-op: the vocalize wheel while its key is held. */
    if (ShNetVoice_MenuOpen())
    {
        const float cx = s_vpW * 0.5f, cy = s_vpH * 0.5f;
        const float rad = s_vpH * 0.22f;
        const int   sel = ShNetVoice_MenuSelected();
        int         k;
        Nu_FillPx(cx - 4.0f, cy - 4.0f, 8.0f, 8.0f, 0.9f, 0.9f, 1.0f, 0.9f);
        for (k = 0; k < 8; k++)
        {
            const float a  = (float)k * 6.2831853f / 8.0f;
            const float lx = cx + (float)sin((double)a) * rad;
            const float ly = cy - (float)cos((double)a) * rad;
            const char* t  = ShNetVoice_MenuLabel(k);
            const float tw = Nu_TextWidth(t, px) + (float)px * 1.2f;
            const float th = Nu_TextH(px) + (float)px * 0.5f;
            const int   on = (k == sel);
            Nu_Panel(lx - tw * 0.5f, ly - th * 0.5f, tw, th, on ? 0.95f : 0.75f);
            if (on) Nu_ShFrame(lx - tw * 0.5f, ly - th * 0.5f, tw, th, 1.0f, 0.95f);
            Nu_DrawTextCentered(t, lx, ly - Nu_TextH(px) * 0.5f, px,
                                on ? 1.0f : 0.80f, on ? 0.96f : 0.80f, on ? 0.70f : 0.86f, 1.0f);
        }
        Nu_DrawTextCentered(ShNetVoice_MenuTapMode() ? "tap a line, or the centre to cancel"
                                                     : "point and release, or press 1-8",
                            cx, cy + rad + (float)px * 1.6f,
                            (int)((float)px * 0.8f), 0.62f, 0.72f, 1.0f, 0.9f);
    }

    /* Co-op: the end of a scene, waiting for the others: a black screen with
     * the scene's players, grey until they are out of it. */
    if (ShNetCut_WaitActive())
    {
        char  line[96];
        int   i, ready = 0;
        float y = s_vpH * 0.40f;
        Nu_FillPx(0.0f, 0.0f, s_vpW, s_vpH, 0.0f, 0.0f, 0.0f, 1.0f);
        Nu_DrawTextCentered("Waiting for cutscene...", s_vpW * 0.5f, y, px, 0.92f, 0.90f, 0.80f, 1.0f);
        y += (float)px * 2.0f;
        for (i = 0; i < 8 && ShNetCut_WaitEntry(i, line, (int)sizeof(line), &ready); i++)
        {
            const float c = ready ? 0.95f : 0.42f;
            Nu_DrawTextCentered(line, s_vpW * 0.5f, y, (int)((float)px * 0.9f), c, c, c, 1.0f);
            y += (float)px * 1.3f;
        }
    }
    else
    {
        /* A scene waiting for a partner, a door waiting for the others, a join. */
        char line[128], hint[128];
        if (ShNetCut_StatusText(line, (int)sizeof(line), hint, (int)sizeof(hint)))
        {
            const float w = s_vpW * 0.44f, h = (float)px * (hint[0] ? 3.6f : 2.4f);
            const float x = (s_vpW - w) * 0.5f, y = s_vpH * 0.30f;
            Nu_Panel(x, y, w, h, 0.88f);
            Nu_ShFrame(x, y, w, h, 1.0f, 0.9f);
            Nu_DrawTextCentered(line, s_vpW * 0.5f, y + (float)px * 0.7f, px, 0.92f, 0.90f, 0.80f, 1.0f);
            if (hint[0])
            {
                Nu_DrawTextCentered(hint, s_vpW * 0.5f, y + (float)px * 2.2f, (int)((float)px * 0.8f), 0.62f, 0.72f, 1.0f, 0.95f);
            }
        }
    }

    if (ShNetChat_DisplayActive())
    {
        Nu_DrawChat((int)((float)px * 0.82f * (float)(g_PcConfig.onlineChatScale > 0 ? g_PcConfig.onlineChatScale : 100) / 100.0f));
    }

    if (!drawComposer && ShNet_CoopLivingWorld())
    {
        Nu_DrawNearbyMemo(px);
    }
    /* Co-op: my own health, bottom left, when asked for. */
    {
        extern int g_PcCoopGame;
        int hp = ShNet_CoopSelfHealthPct();
        if (g_PcCoopGame && (g_PcConfig.onlineHealthBars & 1) && hp >= 0 && !Pc_CoopMenu_IsOpen())
        {
            const float w  = s_vpW * 0.16f, h = (float)px * 0.55f;
            const float x  = s_vpH * 0.04f, y = s_vpH * 0.93f;
            float       f;
            f = (float)hp / 100.0f;
            Nu_FillPx(x - 2.0f, y - 2.0f, w + 4.0f, h + 4.0f, 0.03f, 0.03f, 0.08f, 0.75f);
            Nu_FillPx(x, y, w * f, h,
                      hp > 50 ? 0.30f + (100 - hp) * 0.012f : 0.86f,
                      hp > 50 ? 0.78f : 0.24f + hp * 0.011f, 0.20f, 0.95f);
            Nu_ShFrame(x - 2.0f, y - 2.0f, w + 4.0f, h + 4.0f, 1.0f, 0.85f);
        }
    }
    if (drawList)
    {
        Nu_DrawPlayerList(px);
    }
    if (drawComposer)
    {
        Nu_DrawComposer(px);
    }
    else
    {
        s_cmp.valid = 0;
    }
    /* The co-op menu is drawn by pc_coop_screen.c with the game's own
     * primitives now; the GL drawer below is kept for reference. */
    (void)Nu_DrawCoopMenu;

    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prevBuf);
    glBindVertexArray((GLuint)prevVao);
    glUseProgram((GLuint)prevProg);
    glActiveTexture((GLenum)prevActive);
    glBlendEquationSeparate((GLenum)prevEqRgb, (GLenum)prevEqA);
    glBlendFuncSeparate((GLenum)prevSrcRgb, (GLenum)prevDstRgb,
                        (GLenum)prevSrcA, (GLenum)prevDstA);
    if (!prevBlend)   glDisable(GL_BLEND);
    if (prevDepth)    glEnable(GL_DEPTH_TEST);
    if (prevCull)     glEnable(GL_CULL_FACE);
    if (prevScissor)  glEnable(GL_SCISSOR_TEST);
}
