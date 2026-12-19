#include "pc_nightmare.h"
#include "pc_config.h"
#include "sh_net_session.h"
#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/map/map.h"
#include "main/fileinfo.h"

static u32 s_nmRngState = 0x19990131u;
static s32 s_nmLastMapIdx = -1;
static s_MapOverlayHdr s_nmMapHdr;
static q19_12 s_nmPrevHp = 0;
static int s_nmDamageHandled = 0;

static u32 PcNightmare_NextRand(void)
{
    s_nmRngState = s_nmRngState * 1664525u + 1013904223u;
    return s_nmRngState;
}

static void PcNightmare_ApplyShadowStalkers(void)
{
    if (!g_PcConfig.nightmareShadowStalkers) return;

    CHARA_FILE_INFOS[Chara_GreyChild].modelFileIdx       = FILE_CHARA_CLD2_ILM;
    CHARA_FILE_INFOS[Chara_GreyChild].textureFileIdx     = FILE_CHARA_CLD2_TIM;
    CHARA_FILE_INFOS[Chara_GreyChild].materialBlendMode  = BlendMode_Subtractive;

    CHARA_FILE_INFOS[Chara_Mumbler].modelFileIdx         = FILE_CHARA_CLD2_ILM;
    CHARA_FILE_INFOS[Chara_Mumbler].textureFileIdx       = FILE_CHARA_CLD2_TIM;
    CHARA_FILE_INFOS[Chara_Mumbler].materialBlendMode    = BlendMode_Subtractive;

    CHARA_FILE_INFOS[Chara_Stalker].modelFileIdx         = FILE_CHARA_CLD2_ILM;
    CHARA_FILE_INFOS[Chara_Stalker].textureFileIdx       = FILE_CHARA_CLD2_TIM;
    CHARA_FILE_INFOS[Chara_Stalker].materialBlendMode    = BlendMode_Subtractive;

    CHARA_FILE_INFOS[Chara_LarvalStalker].modelFileIdx   = FILE_CHARA_CLD1_ILM;
    CHARA_FILE_INFOS[Chara_LarvalStalker].textureFileIdx = FILE_CHARA_CLD1_TIM;
    CHARA_FILE_INFOS[Chara_LarvalStalker].materialBlendMode = BlendMode_Subtractive;
}

int PcNightmare_IsActive(void)
{
    if (!ShSession_IsHost() && (ShSession_WorldFlags() & SHSESSION_WF_NIGHTMARE))
    {
        return 1;
    }
    return g_PcConfig.nightmareMode ? 1 : 0;
}

int PcNightmare_IsCustomDifficulty(void)
{
    if (!g_PcConfig.nightmareMode) return 0;
    if (g_PcConfig.nightmareDamageMult != 2.0f) return 1;
    if (g_PcConfig.nightmareCritChance != 5) return 1;
    if (g_PcConfig.nightmareStalkerSpeed != 1.8f) return 1;
    if (!g_PcConfig.nightmareShadowStalkers) return 1;
    if (!g_PcConfig.nightmareOtherworld) return 1;
    if (!g_PcConfig.nightmareHideHealth) return 1;
    return 0;
}

void PcNightmare_Init(void)
{
    if (!g_PcConfig.nightmareMode) return;

    g_PcConfig.onlineEnemyDamagePct = 100;
    g_PcConfig.onlineEnemyHealthPct = 100;
    s_nmLastMapIdx = -1;
    PcNightmare_ApplyShadowStalkers();
}

void PcNightmare_OnMapLoad(s32 mapIdx)
{
    (void)mapIdx;
    if (!g_PcConfig.nightmareMode) return;

    g_PcConfig.onlineEnemyDamagePct = 100;
    g_PcConfig.onlineEnemyHealthPct = 100;

    PcNightmare_ApplyShadowStalkers();
    if (g_PcConfig.nightmareOtherworld && g_pMapOverlayHeader != NULL)
    {
        g_pMapOverlayHeader->field_16 = 2;
        g_pMapOverlayHeader->field_17 = 6;
    }
}

static s32 PcNightmare_ScaleDamage(s32 baseDamage)
{
    if (baseDamage <= 0) return baseDamage;

    s32 scaled = (s32)((float)baseDamage * g_PcConfig.nightmareDamageMult);
    int isCrit = 0;
    if (g_PcConfig.nightmareCritChance > 0)
    {
        if ((s32)(PcNightmare_NextRand() % 100u) < g_PcConfig.nightmareCritChance)
        {
            scaled *= 2;
            isCrit = 1;
        }
    }
    if (!isCrit && scaled > Q12(75.0f))
    {
        scaled = Q12(75.0f);
    }
    return scaled;
}

void PcNightmare_OnPlayerDamage(s32* damage)
{
    if (!g_PcConfig.nightmareMode || !damage || *damage <= 0) return;
    s_nmDamageHandled = 1;
    *damage = PcNightmare_ScaleDamage(*damage);
}

void PcNightmare_OnUpdate(void)
{
    if (ShSession_IsHost())
    {
        ShSession_RequestWorldFlags((g_PcConfig.onlineCoopLiving ? SHSESSION_WF_LIVING : 0) |
                                    (g_PcConfig.nightmareMode    ? SHSESSION_WF_NIGHTMARE : 0));
    }
    else if (ShSession_WorldFlags() & SHSESSION_WF_NIGHTMARE)
    {
        g_PcConfig.nightmareMode = 1;
    }
    if (!g_PcConfig.nightmareMode) return;

    g_PcConfig.onlineEnemyDamagePct = 100;
    g_PcConfig.onlineEnemyHealthPct = 100;

    s_nmDamageHandled = 0;
    PcNightmare_ApplyShadowStalkers();

    if (g_SysWork.sysState == SysState_Gameplay &&
        (g_GameWork.gameState == GameState_InGame || g_GameWork.gameState == GameState_MapEvent) &&
        g_pMapOverlayHeader != NULL)
    {
        if (g_PcConfig.nightmareOtherworld &&
            (s_nmLastMapIdx != g_SavegamePtr->mapIdx ||
             g_pMapOverlayHeader->field_16 != 2 ||
             g_pMapOverlayHeader->field_17 != 6))
        {
            extern void Gfx_MapEffectsAssign(s_MapOverlayHdr* mapHdr);
            extern void Game_TurnFlashlightOn(void);
            s_nmLastMapIdx = g_SavegamePtr->mapIdx;
            g_pMapOverlayHeader->field_16 = 2;
            g_pMapOverlayHeader->field_17 = 6;

            if (g_SavegamePtr->mapIdx != 0)
            {
                Gfx_MapEffectsAssign(g_pMapOverlayHeader);
                if (g_pMapOverlayHeader->enviromentSet != NULL)
                {
                    g_pMapOverlayHeader->enviromentSet(6, 127);
                }
                Game_TurnFlashlightOn();
            }
        }
        else if (g_PcConfig.nightmareOtherworld && g_SavegamePtr->mapIdx != 0 &&
                 g_pMapOverlayHeader->enviromentSet != NULL)
        {
            static int s_nmWeatherTick = 0;
            if ((++s_nmWeatherTick % 60) == 0)
            {
                g_pMapOverlayHeader->enviromentSet(6, 127);
            }
        }

        float extraMult = g_PcConfig.nightmareStalkerSpeed - 1.0f;
        if (extraMult > 0.01f)
        {
            for (int i = 0; i < (int)(sizeof(g_SysWork.npcs) / sizeof(g_SysWork.npcs[0])); i++)
            {
                s_SubCharacter* npc = &g_SysWork.npcs[i];
                if (npc->model.charaId == Chara_GreyChild ||
                    npc->model.charaId == Chara_Mumbler ||
                    npc->model.charaId == Chara_Stalker ||
                    npc->model.charaId == Chara_LarvalStalker)
                {
                    if (npc->health > Q12(0.0f) && npc->moveSpeed > Q12(0.0f) && g_DeltaTime > Q12(0.0f))
                    {
                        q19_12 extraDist = Q12_MULT_PRECISE(Q12_MULT_FLOAT_PRECISE(npc->moveSpeed, extraMult), g_DeltaTime);
                        npc->position.vx += Q12_MULT(extraDist, Math_Sin(npc->rotation.vy));
                        npc->position.vz += Q12_MULT(extraDist, Math_Cos(npc->rotation.vy));
                        npc->model.anim.time += Q12_MULT_PRECISE(Q12_MULT_FLOAT_PRECISE(npc->moveSpeed, 30.67f * extraMult), g_DeltaTime);
                    }
                }
            }
        }

        /* Global Noise + Flashlight Detection for all enemies */
        {
            int flashlightOn = !(g_SavegamePtr->itemToggleFlags & ItemToggleFlag_FlashlightOff);
            q19_12 pSpeed = g_SysWork.playerWork.player.moveSpeed;
            q19_12 detectRange = Q12(3.0f);
            if (flashlightOn)            detectRange = Q12(10.0f);
            else if (pSpeed > Q12(1.5f)) detectRange = Q12(8.0f);
            else if (pSpeed > Q12(0.2f)) detectRange = Q12(5.0f);

            q19_12 px = g_SysWork.playerWork.player.position.vx;
            q19_12 pz = g_SysWork.playerWork.player.position.vz;
            for (int i = 0; i < (int)(sizeof(g_SysWork.npcs) / sizeof(g_SysWork.npcs[0])); i++)
            {
                s_SubCharacter* npc = &g_SysWork.npcs[i];
                if (npc->health > Q12(0.0f) && npc->model.charaId >= Chara_GreyChild)
                {
                    q19_12 dx = px - npc->position.vx;
                    q19_12 dz = pz - npc->position.vz;
                    if (ABS(dx) < detectRange && ABS(dz) < detectRange)
                    {
                        npc->rotation.vy = ratan2(dx, dz);
                    }
                }
            }
        }

        static int s_nmDamageCooldown = 0;
        if (s_nmDamageCooldown > 0) s_nmDamageCooldown--;

        q19_12 curHp = g_SysWork.playerWork.player.health;
        if (!s_nmDamageHandled && s_nmDamageCooldown == 0 && s_nmPrevHp > curHp && s_nmPrevHp > 0 && curHp > 0)
        {
            s_nmDamageCooldown = 30;
            q19_12 damageDelta = s_nmPrevHp - curHp;
            q19_12 targetDamage = (q19_12)PcNightmare_ScaleDamage(damageDelta);
            q19_12 extraDamage = targetDamage - damageDelta;
            if (extraDamage > Q12(20.0f))
            {
                extraDamage = Q12(20.0f);
            }
            if (extraDamage > 0)
            {
                curHp -= extraDamage;
                if (s_nmPrevHp >= Q12(70.0f) && curHp < Q12(15.0f))
                {
                    curHp = Q12(15.0f); /* Anti-oneshot from healthy */
                }
                if (curHp < 0) curHp = 0;
                g_SysWork.playerWork.player.health = curHp;
            }
        }
        s_nmPrevHp = g_SysWork.playerWork.player.health;
    }
    else
    {
        s_nmPrevHp = g_SysWork.playerWork.player.health;
    }

    /* Mandatory Live Inventory / Map in Nightmare Mode */
    if (g_GameWork.gameState == GameState_InventoryScreen ||
        g_GameWork.gameState == GameState_PaperMapScreen)
    {
        extern void Game_NpcUpdate(void);
        Game_NpcUpdate();
    }
}

static POLY_G4 s_nmVignetteQuads[2][4];
static DR_MODE s_nmVignetteDrMode[2];
static int     s_nmVignetteInited = 0;

static void PcNightmare_DrawVignette(u8 r, u8 g, u8 b, u8 alpha)
{
    if (alpha == 0) return;
    int buf = g_ActiveBufferIdx;
    if (!s_nmVignetteInited)
    {
        s_nmVignetteInited = 1;
        for (int b_idx = 0; b_idx < 2; b_idx++)
        {
            SetDrawMode(&s_nmVignetteDrMode[b_idx], 0, 0, GetTPage(0, 1, 0, 0), 0);
            for (int q = 0; q < 4; q++)
            {
                SetPolyG4(&s_nmVignetteQuads[b_idx][q]);
                SetSemiTrans(&s_nmVignetteQuads[b_idx][q], 1);
            }
        }
    }

    short halfH = 120;
    float aspect = 1.333333f;
    if (g_PcConfig.windowWidth > 0 && g_PcConfig.windowHeight > 0)
        aspect = (float)g_PcConfig.windowWidth / (float)g_PcConfig.windowHeight;
    if (aspect < 1.333333f) aspect = 1.333333f;
    short halfW = (short)(120.0f * aspect + 16.0f);
    short borderX = (short)(28.0f * (aspect / 1.333333f));
    short borderY = 30;

    short xL = -halfW, xR = halfW, yT = -halfH, yB = halfH;
    short inXL = xL + borderX, inXR = xR - borderX, inYT = yT + borderY, inYB = yB - borderY;
    u8 oR = (u8)((r * alpha) / 255), oG = (u8)((g * alpha) / 255), oB = (u8)((b * alpha) / 255);

    POLY_G4* q0 = &s_nmVignetteQuads[buf][0];
    q0->x0 = xL;   q0->y0 = yT;   q0->r0 = oR; q0->g0 = oG; q0->b0 = oB;
    q0->x1 = xR;   q0->y1 = yT;   q0->r1 = oR; q0->g1 = oG; q0->b1 = oB;
    q0->x2 = inXL; q0->y2 = inYT; q0->r2 = 0;  q0->g2 = 0;  q0->b2 = 0;
    q0->x3 = inXR; q0->y3 = inYT; q0->r3 = 0;  q0->g3 = 0;  q0->b3 = 0;

    POLY_G4* q1 = &s_nmVignetteQuads[buf][1];
    q1->x0 = inXL; q1->y0 = inYB; q1->r0 = 0;  q1->g0 = 0;  q1->b0 = 0;
    q1->x1 = inXR; q1->y1 = inYB; q1->r1 = 0;  q1->g1 = 0;  q1->b1 = 0;
    q1->x2 = xL;   q1->y2 = yB;   q1->r2 = oR; q1->g2 = oG; q1->b2 = oB;
    q1->x3 = xR;   q1->y3 = yB;   q1->r3 = oR; q1->g3 = oG; q1->b3 = oB;

    POLY_G4* q2 = &s_nmVignetteQuads[buf][2];
    q2->x0 = xL;   q2->y0 = yT;   q2->r0 = oR; q2->g0 = oG; q2->b0 = oB;
    q2->x1 = inXL; q2->y1 = inYT; q2->r1 = 0;  q2->g1 = 0;  q2->b1 = 0;
    q2->x2 = xL;   q2->y2 = yB;   q2->r2 = oR; q2->g2 = oG; q2->b2 = oB;
    q2->x3 = inXL; q2->y3 = inYB; q2->r3 = 0;  q2->g3 = 0;  q2->b3 = 0;

    POLY_G4* q3 = &s_nmVignetteQuads[buf][3];
    q3->x0 = inXR; q3->y0 = inYT; q3->r0 = 0;  q3->g0 = 0;  q3->b0 = 0;
    q3->x1 = xR;   q3->y1 = yT;   q3->r1 = oR; q3->g1 = oG; q3->b1 = oB;
    q3->x2 = inXR; q3->y2 = inYB; q3->r2 = 0;  q3->g2 = 0;  q3->b2 = 0;
    q3->x3 = xR;   q3->y3 = yB;   q3->r3 = oR; q3->g3 = oG; q3->b3 = oB;

    void* ot = (void*)&g_OtTags0[buf][5];
    AddPrim(ot, &s_nmVignetteDrMode[buf]);
    AddPrim(ot, q0);
    AddPrim(ot, q1);
    AddPrim(ot, q2);
    AddPrim(ot, q3);
}

void PcNightmare_ModifyRadioAttributes(s32* volume, s32* pitch)
{
    if (!g_PcConfig.nightmareMode || !g_PcConfig.nightmareRadioDistort) return;

    q19_12 hp = g_SysWork.playerWork.player.health;
    if (hp <= Q12(35.0f))
    {
        if (volume)
        {
            s32 loudness = 255 - *volume;
            if (loudness > 0)
            {
                loudness = (loudness * 4) / 10;
                *volume  = 255 - loudness;
            }
        }
        if (pitch)
        {
            static q19_12 s_nmRadioPhase = 0;
            s_nmRadioPhase += Q12(0.03f);
            s32 wobble = (Math_Sin(s_nmRadioPhase) >> 10);
            *pitch += (hp <= Q12(15.0f)) ? (wobble * 2) : wobble;
        }
    }
}

void PcNightmare_OnRender(void)
{
    if (!g_PcConfig.nightmareMode || !g_PcConfig.nightmareLowHealthFx) return;
    if (g_GameWork.gameState != GameState_InGame && g_GameWork.gameState != GameState_MapEvent) return;

    q19_12 hp = g_SysWork.playerWork.player.health;
    if (hp > Q12(0.0f) && hp <= Q12(35.0f))
    {
        static q19_12 s_cardiacTimeQ12 = 0;
        q19_12 periodQ12 = (hp <= Q12(15.0f)) ? Q12(0.75f) : Q12(1.15f);
        q19_12 dt = (g_DeltaTime > 0) ? g_DeltaTime : Q12(1.0f / 60.0f);
        s_cardiacTimeQ12 += dt;
        if (s_cardiacTimeQ12 >= periodQ12) s_cardiacTimeQ12 %= periodQ12;

        u32 phase = (u32)((s_cardiacTimeQ12 * 1000) / periodQ12);
        s32 pulse = 0;
        if (phase < 200)
            pulse = Math_Sin((u16)((phase * 2048) / 200));
        else if (phase >= 260 && phase < 440)
            pulse = (Math_Sin((u16)(((phase - 260) * 2048) / 180)) * 6) / 10;

        int baseIntensity  = (hp <= Q12(15.0f)) ? 45 : 28;
        int peakAdd        = (hp <= Q12(15.0f)) ? 115 : 75;
        int finalIntensity = CLAMP(baseIntensity + ((peakAdd * pulse) >> 12), 20, 175);
        PcNightmare_DrawVignette(220, 10, 10, (u8)finalIntensity);
    }
}
