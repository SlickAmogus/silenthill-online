#ifndef PC_RT_H
#define PC_RT_H

/* Game side of the ray tracer (PsyCross PsyX_rt): which world textures
 * reflect, the static world a mirror ray can reach beyond the screen, and the
 * location marker used to find out what a surface is made of. */

/* The tracer exists only in the Windows desktop program (PsyCross PsyX_rt.cpp
 * needs Vulkan ray queries beside a desktop OpenGL context). Elsewhere the
 * settings are held off and the per-frame world walk never starts. */
#if defined(_WIN32) && !defined(SH_UWP)
#define PC_RT_BUILT 1
#else
#define PC_RT_BUILT 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Reads gamedata/rt_materials.txt (texture name + strength per line). */
void Pc_Rt_MaterialsLoad(void);
int  Pc_Rt_MaterialCount(void);
/* Logs the map textures in memory, by name, marking the reflective ones. */
void Pc_Rt_LogTextures(void);

/* Once per frame, after the game update. */
void Pc_Rt_FrameUpdate(void);

/* The ray tracing settings, as the menus change them. ray_tracing is the
 * switch over the effects: off keeps their own settings for the next time. */
void Pc_Rt_ApplyConfig(void);
int  Pc_Rt_AnyOn(void);
int  Pc_Rt_Available(void);
void Pc_Rt_SetMaster(int on);
void Pc_Rt_ConsoleEffectSet(int on);
/* Ray counts and size as one step: Low, Normal, High, Ultra; -1 = Custom. */
#define PC_RT_QUALITY_COUNT 4
int         Pc_Rt_Quality(void);
void        Pc_Rt_QualityStep(int dir);
const char* Pc_Rt_QualityName(int q);

/* The name a world prim's texture goes by in rt_materials.txt, from its page
 * and clut words (as GrVertex carries them) and one of its texels. Returns 0
 * when it is not one of the map's textures (a character, an item, a world
 * object with its own texture). */
/* outRow: the palette row of the texture file the prim draws with. */
int  Pc_Rt_TextureName(int pageWord, int clutWord, int u, int v, char out[9], int* outRow);

/* Texture tool: free camera with a mouse pointer; a left click selects what is
 * under it. Hold the right mouse button to look around. */
extern int g_PcLocationMarker;
void Pc_LocMarker_Set(int on);
void Pc_LocMarker_Frame(void);
/* 1 while the marker wants the pointer free (it is on and the right button is up). */
int  Pc_LocMarker_WantsCursor(void);
/* Which palette row draws each texel of a pool texture, from the loaded world. */
int  Pc_Rt_TextureRowMap(int slot, unsigned char* map, int w, int h);
int  Pc_Rt_VramRowMap(int px, int py, int cx, int cy, int cw, int ch, int bpp, unsigned char* map, int w, int h);
void Pc_Rt_TexturePieceRect(int slot, int rect[4]);

#ifdef __cplusplus
}
#endif

#endif
