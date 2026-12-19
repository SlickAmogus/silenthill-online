#ifndef PC_NIGHTMARE_H
#define PC_NIGHTMARE_H

#include "common.h"

void PcNightmare_Init(void);
void PcNightmare_OnMapLoad(s32 mapIdx);
void PcNightmare_OnUpdate(void);
void PcNightmare_OnRender(void);
void PcNightmare_OnPlayerDamage(s32* damage);
void PcNightmare_ModifyRadioAttributes(s32* volume, s32* pitch);
int  PcNightmare_IsCustomDifficulty(void);

#endif
