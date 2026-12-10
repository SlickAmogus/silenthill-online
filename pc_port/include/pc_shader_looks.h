#ifndef PC_SHADER_LOOKS_H
#define PC_SHADER_LOOKS_H

/* The post-process looks: RetroArch shader presets run through librashader
 * where it is available (desktop OpenGL), else the built-in filters.
 *
 * post_process keeps its numbers across both: 1-8 are the same looks either
 * way, so a player's saved choice moves to the new version of its look on its
 * own. post_process_legacy = 1 keeps the built-in filters. */

/* Number of looks the Post Process row cycles through right now. */
int         PcShaderLooks_Count(void);
/* Options-screen label (underscores for spaces) of look `idx`. */
const char* PcShaderLooks_Label(int idx);
/* Step g_PcConfig.postProcess by `dir`, save it and apply it. */
void        PcShaderLooks_Step(int dir);
/* Push the current look to the renderer. */
void        PcShaderLooks_Apply(void);
/* Once a frame: re-applies when the renderer's state changed under it. */
void        PcShaderLooks_Tick(void);
/* Config: a "shader.<look>.<param>" key, with the "shader." already cut. */
void        PcShaderLooks_ConfigKey(const char* key, const char* value);

/* Quick menu rows: 0 = the look (CRT, VHS and Sharpen as one entry each),
 * 1 = which of them, 2 = its scanline resolution, 3.. its preset's own
 * settings. Name NULL = no such row for this look. */
#define PC_SHADER_OPTS 5
#define PC_SHADER_ROWS (3 + PC_SHADER_OPTS)
const char* PcShaderLooks_RowName(int row);
const char* PcShaderLooks_RowValue(int row, char* buf, int bufsz);
void        PcShaderLooks_RowAdjust(int row, int dir);
void        PcShaderLooks_ResetSettings(void);

#endif
