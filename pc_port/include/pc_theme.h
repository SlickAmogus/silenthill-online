/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PC_THEME_H
#define PC_THEME_H

/* Seasonal themes of the online build: props placed around the maps, a hat on
 * the human-shaped characters. Drawn only; nothing here has collision or
 * touches a hitbox. On while online_themes is set and the season is in. */

struct GsOT;
struct _GsCOORDINATE2;

int  Pc_Theme_Active(void);
void Pc_Theme_OnMapLoad(const char* mapName);
void Pc_Theme_Draw(void* ot);
void Pc_Theme_CharaDraw(int charaId, struct _GsCOORDINATE2* boneCoords);
/* The setting changed: lights and placements follow at once. */
void Pc_Theme_Refresh(void);

/* Placement tool (Debug page): props go to gamedata/theme/<theme>/<map>.user.txt. */
void Pc_Theme_ToolNextProp(int dir);
void Pc_Theme_ToolPlace(void);
void Pc_Theme_ToolRemoveNearest(void);
void Pc_Theme_ToolTurn(void);
void Pc_Theme_ToolScale(void);
void Pc_Theme_ToolLift(int dirCm);

#endif
