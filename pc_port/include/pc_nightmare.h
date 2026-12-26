#ifndef PC_NIGHTMARE_H
#define PC_NIGHTMARE_H

#include "common.h"

extern int g_PcNightmareAtmos;

int  PcNightmare_ShouldRain(s32 mapIdx);
void PcNightmare_OnUpdate(void);
void PcNightmare_OnRender(void);
void PcNightmare_ApplyAtmosphere(void);
void PcNightmare_UpdateParticles(s32 arg0, s32 mapIdx, s32 arg2);

#endif
