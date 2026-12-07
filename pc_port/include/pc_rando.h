/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PC_RANDO_H
#define PC_RANDO_H

/* Randomizer gamemode (config key `randomizer`, default 0).
 *
 * Every entry point below is a no-op unless the mode is on, so the vanilla game
 * is byte-identical with `randomizer = 0`. Nothing here mutates map-DLL data:
 * the mode installs its own copy of the active s_MapOverlayHdr (the same trick
 * pc_port/src/lang_text.c already uses for translated messages) and rewrites the
 * event / event-func / message / spawn tables inside that copy. The DLL's tables
 * stay pristine, so re-entering an area always re-randomizes from the original.
 *
 * See pc_port/docs/Randomizer_Mode.md.
 */

#include "bodyprog/map/map.h"

/* True when the mode is enabled AND a run is live. */
int  Pc_Rando_Active(void);

/* Boot, before MapRegistry_Init: forces the start map to map2_s04. */
void Pc_Rando_Init(void);

/* New Game: resets score, area count and the run RNG. */
void Pc_Rando_OnNewGame(void);

/* End of GameBoot_MapLoad, after the language patch has installed its own header
 * copy (we must copy from whatever is live, and we must be the last writer). */
void Pc_Rando_OnMapLoad(s32 mapIdx);

/* Once per frame from the main loop. */
void Pc_Rando_Update(void);

/* SysState_LoadArea_Update: a rewritten door's destination has no arrival record
 * in the source map's mapPoints, so supply the harvested one for the target. */
void Pc_Rando_ArrivalOverride(s_MapPoint2d* arrival, const s_EventData* evt);

/* Event_ItemTake: remap a world pickup to a healing item, a weapon the player
 * lacks, or ammo for a gun they carry. Stable for the life of one pickup. */
void Pc_Rando_RemapItemTake(s32* itemId, s32* itemCount, s32 eventFlagIdx, s32* mapMsgIdx);

/* Extra handgun rounds on top of the custom-map starting loadout. 0 when off. */
int  Pc_Rando_ExtraHandgunAmmo(void);

/* Score inputs. */
void Pc_Rando_OnEnemyKilled(void);
void Pc_Rando_OnDamageTaken(s32 amount); /* q19_12 HP actually deducted */

/* Difficulty scaling, both no-ops unless a run is live (byte-identical vanilla
 * when off). WeaponDamage scales player->enemy damage only (targetIsPlayer
 * guards enemy->player); ScaleEnemyHealth latches per NPC slot and multiplies an
 * enemy's HP once, the first frame its AI-init sets it positive. */
s32  Pc_Rando_ScaleWeaponDamage(s32 damageAmount, int targetIsPlayer);
void Pc_Rando_ScaleEnemyHealth(void* npc, int slot);

/* Overlay: fills "Score: N". Returns 0 when the panel should not be drawn. */
int  Pc_Rando_ScoreLine(char* buf, int cap);

/* Script layer (Lua) surface. */
int  Pc_Rando_AreaNumber(void);      /* areas entered so far (0 when off) */
int  Pc_Rando_CurrentMapIdx(void);   /* current MapIdx_* (-1 when off) */
int  Pc_Rando_PlayerHasItem(int itemId);
/* Live-spawn a pooled monster at world (x,z); stateStep < 0 = auto. Slot or -1. */
int  Pc_Rando_ScriptSpawnMonster(int charaId, int x, int z, int stateStep);
/* Re-apply spawn settings to the current area in place ("Reload area"). */
void Pc_Rando_RespawnArea(void);
/* Add an item straight to the inventory. */
void Pc_Rando_GiveItem(int itemId, int count);

/* The start loadout's gun, from the settings (game_boot.c, items[3]/[4]). */
void Pc_Rando_StartLoadout(void* items);

/* ---- The randomizer as a multiplayer game mode (sh_net_rando.c drives these).
 * A room's run is rolled from the room's seed and each map alone, so partners
 * in one map have the same doors and the same spawn table. */
unsigned int Pc_Rando_NewSeed(void);
/* Host, before its New Game: the room plays the randomizer on this seed. */
void Pc_Rando_NetArm(unsigned int seed);
/* Guest, before it boots into the host's game. */
void Pc_Rando_NetJoin(unsigned int seed, int stage, int endingPick);
/* Left the room / back at the title for good. */
void Pc_Rando_NetEnd(void);
int  Pc_Rando_Shared(void);
unsigned int Pc_Rando_Seed(void);
int  Pc_Rando_StartMap(void);
/* Stage 1 = the party has entered enough areas: every door leads to the boss. */
int  Pc_Rando_Stage(void);
void Pc_Rando_NetSetStage(int stage, int endingPick);
void Pc_Rando_Stats(int* kills, int* items, int* damageHp, int* areas, int* score);
/* 0 = not a randomizer door, 1 = an ordinary one, 2 = to a miniboss or the boss. */
int  Pc_Rando_DoorClass(const s_EventData* evt);
/* The final boss of a room's run is dead (the results screen takes over). */
int  Pc_Rando_BossDead(void);
/* The boss map's music hands over to the results piece. */
void Pc_Rando_FinaleSet(int on);
int  Pc_Rando_RunSeconds(void);
/* A shared run's spawn row with no floor under it. */
int  Pc_Rando_RowBlocked(s32 x, s32 z);

#endif /* PC_RANDO_H */
