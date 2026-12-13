/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PC_LIGHTS_H
#define PC_LIGHTS_H

/* A map's own lights, beyond the one the game has (the flashlight).
 * Positions are world metres in the game's axes (y is down). */
void Pc_Lights_Clear(void);
void Pc_Lights_Add(float x, float y, float z, float reachMetres, float r, float g, float b);
/* yaw and pitch in degrees: where the sun stands, pitch 90 straight overhead. */
void Pc_Lights_SetSun(float yawDeg, float pitchDeg, float strength, float r, float g, float b);
/* Reads gamedata/lights/<map>.txt for the map now loaded, if there is one. */
void Pc_Lights_OnMapLoad(const char* mapName);
/* Once a frame, with the frame's view matrix set: hands the renderer the
 * lights nearest the camera. */
void Pc_Lights_Frame(void);

#endif
