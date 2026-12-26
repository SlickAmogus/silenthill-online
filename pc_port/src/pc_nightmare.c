#include "pc_nightmare.h"
#include "pc_config.h"
#include "sh_net_session.h"
#include "sh_log.h"
#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/sound/sound_system.h"
#include "bodyprog/gfx/map_effects.h"
#include "bodyprog/gfx/world.h"
#include "bodyprog/text/text_draw.h"
#include "main/fileinfo.h"
#include <SDL.h>

extern s_WorldEnvWork g_WorldEnvWork;
extern int            g_PcNightOverride;
extern int            g_cfg_psxDither;

static int s_nmSavedDither = -1;
static int s_nmSavedReverb = -1;

static void PcNightmare_ApplyReverb(int nightmareOn)
{
    extern int  PcNightmare_GetReverbDepth(void);
    extern void PcNightmare_SetReverbDepth(int depth);
    if (nightmareOn)
    {
        if (s_nmSavedReverb < 0)
        {
            s_nmSavedReverb = PcNightmare_GetReverbDepth();
        }
        PcNightmare_SetReverbDepth(20);
    }
    else if (s_nmSavedReverb >= 0)
    {
        PcNightmare_SetReverbDepth(s_nmSavedReverb);
        s_nmSavedReverb = -1;
    }
}

static void PcNightmare_ApplyDither(int nightmareOn)
{
    if (nightmareOn)
    {
        if (s_nmSavedDither < 0)
        {
            s_nmSavedDither = g_cfg_psxDither;
        }
        g_cfg_psxDither = 0;
    }
    else if (s_nmSavedDither >= 0)
    {
        g_cfg_psxDither = s_nmSavedDither;
        s_nmSavedDither = -1;
    }
}

/* Live toggle (OFF by default; enabled by selecting NIGHTMARE or pressing F8). */
int g_PcNightmareAtmos = 0;

static s32    s_lastMapIdx      = -1;
static q19_12 s_prevHp          = 0;
static int    s_nmPoisoned      = 0;
static u32    s_nmPoisonFlashMs = 0;

static const e_CharaId s_nmShadowIds[6] = {
    Chara_AirScreamer,
    Chara_Groaner,
    Chara_GreyChild,
    Chara_Mumbler,
    Chara_Stalker,
    Chara_LarvalStalker
};
static s_CharaFileInfo s_nmOrigCharaInfo[6];
static int             s_nmCharaSaved = 0;

static void PcNightmare_ApplyCreatures(int enable)
{
    if (!s_nmCharaSaved)
    {
        for (int i = 0; i < 6; i++)
        {
            s_nmOrigCharaInfo[i] = CHARA_FILE_INFOS[s_nmShadowIds[i]];
        }
        s_nmCharaSaved = 1;
    }

    if (enable)
    {
        /* Air Screamer -> Night Flutter (same FILE_ANIM_BIRD_ANM) */
        CHARA_FILE_INFOS[Chara_AirScreamer].modelFileIdx       = FILE_CHARA_BD2_ILM;
        CHARA_FILE_INFOS[Chara_AirScreamer].textureFileIdx     = FILE_CHARA_BD2_TIM;
        CHARA_FILE_INFOS[Chara_AirScreamer].materialBlendMode  = BlendMode_Subtractive;

        /* Groaner -> Wormhead (same FILE_ANIM_DOG_ANM) */
        CHARA_FILE_INFOS[Chara_Groaner].modelFileIdx           = FILE_CHARA_DG2_ILM;
        CHARA_FILE_INFOS[Chara_Groaner].textureFileIdx         = FILE_CHARA_DG2_TIM;
        CHARA_FILE_INFOS[Chara_Groaner].materialBlendMode      = BlendMode_Subtractive;

        /* Grey Child / Mumbler / Stalker -> Shadow Stalker (same FILE_ANIM_CLD2_ANM) */
        CHARA_FILE_INFOS[Chara_GreyChild].modelFileIdx         = FILE_CHARA_CLD2_ILM;
        CHARA_FILE_INFOS[Chara_GreyChild].textureFileIdx       = FILE_CHARA_CLD2_TIM;
        CHARA_FILE_INFOS[Chara_GreyChild].materialBlendMode    = BlendMode_Subtractive;

        CHARA_FILE_INFOS[Chara_Mumbler].modelFileIdx           = FILE_CHARA_CLD2_ILM;
        CHARA_FILE_INFOS[Chara_Mumbler].textureFileIdx         = FILE_CHARA_CLD2_TIM;
        CHARA_FILE_INFOS[Chara_Mumbler].materialBlendMode      = BlendMode_Subtractive;

        CHARA_FILE_INFOS[Chara_Stalker].modelFileIdx           = FILE_CHARA_CLD2_ILM;
        CHARA_FILE_INFOS[Chara_Stalker].textureFileIdx         = FILE_CHARA_CLD2_TIM;
        CHARA_FILE_INFOS[Chara_Stalker].materialBlendMode      = BlendMode_Subtractive;

        CHARA_FILE_INFOS[Chara_LarvalStalker].modelFileIdx     = FILE_CHARA_CLD1_ILM;
        CHARA_FILE_INFOS[Chara_LarvalStalker].textureFileIdx   = FILE_CHARA_CLD1_TIM;
        CHARA_FILE_INFOS[Chara_LarvalStalker].materialBlendMode = BlendMode_Subtractive;
    }
    else
    {
        for (int i = 0; i < 6; i++)
        {
            CHARA_FILE_INFOS[s_nmShadowIds[i]] = s_nmOrigCharaInfo[i];
        }
    }
}

static int PcNightmare_IsCreatureSfx(int sfxId)
{
    switch (sfxId)
    {
        /* AirScreamer / NightFlutter */
        case 1313:
        case 1316:
        case 1376:
        case 1377:
        case 1378:
        case 1379:
        case 1380:
        case 1381:
        case 1382:
        case 1383:
        case 1590:
        /* Groaner / Wormhead */
        case 1406:
        case 1409:
        case 1410:
        case 1411:
        case 1413:
        case 1414:
        /* Stalker / GreyChild / Mumbler / LarvalStalker */
        case 1363:
        case 1364:
        case 1365:
        case 1366:
            return 1;
        default:
            return 0;
    }
}

int PcNightmare_CreatureSfxPitchPct(int sfxId, int posValid, const VECTOR3* pos)
{
    if (!g_PcNightmareAtmos || !posValid || !pos || !PcNightmare_IsCreatureSfx(sfxId))
    {
        return 100;
    }

    for (int i = 0; i < NPC_COUNT_MAX; i++)
    {
        const s_SubCharacter* npc = &g_SysWork.npcs[i];
        if (npc->model.charaId == Chara_None || npc->model.charaId == Chara_Harry)
        {
            continue;
        }
        if (npc->position.vx == pos->vx &&
            npc->position.vy == pos->vy &&
            npc->position.vz == pos->vz)
        {
            switch (npc->model.charaId)
            {
                case Chara_AirScreamer:
                case Chara_NightFlutter:
                case Chara_Groaner:
                case Chara_Wormhead:
                case Chara_GreyChild:
                case Chara_Mumbler:
                case Chara_Stalker:
                case Chara_LarvalStalker:
                    return 72;
                default:
                    return 100;
            }
        }
    }
    return 100;
}

int PcNightmare_NpcSpeedPctEx(int charaId, int health)
{
    if (!g_PcNightmareAtmos)
    {
        return 100;
    }

    switch ((e_CharaId)charaId)
    {
        case Chara_GreyChild:
            return 180;

        /* Wormheads/Groaners: tuned down from 130% so players can break their
         * 6-12m chase leash in solo, still slightly faster in co-op. */
        case Chara_Groaner:
        case Chara_Wormhead:
        {
            extern int g_PcCoopGame;
            return g_PcCoopGame ? 115 : 105;
        }

        /* Twinfeeler (mall boss): two speed phases in Nightmare.
         * Phase 1 (>= 50% HP): 1.2x. Phase 2 (< 50% HP): 1.3x. */
        case Chara_Twinfeeler:
            return (health > 0 && health < Q12(1500.0f)) ? 130 : 120;

        case Chara_AirScreamer:
        case Chara_NightFlutter:
        case Chara_Mumbler:
        case Chara_Stalker:
        case Chara_LarvalStalker:
        case Chara_Romper:
        case Chara_PuppetNurse:
        case Chara_PuppetDoctor:
        case Chara_Creeper:
        case Chara_Bloodsucker:
        case Chara_HangedScratcher:
            return 130;

        /* Other bosses & humans stay at 100%. */
        default:
            return 100;
    }
}

int PcNightmare_NpcSpeedPct(int charaId)
{
    return PcNightmare_NpcSpeedPctEx(charaId, 0);
}

int PcNightmare_ShouldRain(s32 mapIdx)
{
    switch ((e_MapIdx)mapIdx)
    {
        /* Normal exteriors */
        case MapIdx_MAP0_S00: /* Old SH intro street/alley */
        case MapIdx_MAP2_S00: /* Old/Central SH streets */
        case MapIdx_MAP5_S00: /* Lakeside / Sewers exit exterior */
        case MapIdx_MAP6_S00: /* Resort Area streets (Otherworld) */
        case MapIdx_MAP6_S03: /* Lakeside Amusement Park */
        case MapIdx_MAP6_S04: /* Amusement Park / Carousel */
        case MapIdx_MAP6_S05: /* Docks / Boat area */
        /* Otherworld interiors (metal/grates) */
        case MapIdx_MAP1_S02: /* Midwich Otherworld 1F */
        case MapIdx_MAP1_S03: /* Midwich Otherworld 2F */
        case MapIdx_MAP1_S04: /* Midwich Otherworld basement */
        case MapIdx_MAP1_S05: /* Midwich Otherworld boiler/boss */
        case MapIdx_MAP3_S02: /* Alchemilla Otherworld 1F */
        case MapIdx_MAP3_S03: /* Alchemilla Otherworld 2F */
        case MapIdx_MAP3_S04: /* Alchemilla Otherworld 3F */
        case MapIdx_MAP3_S05: /* Alchemilla Otherworld B1 */
        case MapIdx_MAP4_S02: /* Otherworld Central SH streets */
        case MapIdx_MAP4_S03: /* Otherworld Town Center / Mall */
        case MapIdx_MAP4_S04: /* Otherworld Hospital exterior */
        case MapIdx_MAP4_S05: /* Otherworld Shopping/Green Lion */
        case MapIdx_MAP7_S01: /* Nowhere */
        case MapIdx_MAP7_S02: /* Nowhere */
        case MapIdx_MAP7_S03: /* Nowhere final boss */
            return 1;
        default:
            /* Normal interiors: Cafe (MAP0_S01), normal School, normal Hospital, etc. */
            return 0;
    }
}

void PcNightmare_ApplyAtmosphere(void)
{
    if (!g_PcNightmareAtmos)
    {
        return;
    }

    /* 1. Darkness + flashlight (force night presets via upstream's override). */
    g_PcNightOverride = 1;

    /* 1b. Otherworld/Shadow Stalker creature variants. */
    PcNightmare_ApplyCreatures(1);
    PcNightmare_ApplyDither(1);
    PcNightmare_ApplyReverb(1);

    /* 2. Rain (only on exteriors & Otherworld maps; dry inside normal interiors). */
    {
        extern void sharedFunc_800D08B8_0_s00(s8 arg0, u32 arg1);
        if (PcNightmare_ShouldRain((s32)g_SavegamePtr->mapIdx))
        {
            g_MapOverlayHdr.field_16 = 2;
            g_MapOverlayHdr.field_17 = 6;
            sharedFunc_800D08B8_0_s00(6, 2);
        }
        else
        {
            g_MapOverlayHdr.field_16 = 2;
            g_MapOverlayHdr.field_17 = 0;
            sharedFunc_800D08B8_0_s00(0, 1);
        }
    }

    /* 3. Fog at night (dark blue-grey fog that coexists with darkness). */
    WorldEnv_FogParamsSet(true, 14, 18, 26);
    WorldEnv_FogDistanceSet(Q12(10.0f), Q12(28.0f));

    /* 4. Enable Volumetric Fog at Night by default when entering Nightmare
     * (runs once per map change so users can still toggle it off in F10). */
    {
        static int s_nmVolFogEnabledOnce = 0;
        if (!s_nmVolFogEnabledOnce)
        {
            g_PcConfig.volFog      = 1;
            g_PcConfig.volFogNight = 1;
            s_nmVolFogEnabledOnce  = 1;
        }
    }
}

#define NM_SAVE_BIT (1u << 27)

void PcNightmare_OnUpdate(void)
{
    /* Restore Nightmare automatically when loading a Nightmare save or quicksave. */
    if ((g_GameWork.gameState == GameState_InGame ||
         g_GameWork.gameState == GameState_MapEvent) &&
        (g_SavegamePtr->field_260 & NM_SAVE_BIT))
    {
        if (!g_PcNightmareAtmos)
        {
            g_PcNightmareAtmos = 1;
            s_lastMapIdx = -1;
        }
    }

    /* Sync host -> guests via SHSESSION_WF_NIGHTMARE (one-way lock: once
     * Nightmare is selected, it cannot be toggled off mid-run with F8). */
    if (!ShSession_IsHost())
    {
        int want = (ShSession_WorldFlags() & SHSESSION_WF_NIGHTMARE) ? 1 : 0;
        if (want && !g_PcNightmareAtmos)
        {
            g_PcNightmareAtmos = 1;
            s_lastMapIdx = -1;
        }
    }
    else if (g_PcConfig.nightmareMode && !g_PcNightmareAtmos)
    {
        g_PcNightmareAtmos = 1;
        s_lastMapIdx = -1;
    }
    else if (g_PcNightmareAtmos && !g_PcConfig.nightmareMode)
    {
        /* Started in Single-player NIGHTMARE and later hosted/invited a friend:
         * propagate nightmareMode so the session broadcasts SHSESSION_WF_NIGHTMARE. */
        g_PcConfig.nightmareMode = 1;
    }

    if (!g_PcNightmareAtmos)
    {
        return;
    }

    if (g_GameWork.gameState == GameState_InGame ||
        g_GameWork.gameState == GameState_MapEvent)
    {
        /* Stamp the Nightmare bit into the savegame so normal saves and
         * quicksaves ("anywhere") reload with Nightmare active. */
        g_SavegamePtr->field_260 |= NM_SAVE_BIT;

        /* Re-apply rain & dark fog on every map change. */
        if (s_lastMapIdx != (s32)g_SavegamePtr->mapIdx)
        {
            s_lastMapIdx = (s32)g_SavegamePtr->mapIdx;
            PcNightmare_ApplyAtmosphere();
        }

        /* Keep darkness + fog active every frame (so map scripts can't turn fog off). */
        g_PcNightOverride        = 1;
        g_PcConfig.lowHealthGlow = 0; /* Lock Low HP Glow OFF in Nightmare. */
        PcNightmare_ApplyDither(1);
        PcNightmare_ApplyReverb(1);
        if (!g_WorldEnvWork.isFogEnabled)
        {
            WorldEnv_FogParamsSet(true, 14, 18, 26);
            WorldEnv_FogDistanceSet(Q12(10.0f), Q12(28.0f));
        }

        /* Keep flashlight on in dark outdoor/indoor areas. */
        if (!g_SysWork.field_2388.isFlashlightOn_15)
        {
            Game_TurnFlashlightOn();
        }

        /* Solo Nightmare enemy HP scaling (co-op uses sh_net_npc.c directly). */
        {
            extern int g_PcCoopGame;
            extern int ShNet_CoopEnemyHealthPct(void);
            static u8        s_soloScaled[NPC_COUNT_MAX];
            static e_CharaId s_soloChara[NPC_COUNT_MAX];
            if (!g_PcCoopGame)
            {
                int pct = ShNet_CoopEnemyHealthPct();
                for (int k = 0; k < NPC_COUNT_MAX; k++)
                {
                    s_SubCharacter* npc = &g_SysWork.npcs[k];
                    if (npc->model.charaId == Chara_None || npc->health <= 0)
                    {
                        s_soloScaled[k] = 0;
                        s_soloChara[k]  = Chara_None;
                        continue;
                    }
                    if (!s_soloScaled[k] || s_soloChara[k] != npc->model.charaId)
                    {
                        q19_12 before   = npc->health;
                        npc->health     = (q19_12)(((long long)before * pct) / 100);
                        s_soloScaled[k] = 1;
                        s_soloChara[k]  = npc->model.charaId;
                    }
                }
            }
        }

        /* Split Head (MAP1_S05) starts directly in Phase 2 (SplitHeadControl_5)
         * in Nightmare, skipping the slow head-butt Phase 1. Also patches
         * SPLIT_HEAD_ANIM_INFOS[19].linkStatus (0x13 end of anim 9, keyframes
         * 132..161) from 0x02 (roar) -> 0x16 (WalkForward) so the rare head-shake
         * loops cleanly back into walking instead of stalling in the roar. */
        if (g_SavegamePtr->mapIdx == MapIdx_MAP1_S05)
        {
            extern s_AnimInfo SPLIT_HEAD_ANIM_INFOS[30];
            static u32 s_shNextAnim9Ms = 0;
            u32 nowMs = SDL_GetTicks();

            SPLIT_HEAD_ANIM_INFOS[19].linkStatus = 0x16;

            for (int k = 0; k < NPC_COUNT_MAX; k++)
            {
                s_SubCharacter* npc = &g_SysWork.npcs[k];
                if (npc->model.charaId != Chara_SplitHead || npc->health <= 0)
                {
                    continue;
                }
                if (npc->model.controlState == 2 /* SplitHeadControl_2 */)
                {
                    npc->model.controlState = 5; /* SplitHeadControl_5 (Phase 2) */
                    npc->properties.splitHead.flags |= (1 << 4); /* SplitHeadFlag_4 */
                    s_shNextAnim9Ms = nowMs + 3500u;
                }
                else if (npc->model.controlState == 5 &&
                         s_shNextAnim9Ms != 0 && nowMs >= s_shNextAnim9Ms)
                {
                    if (ANIM_STATUS_IDX_GET(npc->model.anim.status) == 11)
                    {
                        npc->model.anim.status = ANIM_STATUS(9, false); /* keyframes 132..161 */
                        s_shNextAnim9Ms        = nowMs + 8000u;
                    }
                    else
                    {
                        s_shNextAnim9Ms = nowMs + 1500u;
                    }
                }
            }
        }

        /* Twinfeeler (MAP4_S03) poison mechanic in Nightmare:
         * Taking damage while Twinfeeler is alive poisons the player (slow
         * progressive HP drain every 2.5s down to 5 HP). Only using a
         * First-Aid Kit or Ampoule cures it. Each player tracks their own
         * poison state independently in Co-op. */
        {
            static u32 s_nmPoisonTickMs = 0;
            static s32 s_nmPrevCureCnt  = -1;

            s32 cureCnt = 0;
            for (int idx = 0; idx < INV_ITEM_COUNT_MAX; idx++)
            {
                u8 id = g_SavegamePtr->items[idx].id_0;
                if (id == InvItemId_FirstAidKit || id == InvItemId_Ampoule)
                {
                    cureCnt += g_SavegamePtr->items[idx].count_1;
                }
            }

            q19_12 curHp = g_SysWork.playerWork.player.health;
            q19_12 pendingDmg = g_SysWork.playerWork.player.damage.amount;
            u32 nowMs = SDL_GetTicks();

            if (curHp <= Q12(0.0f))
            {
                s_nmPoisoned = 0;
            }
            else if (s_nmPoisoned && s_nmPrevCureCnt >= 0 && cureCnt < s_nmPrevCureCnt)
            {
                /* Cured by using a First-Aid Kit or Ampoule. */
                s_nmPoisoned = 0;
            }

            if (!s_nmPoisoned && g_SavegamePtr->mapIdx == MapIdx_MAP4_S03 &&
                (pendingDmg > 0 || (s_prevHp > curHp && s_prevHp > 0)))
            {
                for (int k = 0; k < NPC_COUNT_MAX; k++)
                {
                    const s_SubCharacter* npc = &g_SysWork.npcs[k];
                    if (npc->model.charaId == Chara_Twinfeeler && npc->health > 0)
                    {
                        s_nmPoisoned     = 1;
                        s_nmPoisonTickMs = nowMs + 2500u;
                        break;
                    }
                }
            }

            if (s_nmPoisoned && nowMs >= s_nmPoisonTickMs && curHp > Q12(5.0f))
            {
                q19_12 nextHp = curHp - Q12(4.0f);
                if (nextHp < Q12(5.0f))
                {
                    nextHp = Q12(5.0f);
                }
                g_SysWork.playerWork.player.health = nextHp;
                s_nmPoisonTickMs  = nowMs + 2500u;
                s_nmPoisonFlashMs = nowMs + 450u;
            }

            s_nmPrevCureCnt = cureCnt;
        }

        s_prevHp = g_SysWork.playerWork.player.health;
    }
    else if (g_GameWork.gameState == GameState_InventoryScreen ||
             g_GameWork.gameState == GameState_PaperMapScreen)
    {
        /* Live inventory & paper map in Nightmare: world does NOT pause!
         * PaperMapScreen can tick faster than gameplay, so throttle NPC ticks
         * to ~30 Hz there to avoid sped-up enemy flaps/animations. */
        extern void Game_NpcUpdate(void);
        extern void func_80066E7C(void);
        extern void Screen_Init(s32 width, bool isInterlaced);
        if (g_GameWork.gameState == GameState_PaperMapScreen)
        {
            static u32 s_lastMapNpcMs = 0;
            u32 nowMs = SDL_GetTicks();
            if (nowMs - s_lastMapNpcMs >= 33u)
            {
                s_lastMapNpcMs = nowMs;
                Game_NpcUpdate();
            }
        }
        else
        {
            Game_NpcUpdate();
        }

        q19_12 curHp = g_SysWork.playerWork.player.health;
        q19_12 pendingDmg = g_SysWork.playerWork.player.damage.amount;
        if (pendingDmg > 0 || (s_prevHp > curHp && s_prevHp > 0))
        {
            /* Knock player out of inventory/map immediately on hit. */
            if (g_GameWork.gameState == GameState_PaperMapScreen)
            {
                func_80066E7C();
            }
            Screen_Init(SCREEN_WIDTH, false);
            g_GameWork.gameStatePrev = GameState_InGame;
            Game_StateSetNext(GameState_InGame);
            g_SysWork.sysState = SysState_Gameplay;
        }
        s_prevHp = curHp;
    }
}

void PcNightmare_UpdateParticles(s32 arg0, s32 mapIdx, s32 arg2)
{
    extern void Particle_SystemUpdate(s32 unused, e_MapIdx mapIdx, s32 arg3);
    extern void sharedFunc_800D08B8_0_s00(s8 arg0, u32 arg1);
    if (g_PcNightmareAtmos)
    {
        if (arg2 != 1)
        {
            if (PcNightmare_ShouldRain(mapIdx))
            {
                sharedFunc_800D08B8_0_s00(6, 2);
            }
            else
            {
                sharedFunc_800D08B8_0_s00(0, 1);
            }
        }
        Particle_SystemUpdate(arg0, (e_MapIdx)mapIdx, arg2);
        return;
    }
    if (g_MapOverlayHdr.particlesUpdate != NULL)
    {
        g_MapOverlayHdr.particlesUpdate(arg0, (e_MapIdx)mapIdx, arg2);
    }
}

void PcNightmare_OnRender(void)
{
    /* Rain now uses SH1's native 3D rain system (MAP_PARTICLE_HAS_RAIN = 1). */
    if (!g_PcNightmareAtmos || !s_nmPoisoned)
    {
        return;
    }

    if (g_GameWork.gameState == GameState_InGame)
    {
        u32 nowMs = SDL_GetTicks();
        Gfx_StringSetColor((nowMs < s_nmPoisonFlashMs) ? StringColorId_Green : StringColorId_Gold);
        Gfx_StringSetPosition(10, 200);
        Gfx_StringDraw("POISONED", 16);
        Gfx_StringSetColor(StringColorId_White);
    }
    else if (g_GameWork.gameState == GameState_InventoryScreen)
    {
        u32 nowMs = SDL_GetTicks();
        Gfx_StringSetColor((nowMs < s_nmPoisonFlashMs) ? StringColorId_Green : StringColorId_Gold);
        Gfx_StringSetPosition(20, -32);
        Gfx_StringDraw("POISONED", 16);
        Gfx_StringSetColor(StringColorId_White);
        Gfx_StringSetPosition(20, -18);
        Gfx_StringDraw("Use_First-Aid", 16);
        Gfx_StringSetPosition(20, -4);
        Gfx_StringDraw("or_Ampoule", 16);
    }
}
