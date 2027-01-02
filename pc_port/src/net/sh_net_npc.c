/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_net_npc.c - the host's monsters, shared with everyone in a co-op game.
 *
 * The host runs monsters exactly as single-player does. A few times a frame
 * second it sends what each one looks like (position, the exact keyframe pair
 * and blend its AI last posed it with, health, collision); every guest shows
 * them as PUPPETS: real entries in g_SysWork.npcs whose AI is skipped and
 * whose state comes from the host instead, so they draw, light, block, show on
 * the radio and take bullets through the game's own code. A guest's hit on a
 * puppet is lifted off it before anything can react and sent to the host,
 * which applies it to the real monster the way func_8008B714 would have; the
 * host's AI then flinches, staggers or dies, and the guest sees that in the
 * next snapshot.
 *
 * Scope: every monster with a spawn row (npc->field_40): the map's spawn
 * table, including the bosses that live in it (Split Head, Floatstinger,
 * Twinfeeler), and the scripted Chara_Spawn monsters that use the same row
 * identity. Monster Cybil, the Incubus and cutscene actors stay local: their
 * map scripts write their slots directly. A boss is shown on a guest only
 * once that guest's own intro is done (the intro script drives slot 0).
 *
 * Every player runs the monsters around it. A monster belongs to whoever
 * spawned it (or took it over), and that player shares it with the room
 * (SHNET_MSG_S_NPC); the others show it as a puppet. So a host who walks into
 * another room leaves the hallway's monsters running for the partner still
 * in it, instead of taking them along when its own room load wipes them.
 *  - A row (spawn-table entry) is one monster: nobody spawns a row a partner
 *    is sharing (Pc_NetNpc_GuestSkipRow).
 *  - Two copies of one row (both arrived at once, or a host walking back in
 *    spawns before the partner's copy is heard) settle on the one alive the
 *    longest; the other becomes a puppet of it. Each entry carries its age.
 *  - A puppet whose owner stopped sharing it (a room load, another map, gone
 *    from the session) while it is alive and not killed is taken over by the
 *    partner nearest it, at its position and health (Npc_Adopt).
 *  - A boss is the host's, as before: its map script and intro are the
 *    host's to drive.
 * Kills travel in every owner's snapshot (ovlEnemyStates is only ever
 * cleared), and the host's event flags and states as before. The host still
 * streams chunks and keeps collision around every partner
 * (bodyprog_80040B74.c) and keeps a monster alive while any player is near.
 */

#include "game.h"
#include "bodyprog/bodyprog.h"
#include "bodyprog/math/math.h"
#include "bodyprog/game_boot/fs_chara_anim.h"
#include "bodyprog/sound/sound_system.h"
#include "bodyprog/player.h"
#include "bodyprog/collision/collision.h"

#include <string.h>

#include "sh_net.h"
#include "pc_config.h" /* Pc_LongViewActive */
#include "sh_net_npc.h"
#include "sh_net_proto.h"
#include "sh_net_session.h"
#include "sh_net_platform.h"
#include "sh_log.h"

void func_8005DC1C(e_SfxId sfxId, const VECTOR3* pos, q23_8 vol, s32 soundType);
void func_8005DD44(e_SfxId sfxId, VECTOR3* pos, q23_8 vol, s8 pitch);

#define NPC_ROWS        32          /* field_228C / ovlEnemyStates are 32-bit masks */
#define NPC_SNAP_MS     33          /* ~30 Hz */
#define NPC_ENTRY       71          /* exactly what Npc_PutEntry writes */
#define NPC_PER_DGRAM   14          /* inside one relayed datagram with the kind byte and the sounds */
#define NPC_SNAP_HDR    13
#define NPC_SFX_MAX     8
#define NPC_SFX_ENTRY   7
#define NPC_SFX_RESEND  150
#define NPC_GONE_MS     900         /* a row missing from snapshots this long is gone (or ours to take over) */
#define NPC_REMOTE_MS   1500        /* a row a partner shared this recently is theirs: we do not spawn it */
#define NPC_TIE_MS      250         /* two copies this close in age: the lower player id keeps it */
#define NPC_DUP_MS      500         /* two copies still both shared after this long: the lower player id keeps it */
#define NPC_OWNER_MS    200         /* a puppet's owner heard this recently keeps it over another sender */

extern int g_PcCoopGame;

/* ------------------------------------------------------------------ */
/* Role                                                                */
/* ------------------------------------------------------------------ */

static int Npc_Role(void)
{
    if (!g_PcCoopGame || !ShSession_Active() || ShSession_MemberCount() < 2 ||
        g_SavegamePtr == NULL || g_GameWork.gameState != GameState_InGame)
    {
        return PC_NETNPC_NONE;
    }
    return ShSession_IsHost() ? PC_NETNPC_HOST : PC_NETNPC_GUEST;
}

int Pc_NetNpc_Role(void)
{
    return Npc_Role();
}

static int Npc_Coop(void)
{
    return Npc_Role() != PC_NETNPC_NONE;
}

static int Npc_IsBoss(int charaId)
{
    return charaId == Chara_SplitHead || charaId == Chara_Floatstinger || charaId == Chara_Twinfeeler ||
           charaId == Chara_AirScreamer;
}

static int Npc_Adopt(int row);

/* A room member's name, for the log. */
static const char* Cut_NameOfId(unsigned long long id)
{
    int i, n = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        if (m && m->steamId == id && m->name[0]) return m->name;
    }
    return "a partner";
}

static int Npc_Replicable(const s_SubCharacter* npc)
{
    return npc->model.charaId > Chara_None && npc->model.charaId <= Chara_MonsterCybil &&
           npc->model.charaId != Chara_Padlock && npc->model.charaId != Chara_MonsterCybil &&
           npc->model.charaId != Chara_Incubus && npc->field_40 >= 0 && npc->field_40 < NPC_ROWS;
}

/* Partners on this map with a live pose: world position and chunk cell.
 * Host role only; cached briefly since the chunk code asks every frame. */
static int Npc_Partners(s32* px, s32* pz, s32* cx, s32* cz, int max)
{
    static s32          c_px[SHSESSION_MAX_MEMBERS], c_pz[SHSESSION_MAX_MEMBERS];
    static s32          c_cx[SHSESSION_MAX_MEMBERS], c_cz[SHSESSION_MAX_MEMBERS];
    static int          c_n;
    static int          c_map = -1;
    static unsigned int c_ms;
    const unsigned int  now = ShNetPlat_Millis();
    int                 i, n;

    if (now - c_ms > 50u || c_map != (int)g_SavegamePtr->mapIdx)
    {
        c_ms  = now;
        c_map = (int)g_SavegamePtr->mapIdx;
        c_n  = 0;
        if (Npc_Role() == PC_NETNPC_HOST)
        {
            n = ShSession_MemberCount();
            for (i = 0; i < n && c_n < SHSESSION_MAX_MEMBERS; i++)
            {
                const ShSessionMember* m = ShSession_Member(i);
                ShSessionPoseNow       pn;
                if (!m || m->steamId == ShSession_SelfId() || m->poseMs == 0 ||
                    m->mapIdx != (int)g_SavegamePtr->mapIdx || (int)(now - m->poseMs) > 3000 ||
                    !ShSession_MemberPoseNow(i, &pn))
                {
                    continue;
                }
                c_px[c_n] = pn.x;
                c_pz[c_n] = pn.z;
                c_cx[c_n] = FLOOR_TO_STEP(Q12_TO_Q8(pn.x), Q12_TO_Q8(CHUNK_CELL_SIZE));
                c_cz[c_n] = FLOOR_TO_STEP(Q12_TO_Q8(pn.z), Q12_TO_Q8(CHUNK_CELL_SIZE));
                c_n++;
            }
        }
    }
    n = c_n < max ? c_n : max;
    for (i = 0; i < n; i++)
    {
        if (px) px[i] = c_px[i];
        if (pz) pz[i] = c_pz[i];
        if (cx) cx[i] = c_cx[i];
        if (cz) cz[i] = c_cz[i];
    }
    return n;
}

int Pc_NetNpc_PartnerCells(s32* px, s32* pz, s32* cx, s32* cz, int max)
{
    return Npc_Partners(px, pz, cx, cz, max);
}

int Pc_NetNpc_ChunkNearPartner(s32 cellX, s32 cellZ, int isExterior)
{
    s32 cx[SHSESSION_MAX_MEMBERS], cz[SHSESSION_MAX_MEMBERS];
    int i, n = Npc_Partners(NULL, NULL, cx, cz, SHSESSION_MAX_MEMBERS);
    /* The same windows the host's own cell keeps: +-1 outside, the +-2 X /
     * +-1 Z interior draw window inside. */
    const s32 wx = isExterior ? 1 : 2, wz = 1;
    for (i = 0; i < n; i++)
    {
        if (cellX >= cx[i] - wx && cellX <= cx[i] + wx && cellZ >= cz[i] - wz && cellZ <= cz[i] + wz)
        {
            return 1;
        }
    }
    return 0;
}

/* A boss's intro is this machine's own; the fight is shared once the flag
 * the intro leaves is set here. Not a boss: always done. */
static int Npc_BossIntroDone(int charaId)
{
    switch (charaId)
    {
        case Chara_SplitHead:    return Savegame_EventFlagGet(EventFlag_130) != 0;
        case Chara_Floatstinger: return Savegame_EventFlagGet(EventFlag_349) != 0;
        case Chara_Twinfeeler:   return Savegame_EventFlagGet(EventFlag_324) != 0;
        case Chara_AirScreamer:  return Savegame_EventFlagGet(EventFlag_M0S01_AirScreamerIntroCutsceneStarted) != 0;
        default:                 return 1;
    }
}

/* Each player now spawns the monsters around itself (the file header), so
 * a partner's ring no longer spawns on the host. Kept for the call site. */
int Pc_NetNpc_PartnerSpawnOk(s32 x, s32 z, int cond)
{
    s32 px[SHSESSION_MAX_MEMBERS], pz[SHSESSION_MAX_MEMBERS];
    int i, n;
    if (1) return 0;
    n = Npc_Partners(px, pz, NULL, NULL, SHSESSION_MAX_MEMBERS);
    const long long ring = Pc_LongViewActive() ? Q12(30.0f) : Q12(22.0f);
    /* Out of the partner's sight: past the fog's edge, or past the ring's
     * near side when the fog is thinned. */
    const long long near = Pc_LongViewActive() ? Q12(12.0f) : Q12(20.0f);
    for (i = 0; i < n; i++)
    {
        long long dx = (long long)px[i] - x, dz = (long long)pz[i] - z, d2 = dx * dx + dz * dz;
        if (d2 <= ring * ring && (!cond || d2 > near * near))
        {
            /* Only onto ground the host actually has: the chunk may still
             * be on its way in. */
            s_CollisionSurface surf;
            Collision_SurfaceGet(&surf, x, z);
            return surf.groundHeight != Q12(8.0f);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Host: what each tracked monster looks like                          */
/* ------------------------------------------------------------------ */

static u8  s_tracked[NPC_COUNT_MAX];   /* spawned by the table loop on the host */
static u8  s_trackChara[NPC_COUNT_MAX];
static u8  s_scaled[NPC_COUNT_MAX]; /* co-op health bonus given */
static u8  s_gen[NPC_COUNT_MAX];
static unsigned int s_claimMs[NPC_COUNT_MAX];  /* when this copy came to be (inherited on a takeover) */
static q19_12       s_restoreHp[NPC_COUNT_MAX]; /* taken over: its health, once its init has run */
static struct { s32 k0, k1, a; } s_pose[NPC_COUNT_MAX];
static unsigned long long s_target[NPC_COUNT_MAX];   /* 0 = the host itself */
static struct { unsigned long long peer; u16 seq; int ok; } s_hitSeen[SHSESSION_MAX_MEMBERS];

GsCOORDINATE2* g_PcNetNpcCapBones = NULL;
static int     s_capSlot          = -1;

void Pc_NetNpc_OnSpawn(int slot)
{
    if (slot < 0 || slot >= NPC_COUNT_MAX) return;
    s_tracked[slot]    = 1;
    s_trackChara[slot] = (u8)g_SysWork.npcs[slot].model.charaId;
    s_scaled[slot]     = 0;
    s_gen[slot]++;
    s_pose[slot].k0 = s_pose[slot].k1 = s_pose[slot].a = 0;
    s_claimMs[slot]   = ShNetPlat_Millis();
    s_restoreHp[slot] = 0;
}

/* ---- Host: monsters go after guests too ----
 * Every monster's AI is written against g_SysWork.playerWork (about 300
 * references across the monster files), so rather than teach each one about
 * other players, the AI is handed a different player: while a monster whose
 * nearest player is a guest updates, playerWork holds a PROXY standing where
 * that guest is drawn, and what the AI does to the proxy (damage, knockback,
 * the attack it landed) is lifted off afterwards and sent to the guest. The
 * proxy is rebuilt from the host's own playerWork every time, so a grab or a
 * state change the AI made to it never lingers. */
static s_PlayerWork       s_savedWork;
static u8                 s_savedDisableDamage;
static u16                s_savedGroupFlags[CHARA_GROUP_COUNT];
static s8                 s_savedNpcIdxs[CHARA_GROUP_COUNT];
static int                s_swapSlot = -1;
static unsigned long long s_swapTo;
static s8                 s_swapAtkIn;               /* the proxy's attack id going in */
int                       g_PcNetNpcSwapActive = 0;  /* sh_net_game.c: not our own sound */

/* What the monsters hold against ONE player, kept per guest so a grab can
 * last longer than a frame: the shared latches in charaGroupFlags[3] (a
 * monster has committed to / is holding the player), which monster is
 * holding them, and the grab we told them about but their pose has not
 * confirmed yet (a grabber lets go the moment it reads no attack id). */
typedef struct
{
    unsigned long long id;
    u16                groupFlags[CHARA_GROUP_COUNT];
    int                grabSlot;      /* -1 none */
    int                pendAtk;       /* -1 none */
    unsigned int       pendMs;
    unsigned int       freeSinceMs;   /* last time their pose showed no grab */
} GuestWork;
static GuestWork  s_guest[SHSESSION_MAX_MEMBERS];
static GuestWork* s_swapGuest;

static GuestWork* Npc_GuestWork(unsigned long long id)
{
    int i, free = -1;
    for (i = 0; i < SHSESSION_MAX_MEMBERS; i++)
    {
        if (s_guest[i].id == id) return &s_guest[i];
        if (s_guest[i].id == 0 && free < 0) free = i;
    }
    if (free < 0) free = 0;
    memset(&s_guest[free], 0, sizeof(s_guest[free]));
    s_guest[free].id       = id;
    s_guest[free].grabSlot = -1;
    s_guest[free].pendAtk  = -1;
    return &s_guest[free];
}

static int Npc_IsGrabAtk(int atk)
{
    return atk == 45 || atk == 47 || atk == 49 || atk == 54 || atk == 56 || atk == 66;
}

/* The player states a monster is holding the player in (player_control.c's
 * "grab states", floor included). */
static int Npc_IsGrabState(int st)
{
    return (st >= PlayerState_EnemyGrabTorsoFront && st <= PlayerState_EnemyGrabLegsBack) ||
           st == PlayerState_EnemyGrabNeckFront || st == PlayerState_EnemyGrabNeckBack ||
           (st >= PlayerState_EnemyGrabPinnedFrontStart && st <= PlayerState_EnemyGrabPinnedBack) ||
           st == PlayerState_OnFloorFront || st == PlayerState_OnFloorBehind;
}

static void Npc_PickTarget(int slot)
{
    const s_SubCharacter* npc  = &g_SysWork.npcs[slot];
    const unsigned int    now  = ShNetPlat_Millis();
    unsigned long long    best = 0, cur = s_target[slot];
    long long             bestD, curD = -1;
    int                   i, n;

    {
        long long dx = (long long)g_SysWork.playerWork.player.position.vx - npc->position.vx;
        long long dz = (long long)g_SysWork.playerWork.player.position.vz - npc->position.vz;
        bestD = (g_SysWork.playerWork.player.health > 0) ? dx * dx + dz * dz : (1LL << 52);
        if (cur == 0) curD = bestD;
    }
    n = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        ShSessionPoseNow       pn;
        long long              dx, dz, d;
        if (!m || m->steamId == ShSession_SelfId() || m->poseMs == 0 ||
            m->mapIdx != (int)g_SavegamePtr->mapIdx || (int)(now - m->poseMs) > 1000 ||
            !(m->flags & SHNET_PF_ALIVE) || !ShSession_MemberPoseNow(i, &pn))
        {
            continue;
        }
        /* Not a partner in a room of the map we have not loaded: a wall
         * away is a world away. */
        {
            s_CollisionSurface surf;
            Collision_SurfaceGet(&surf, pn.x, pn.z);
            if (surf.groundHeight == Q12(8.0f)) continue;
        }
        dx = (long long)pn.x - npc->position.vx;
        dz = (long long)pn.z - npc->position.vz;
        d  = dx * dx + dz * dz;
        if (m->steamId == cur) curD = d;
        if (d < bestD) { bestD = d; best = m->steamId; }
    }
    /* Stay on the current target unless someone is clearly closer (squared:
     * 0.49 is 70% of the distance), so a monster between two players does
     * not flicker between them every frame. */
    if (curD >= 0 && !(bestD * 100 < curD * 49))
    {
        return;
    }
    s_target[slot] = best;
}

static int Npc_SwapIn(int slot)
{
    int i, n;
    if (!Npc_Coop())
    {
        s_target[slot] = 0;
        return 0;
    }
    Npc_PickTarget(slot);
    if (s_target[slot] == 0)
    {
        return 0;
    }
    n = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        ShSessionPoseNow       pn;
        s_SubCharacter*        px = &g_SysWork.playerWork.player;
        if (!m || m->steamId != s_target[slot] || !ShSession_MemberPoseNow(i, &pn))
        {
            continue;
        }
        s_savedWork          = g_SysWork.playerWork;
        s_savedDisableDamage = g_Player_DisableDamage;
        memcpy(s_savedGroupFlags, g_SysWork.charaGroupFlags, sizeof(s_savedGroupFlags));
        memcpy(s_savedNpcIdxs, g_SysWork.npcIdxs, sizeof(s_savedNpcIdxs));
        g_Player_DisableDamage = 0;
        px->position.vx    = pn.x;
        px->position.vy    = pn.y;
        px->position.vz    = pn.z;
        px->rotation.vy    = pn.rotY;
        px->health         = Q12(100.0f);
        px->damage.amount      = 0;
        px->damage.position.vx = 0;
        px->damage.position.vy = 0;
        px->damage.position.vz = 0;
        px->attackReceived = NO_VALUE;
        px->field_40       = NO_VALUE;
        px->collision.shapeOffsets.box.vx      = 0;
        px->collision.shapeOffsets.box.vz      = 0;
        px->collision.shapeOffsets.cylinder.vx = 0;
        px->collision.shapeOffsets.cylinder.vz = 0;
        g_SysWork.playerWork.extra.state = PlayerState_None;
        g_SysWork.npcIdxs[0] = g_SysWork.npcIdxs[1] = NO_VALUE;

        /* The guest's side of a grab, as their last pose reports it: the
         * state they are in, the attack id they are still reacting to (a
         * grabber lets go when it reads none; Romper, the Grey Child and the
         * nurse all do) and whether they are in a reaction at all. */
        {
            const unsigned int now = ShNetPlat_Millis();
            GuestWork*         gw  = Npc_GuestWork(m->steamId);
            int                st  = pn.pstate;
            int                atk = (pn.atkRecv == 0xFF) ? NO_VALUE : pn.atkRecv;

            if (gw->pendAtk >= 0)
            {
                /* Our grab is on its way to them; hold the monster on it
                 * until their pose carries it, or long enough that it never
                 * will (refused by their map, or lost). */
                if (atk == gw->pendAtk || (int)(now - gw->pendMs) > 1500) gw->pendAtk = -1;
                else                                                        atk = gw->pendAtk;
            }
            if (atk != NO_VALUE && (atk < 40 || atk >= 70)) atk = NO_VALUE;
            if (st < 0 || st > 60) st = PlayerState_None;
            px->attackReceived               = (s8)atk;
            g_SysWork.playerWork.extra.state = st;
            if (pn.cflags & CharaFlag_Unk4) px->flags |= CharaFlag_Unk4;
            else                            px->flags &= ~CharaFlag_Unk4;
            if (!(m->flags & SHNET_PF_ALIVE)) px->health = 0;

            if (Npc_IsGrabState(st) || gw->pendAtk >= 0)
            {
                if (gw->grabSlot >= 0 && gw->grabSlot < NPC_COUNT_MAX && s_tracked[gw->grabSlot])
                {
                    g_SysWork.npcIdxs[0] = g_SysWork.npcIdxs[1] = (s8)gw->grabSlot;
                    px->field_40 = (s8)gw->grabSlot;
                }
            }
            else
            {
                gw->grabSlot = -1;
                if (gw->freeSinceMs == 0) gw->freeSinceMs = now;
                /* A commit latch no monster cleared (its target moved on
                 * mid-attack): nothing has held this guest for a while, so
                 * nothing is. */
                if ((int)(now - gw->freeSinceMs) > 3000)
                {
                    gw->groupFlags[3] &= (u16)~(CharaGroupFlag_0 | CharaGroupFlag_1);
                }
            }
            if (Npc_IsGrabState(st) || gw->pendAtk >= 0) gw->freeSinceMs = 0;
            memcpy(g_SysWork.charaGroupFlags, gw->groupFlags, sizeof(gw->groupFlags));
            s_swapGuest = gw;
            s_swapAtkIn = px->attackReceived;
        }
        s_swapSlot           = slot;
        s_swapTo             = s_target[slot];
        g_PcNetNpcSwapActive = 1;
        return 1;
    }
    s_target[slot] = 0;
    return 0;
}

static u16 s_atkSeq;

static void Npc_SwapOut(void)
{
    const s_SubCharacter* px = &g_SysWork.playerWork.player;
    if (s_swapSlot < 0)
    {
        return;
    }
    /* Damage, or a new attack id (a grab lands with little or no damage of
     * its own; the drain while held comes with the id still set). */
    if (px->damage.amount > 0 || px->attackReceived != s_swapAtkIn)
    {
        shn_u8 b[24];
        int    o = 0, r;
        int    atk = (px->attackReceived >= 40 && px->attackReceived < 70) ? px->attackReceived : 43;
        ShnPutU8(b, &o, SHNET_NPC_ATK);
        ShnPutU8(b, &o, (shn_u8)g_SysWork.npcs[s_swapSlot].field_40);
        ShnPutU8(b, &o, (shn_u8)atk);
        ShnPutU16(b, &o, ++s_atkSeq);
        ShnPutS32(b, &o, px->damage.amount);
        ShnPutS32(b, &o, px->damage.position.vx);
        ShnPutS32(b, &o, px->damage.position.vy);
        ShnPutS32(b, &o, px->damage.position.vz);
        for (r = 0; r < 2; r++)
        {
            ShSession_SendGame(SHNET_MSG_S_NPC, b, o, s_swapTo, 1);
        }
        if (s_swapGuest != NULL && Npc_IsGrabAtk(atk) && px->attackReceived != s_swapAtkIn)
        {
            static int s_logged;
            s_swapGuest->grabSlot = s_swapSlot;
            s_swapGuest->pendAtk  = atk;
            s_swapGuest->pendMs   = ShNetPlat_Millis();
            if (s_logged < 8)
            {
                s_logged++;
                SH_DBG("[NETNPC] host: row %d (chara %d) grabbed a partner (attack %d)",
                       (int)g_SysWork.npcs[s_swapSlot].field_40, (int)g_SysWork.npcs[s_swapSlot].model.charaId, atk);
            }
        }
    }
    /* The latches the AI set against this guest stay with the guest. */
    if (s_swapGuest != NULL)
    {
        memcpy(s_swapGuest->groupFlags, g_SysWork.charaGroupFlags, sizeof(s_swapGuest->groupFlags));
        s_swapGuest = NULL;
    }
    g_SysWork.playerWork   = s_savedWork;
    g_Player_DisableDamage = s_savedDisableDamage;
    memcpy(g_SysWork.charaGroupFlags, s_savedGroupFlags, sizeof(s_savedGroupFlags));
    memcpy(g_SysWork.npcIdxs, s_savedNpcIdxs, sizeof(s_savedNpcIdxs));
    g_PcNetNpcSwapActive = 0;
    s_swapSlot           = -1;
}

void Pc_NetNpc_BeginUpdate(int slot, GsCOORDINATE2* bones)
{
    if (slot >= 0 && slot < NPC_COUNT_MAX && s_tracked[slot] &&
        g_SysWork.npcs[slot].model.charaId == (e_CharaId)s_trackChara[slot] &&
        Npc_Replicable(&g_SysWork.npcs[slot]))
    {
        s_capSlot          = slot;
        g_PcNetNpcCapBones = bones;
        Npc_SwapIn(slot);
    }
}

void Pc_NetNpc_EndUpdate(void)
{
    Npc_SwapOut();
    s_capSlot          = -1;
    g_PcNetNpcCapBones = NULL;
}

void Pc_NetNpc_CapturePose(s32 k0, s32 k1, s32 alpha)
{
    if (s_capSlot >= 0)
    {
        s_pose[s_capSlot].k0 = k0;
        s_pose[s_capSlot].k1 = k1;
        s_pose[s_capSlot].a  = alpha;
    }
}

/* Sounds a tracked monster made this frame, to ride the next snapshots. */
static struct { unsigned int ms; u16 sfx; u8 row, vol, kind, seq; } s_hsfx[16];
static int s_hsfxN;
static u8  s_hsfxSeq;

void Pc_NetNpc_Sfx(const void* pos, int sfxId, int vol, int pitched)
{
    const u8* base = (const u8*)&g_SysWork.npcs[0].position;
    ptrdiff_t off  = (const u8*)pos - base;
    int       slot;

    if (off < 0 || off % (ptrdiff_t)sizeof(s_SubCharacter) != 0 || !Npc_Coop())
    {
        return;
    }
    slot = (int)(off / (ptrdiff_t)sizeof(s_SubCharacter));
    if (slot >= NPC_COUNT_MAX || !s_tracked[slot] || !Npc_Replicable(&g_SysWork.npcs[slot]))
    {
        return;
    }
    if (s_hsfxN == (int)(sizeof(s_hsfx) / sizeof(s_hsfx[0])))
    {
        memmove(&s_hsfx[0], &s_hsfx[1], sizeof(s_hsfx[0]) * (size_t)(s_hsfxN - 1));
        s_hsfxN--;
    }
    s_hsfx[s_hsfxN].ms   = ShNetPlat_Millis();
    s_hsfx[s_hsfxN].sfx  = (u16)sfxId;
    s_hsfx[s_hsfxN].row  = (u8)g_SysWork.npcs[slot].field_40;
    s_hsfx[s_hsfxN].vol  = (u8)(vol < 0 ? 0 : vol > 255 ? 255 : vol);
    s_hsfx[s_hsfxN].kind = (u8)(pitched ? 1 : 0);
    s_hsfx[s_hsfxN].seq  = ++s_hsfxSeq;
    s_hsfxN++;
}

static void Npc_PutEntry(shn_u8* b, int* o, int slot)
{
    const s_SubCharacter* n = &g_SysWork.npcs[slot];
    const int             start = *o;
    ShnPutU8(b, o, (shn_u8)n->field_40);
    ShnPutU8(b, o, s_gen[slot]);
    ShnPutU8(b, o, (shn_u8)n->model.charaId);
    ShnPutU8(b, o, (shn_u8)n->model.paletteIdx);
    ShnPutS32(b, o, n->position.vx);
    ShnPutS32(b, o, n->position.vy);
    ShnPutS32(b, o, n->position.vz);
    ShnPutS16(b, o, n->rotation.vx);
    ShnPutS16(b, o, n->rotation.vy);
    ShnPutS16(b, o, n->rotation.vz);
    ShnPutU16(b, o, (shn_u16)s_pose[slot].k0);
    ShnPutU16(b, o, (shn_u16)s_pose[slot].k1);
    ShnPutU16(b, o, (shn_u16)s_pose[slot].a);
    ShnPutS32(b, o, n->health);
    ShnPutS16(b, o, n->flags);
    ShnPutU16(b, o, n->model.anim.flags);
    ShnPutS16(b, o, n->timer_C6);
    memcpy(b + *o, &n->collision, 24);  /* box, cylinder, shape offsets: plain s16s */
    *o += 24;
    ShnPutU8(b, o, (shn_u8)n->collision.state);
    ShnPutU8(b, o, n->collision.field_E0);
    ShnPutU16(b, o, n->deathTimer);
    ShnPutU8(b, o, (shn_u8)slot); /* a boss's map script reads its slot (npcs[0]) */
    ShnPutU32(b, o, ShNetPlat_Millis() - s_claimMs[slot]); /* age: the oldest copy of a row wins */
    if (*o - start != NPC_ENTRY)
    {
        static int s_said;
        if (!s_said) { s_said = 1; SH_WARN("[NETNPC] snapshot entry is %d bytes, expected %d", *o - start, NPC_ENTRY); }
    }
}

/* The map our last snapshot was for: a map load has already moved the save on
 * by the time Pc_NetNpc_Reset lets that map's monsters go. */
static int s_ownMap = -1;

static void Npc_OwnerSend(void)
{
    static unsigned int s_lastMs;
    static shn_u16      s_seq;
    const unsigned int  now = ShNetPlat_Millis();
    int                 slots[NPC_COUNT_MAX];
    int                 n = 0, k, sent = 0;

    if (now - s_lastMs < NPC_SNAP_MS)
    {
        return;
    }
    s_lastMs = now;

    for (k = 0; k < NPC_COUNT_MAX; k++)
    {
        const s_SubCharacter* npc = &g_SysWork.npcs[k];
        if (!s_tracked[k])
        {
            continue;
        }
        /* A scripted spawn reusing the slot is not ours any more. */
        if (npc->model.charaId != (e_CharaId)s_trackChara[k] || !Npc_Replicable(npc))
        {
            s_tracked[k] = 0;
            continue;
        }
        slots[n++] = k;
    }

    /* Nothing of ours, nothing to say: a partner's puppet of a row that is
     * gone from here is released (or taken over) when the snapshots stop. */
    if (n == 0)
    {
        return;
    }
    do
    {
        shn_u8 b[SHNET_MAX_PAYLOAD - SHNET_HDR_SIZE];
        int    o = 0, cnt = n - sent, i, ns = 0;
        if (cnt > NPC_PER_DGRAM) cnt = NPC_PER_DGRAM;
        ShnPutU8(b, &o, SHNET_NPC_SNAP);
        ShnPutU32(b, &o, now);
        ShnPutU8(b, &o, (shn_u8)g_SavegamePtr->mapIdx);
        s_ownMap = g_SavegamePtr->mapIdx;
        ShnPutU8(b, &o, (shn_u8)cnt);
        ShnPutU16(b, &o, ++s_seq);
        ShnPutU32(b, &o, (shn_u32)g_SavegamePtr->ovlEnemyStates[g_SavegamePtr->mapIdx]);
        for (i = 0; i < NPC_SFX_MAX && i < s_hsfxN; i++)
        {
            if (now - s_hsfx[s_hsfxN - 1 - i].ms > NPC_SFX_RESEND) break;
            ns++;
        }
        if (sent > 0) ns = 0; /* sounds ride the first datagram only */
        ShnPutU8(b, &o, (shn_u8)ns);
        for (i = 0; i < cnt; i++)
        {
            Npc_PutEntry(b, &o, slots[sent + i]);
        }
        for (i = ns - 1; i >= 0; i--) /* oldest first */
        {
            int e = s_hsfxN - 1 - i;
            ShnPutU8(b, &o, s_hsfx[e].row);
            ShnPutU8(b, &o, s_hsfx[e].seq);
            ShnPutU16(b, &o, s_hsfx[e].sfx);
            ShnPutU8(b, &o, s_hsfx[e].vol);
            ShnPutU8(b, &o, s_hsfx[e].kind);
            ShnPutU8(b, &o, (shn_u8)((now - s_hsfx[e].ms) / 4u));
        }
        if (!ShSession_SendGame(SHNET_MSG_S_NPC, b, o, 0, 0))
        {
            static int s_dropSaid;
            if (!s_dropSaid) { s_dropSaid = 1; SH_WARN("[NETNPC] snapshot queue full; dropping"); }
        }
        /* A few lines per session, so a log shows whether monsters are
         * being shared at all. */
        {
            static int s_logged, s_lastN = -1;
            if (n != s_lastN && s_logged < 12)
            {
                s_logged++;
                s_lastN = n;
                SH_DBG("[NETNPC] sharing %d monster(s) of ours on map %d", n, (int)g_SavegamePtr->mapIdx);
            }
        }
        sent += cnt;
    } while (sent < n);
}

/* Host: a guest hit one of our monsters. */

static void Npc_HostApplyHit(unsigned long long from, const shn_u8* p, int len)
{
    int     o = 0, k, row, gen, i, slot = -1;
    u16     seq;
    s32     amount, kbx, kby, kbz;
    s8      atk;

    if (len < 22) return;
    row    = ShnGetU8(p, &o);
    gen    = ShnGetU8(p, &o);
    seq    = ShnGetU16(p, &o);
    amount = ShnGetS32(p, &o);
    kbx    = ShnGetS32(p, &o);
    kby    = ShnGetS32(p, &o);
    kbz    = ShnGetS32(p, &o);
    atk    = (s8)ShnGetU8(p, &o);

    /* Each hit is sent twice (the relay has no reliable channel). */
    for (i = 0; i < SHSESSION_MAX_MEMBERS && s_hitSeen[i].ok && s_hitSeen[i].peer != from; i++) {}
    if (i == SHSESSION_MAX_MEMBERS) i = 0;
    if (s_hitSeen[i].ok && s_hitSeen[i].peer == from && (s16)(seq - s_hitSeen[i].seq) <= 0) return;
    s_hitSeen[i].ok   = 1;
    s_hitSeen[i].peer = from;
    s_hitSeen[i].seq  = seq;

    /* A weapon hit is at most a stomp on a downed monster (x4 unflagged, see
     * func_8008B714); knockback is a stagger, not a teleport. Player weapon
     * attacks only (0..69). */
    if (amount <= 0 || amount > Q12(5000.0f) || atk < 0 || atk >= 70) return;
    if (kbx > Q12(2.0f) || kbx < -Q12(2.0f) || kby > Q12(2.0f) || kby < -Q12(2.0f) ||
        kbz > Q12(2.0f) || kbz < -Q12(2.0f)) return;

    for (k = 0; k < NPC_COUNT_MAX; k++)
    {
        if (s_tracked[k] && g_SysWork.npcs[k].field_40 == row && s_gen[k] == gen &&
            Npc_Replicable(&g_SysWork.npcs[k]))
        {
            slot = k;
            break;
        }
    }
    if (slot < 0) return;
    {
        static int      s_logged;
        s_SubCharacter* n = &g_SysWork.npcs[slot];
        if (s_logged < 12)
        {
            s_logged++;
            SH_DBG("[NETNPC] host: a partner hit row %d (chara %d) with attack %d for %d.%02d",
                   row, (int)n->model.charaId, atk, amount >> 12, ((amount & 0xFFF) * 100) >> 12);
        }
        n->damage.amount      += amount;
        n->damage.position.vx += kbx;
        n->damage.position.vy += kby;
        n->damage.position.vz += kbz;
        n->attackReceived      = atk;
    }
}

/* ------------------------------------------------------------------ */
/* Guest: puppets                                                      */
/* ------------------------------------------------------------------ */

typedef struct
{
    s32 x, y, z;
    s16 rx, ry, rz;
    u16 k0, k1, a;
    s32 health;
    s16 flags;
    u16 animFlags;
    s16 timer;
    u8  col[24];
    u8  colState, colE0;
    u16 deathTimer;
} NpcSample;

typedef struct
{
    int          used;
    int          slot;
    u8           gen;
    u8           charaId;
    u8           palette;
    NpcSample    prev, cur;
    unsigned int prevMs, curMs;
    unsigned int seenMs;
    unsigned long long owner;
    unsigned int age, ageAtMs; /* the owner's copy's age, and when we heard it */
} Puppet;

/* Rows a partner is sharing on our map: theirs, so we do not spawn them. */
static struct { unsigned long long owner; unsigned int ms; int map; } s_remote[NPC_ROWS];

/* Per sender: its sound and attack sequence numbers. */
static struct { unsigned long long id; u8 sfx; int sfxOk; u16 atk; int atkOk; } s_peerSeq[SHSESSION_MAX_MEMBERS];

static int Npc_PeerSeq(unsigned long long id)
{
    int i, free = -1;
    for (i = 0; i < SHSESSION_MAX_MEMBERS; i++)
    {
        if (s_peerSeq[i].id == id) return i;
        if (s_peerSeq[i].id == 0 && free < 0) free = i;
    }
    if (free < 0) free = 0;
    memset(&s_peerSeq[free], 0, sizeof(s_peerSeq[free]));
    s_peerSeq[free].id = id;
    return free;
}

static Puppet s_pup[NPC_ROWS];
static u8     s_pupGated[NPC_ROWS]; /* the host's boss we are not showing yet */
static s8     s_slotRow[NPC_COUNT_MAX];
static int    s_pupInit;
static u16    s_hitSeq;

static void Npc_PupInit(void)
{
    int k;
    if (s_pupInit) return;
    s_pupInit = 1;
    for (k = 0; k < NPC_COUNT_MAX; k++) s_slotRow[k] = -1;
}

int Pc_NetNpc_IsPuppet(int slot)
{
    int row;
    if (!s_pupInit || slot < 0 || slot >= NPC_COUNT_MAX || (row = s_slotRow[slot]) < 0) return 0;
    /* The slot must still be the puppet we made, not something that reused
     * it after a wipe we did not see. */
    return s_pup[row].used && s_pup[row].slot == slot &&
           g_SysWork.npcs[slot].model.charaId == (e_CharaId)s_pup[row].charaId &&
           g_SysWork.npcs[slot].field_40 == row && HAS_FLAG(&g_SysWork.npcFlags, slot);
}

/* A room or map load wipes g_SysWork.npcs (GameBoot_NpcClear); every slot
 * reference here goes with it, and so do the message counters, since the
 * other side may have restarted too. */
void Pc_NetNpc_Reset(void)
{
    int k;
    {
        /* Say which monsters we let go, before the slots are wiped. Silent,
         * the partner's puppets stood frozen through our fade and load until
         * NPC_GONE_MS ran out, which is the second-long stop a partner saw
         * when we walked into their room. */
        shn_u32 mask = 0;
        for (k = 0; k < NPC_COUNT_MAX; k++)
        {
            const s_SubCharacter* npc = &g_SysWork.npcs[k];
            if (s_tracked[k] && npc->model.charaId == (e_CharaId)s_trackChara[k] && npc->health > 0 &&
                npc->field_40 >= 0 && npc->field_40 < NPC_ROWS)
            {
                mask |= 1u << npc->field_40;
            }
        }
        if (mask != 0 && s_ownMap >= 0 && g_PcCoopGame && ShSession_Active() && ShSession_MemberCount() >= 2)
        {
            shn_u8 b[8];
            int    o = 0;
            ShnPutU8(b, &o, SHNET_NPC_RELEASE);
            ShnPutU8(b, &o, (shn_u8)s_ownMap);
            ShnPutU32(b, &o, mask);
            ShSession_SendGame(SHNET_MSG_S_NPC, b, o, 0, 1);
            SH_DBG("[NETNPC] letting go of rows 0x%08x on map %d", (unsigned)mask, s_ownMap);
        }
        s_ownMap = -1;
    }
    for (k = 0; k < NPC_COUNT_MAX; k++)
    {
        s_slotRow[k] = -1;
        s_tracked[k] = 0;
        s_target[k]  = 0;
    }
    memset(s_pup, 0, sizeof(s_pup));
    memset(s_pupGated, 0, sizeof(s_pupGated));
    memset(s_guest, 0, sizeof(s_guest));
    s_swapGuest = NULL;
    memset(s_hitSeen, 0, sizeof(s_hitSeen));
    s_pupInit    = 1;
    s_hsfxN      = 0;
    memset(s_peerSeq, 0, sizeof(s_peerSeq));
    memset(s_claimMs, 0, sizeof(s_claimMs));
    memset(s_restoreHp, 0, sizeof(s_restoreHp));
    /* s_remote stays: a partner's monsters are still theirs after OUR room
     * load, and the map check retires it when we leave the map. */
}

void Pc_NetNpc_OnFree(int slot)
{
    if (slot >= 0 && slot < NPC_COUNT_MAX)
    {
        s_tracked[slot] = 0;
        s_target[slot]  = 0;
    }
}

static void Npc_PupFree(int row)
{
    Puppet* p = &s_pup[row];
    if (!p->used) return;
    {
        static int s_logged;
        if (s_logged < 12)
        {
            s_logged++;
            SH_DBG("[NETNPC] guest: puppet row %d released (%s)", row,
                   (unsigned)(ShNetPlat_Millis() - p->seenMs) > NPC_GONE_MS ? "gone from snapshots" : "replaced or reset");
        }
    }
    if (p->slot >= 0 && p->slot < NPC_COUNT_MAX && s_slotRow[p->slot] == row)
    {
        s_SubCharacter* n = &g_SysWork.npcs[p->slot];
        if (n->model.charaId == (e_CharaId)p->charaId)
        {
            n->model.charaId = Chara_None;
            SysWork_NpcFlagClear(p->slot);
        }
        s_slotRow[p->slot] = -1;
    }
    CLEAR_FLAG(g_SysWork.field_228C, row);
    p->used = 0;
}

static int Npc_PupAlloc(int row, int charaId, int palette, int gen, int wantSlot)
{
    int k, slot = -1;

    if ((s8)g_CharaAnimDataIdxs[charaId] == (s8)0xFF)
    {
        return 0; /* model not resident here yet; next snapshot */
    }
    /* Our own copy of this row (spawned while the host was away) gives way --
     * a table spawn of the same monster only, and never one holding us. */
    for (k = 0; k < NPC_COUNT_MAX; k++)
    {
        extern u8       g_PcNpcDebugSpawned[NPC_COUNT_MAX];
        s_SubCharacter* n = &g_SysWork.npcs[k];
        int             g;
        if (s_slotRow[k] >= 0 || !Npc_Replicable(n) || n->field_40 != row || n->model.charaId != (e_CharaId)charaId ||
            !HAS_FLAG(&g_SysWork.npcFlags, k) || g_PcNpcDebugSpawned[k])
        {
            continue;
        }
        for (g = 0; g < CHARA_GROUP_COUNT; g++)
        {
            if (g_SysWork.npcIdxs[g] == k) return 0;
        }
        n->model.charaId = Chara_None;
        SysWork_NpcFlagClear(k);
    }
    /* The host's slot when it is free here: a boss's map script reads
     * npcs[0] (Split Head's BGM, the intro helpers), so the puppet must sit
     * where the script looks. */
    if (wantSlot >= 0 && wantSlot < NPC_COUNT_MAX && !HAS_FLAG(&g_SysWork.npcFlags, wantSlot) &&
        g_SysWork.npcs[wantSlot].model.charaId == Chara_None)
    {
        slot = wantSlot;
    }
    for (k = 0; slot < 0 && k < NPC_COUNT_MAX; k++)
    {
        if (!HAS_FLAG(&g_SysWork.npcFlags, k) && g_SysWork.npcs[k].model.charaId == Chara_None)
        {
            slot = k;
        }
    }
    if (slot < 0) return 0;

    memset(&g_SysWork.npcs[slot], 0, sizeof(s_SubCharacter));
    {
        extern u8 g_PcNpcDebugSpawned[NPC_COUNT_MAX];
        g_PcNpcDebugSpawned[slot] = 1; /* never writes this row's kill bit here */
    }
    g_SysWork.npcs[slot].model.charaId    = (e_CharaId)charaId;
    g_SysWork.npcs[slot].model.paletteIdx = (u8)palette;
    g_SysWork.npcs[slot].field_40         = (s8)row;
    g_SysWork.npcs[slot].attackReceived   = NO_VALUE;
    g_SysWork.npcs[slot].model.anim.flags = AnimFlag_Visible | AnimFlag_Unlocked;
    SET_FLAG(&g_SysWork.npcFlags, slot);
    SET_FLAG(g_SysWork.field_228C, row);
    s_slotRow[slot]    = (s8)row;
    {
        static int s_logged;
        if (s_logged < 12)
        {
            s_logged++;
            SH_DBG("[NETNPC] guest: puppet for the host's row %d (chara %d) in slot %d", row, charaId, slot);
        }
    }
    s_pup[row].used    = 1;
    s_pup[row].slot    = slot;
    s_pup[row].gen     = (u8)gen;
    s_pup[row].charaId = (u8)charaId;
    s_pup[row].palette = (u8)palette;
    return 1;
}

/* Which copy of a row stays: theirs (1) or ours (0). The host keeps a boss;
 * otherwise the copy alive longest, and on a tie the lower player id. */
static int Npc_TheirsWins(unsigned long long from, unsigned int theirAge, int mySlot, int charaId)
{
    const unsigned int myAge = ShNetPlat_Millis() - s_claimMs[mySlot];
    if (Npc_IsBoss(charaId))
    {
        return from == ShSession_HostId();
    }
    if (theirAge > myAge + NPC_TIE_MS) return 1;
    if (myAge > theirAge + NPC_TIE_MS) return 0;
    return from < ShSession_SelfId();
}

/* The ages above are compared one network delay late, each way. Two copies
 * that started about NPC_TIE_MS apart can therefore both look like the one to
 * keep, and everyone else then hears two monsters for one row. A partner who
 * is still sharing a row of ours after NPC_DUP_MS has decided to keep it, so
 * this settles it on something both sides see the same. */
static struct { unsigned long long from; unsigned int firstMs, lastMs; int row; } s_dup[NPC_COUNT_MAX];

static int Npc_DupGivesWay(unsigned long long from, int mySlot, int row, int charaId, unsigned int now)
{
    if (s_dup[mySlot].from != from || s_dup[mySlot].row != row || now - s_dup[mySlot].lastMs > 300u)
    {
        /* With several partners sharing it, the lowest id is the one to time. */
        if (s_dup[mySlot].row == row && s_dup[mySlot].from < from && now - s_dup[mySlot].lastMs <= 300u) return 0;
        s_dup[mySlot].from    = from;
        s_dup[mySlot].row     = row;
        s_dup[mySlot].firstMs = now;
    }
    s_dup[mySlot].lastMs = now;
    if (now - s_dup[mySlot].firstMs < NPC_DUP_MS) return 0;
    if (Npc_IsBoss(charaId) && ShSession_IsHost()) return 0;
    return from < ShSession_SelfId();
}

static void Npc_SnapIn(unsigned long long from, const shn_u8* p, int len)
{
    const unsigned int now = ShNetPlat_Millis();
    int                o = 0, i, cnt, ns, map, ps;
    shn_u32            states;

    if (len < NPC_SNAP_HDR) return;
    (void)ShnGetU32(p, &o);
    map    = ShnGetU8(p, &o);
    cnt    = ShnGetU8(p, &o);
    (void)ShnGetU16(p, &o);
    states = ShnGetU32(p, &o);
    ns     = ShnGetU8(p, &o);
    if (map != (int)g_SavegamePtr->mapIdx || map >= 45) return;
    if (cnt > NPC_PER_DGRAM || ns > NPC_SFX_MAX) return;
    if (NPC_SNAP_HDR + cnt * NPC_ENTRY + ns * NPC_SFX_ENTRY > len) return;

    /* They killed it: it stays dead here too. */
    g_SavegamePtr->ovlEnemyStates[map] &= (s32)states;

    for (i = 0; i < cnt; i++)
    {
        int       row     = ShnGetU8(p, &o);
        int       gen     = ShnGetU8(p, &o);
        int       charaId = ShnGetU8(p, &o);
        int       palette = ShnGetU8(p, &o);
        int       hostSlot, k, mine = -1;
        unsigned int age;
        NpcSample s;
        Puppet*   pp;

        s.x  = ShnGetS32(p, &o);
        s.y  = ShnGetS32(p, &o);
        s.z  = ShnGetS32(p, &o);
        s.rx = ShnGetS16(p, &o);
        s.ry = ShnGetS16(p, &o);
        s.rz = ShnGetS16(p, &o);
        s.k0 = ShnGetU16(p, &o);
        s.k1 = ShnGetU16(p, &o);
        s.a  = ShnGetU16(p, &o);
        s.health    = ShnGetS32(p, &o);
        s.flags     = ShnGetS16(p, &o);
        s.animFlags = ShnGetU16(p, &o);
        s.timer     = ShnGetS16(p, &o);
        memcpy(s.col, p + o, 24);
        o += 24;
        s.colState   = ShnGetU8(p, &o);
        s.colE0      = ShnGetU8(p, &o);
        s.deathTimer = ShnGetU16(p, &o);
        hostSlot     = ShnGetU8(p, &o);
        age          = ShnGetU32(p, &o);

        /* What a peer can make us do with this: pick a resident model, place
         * it inside the world, pose it from that model's own keyframes. */
        if (row >= NPC_ROWS || charaId <= Chara_None || charaId > Chara_MonsterCybil || charaId == Chara_Padlock ||
            charaId == Chara_MonsterCybil || charaId == Chara_Incubus)
            continue;
        /* A boss shows only once this machine's own intro is over (until
         * then the guest runs its own copy for the intro, and the map script
         * drives slot 0 itself) and never during a cutscene, which may wipe
         * or warp slot 0. Menus leave it alone. */
        s_pupGated[row] = 0;
        if (charaId == Chara_SplitHead || charaId == Chara_Floatstinger || charaId == Chara_Twinfeeler ||
            charaId == Chara_AirScreamer)
        {
            if (!Npc_BossIntroDone(charaId) || (g_SysWork.sysFlags & SysFlag_CutsceneActive))
            {
                s_pupGated[row] = 1;
                if (s_pup[row].used) Npc_PupFree(row);
                continue;
            }
        }
        if (s.x > SHNET_COORD_MAX || s.x < -SHNET_COORD_MAX || s.y > SHNET_COORD_MAX || s.y < -SHNET_COORD_MAX ||
            s.z > SHNET_COORD_MAX || s.z < -SHNET_COORD_MAX)
            continue;
        if (s.a > 4096) s.a = 4096;
        if (s.colState < 0 || s.colState > 15) s.colState = 0;

        s_remote[row].owner = from;
        s_remote[row].ms    = now;
        s_remote[row].map   = map;

        /* Our own copy of this row: one of the two stays. */
        for (k = 0; k < NPC_COUNT_MAX; k++)
        {
            if (s_tracked[k] && g_SysWork.npcs[k].field_40 == row && Npc_Replicable(&g_SysWork.npcs[k]) &&
                HAS_FLAG(&g_SysWork.npcFlags, k))
            {
                mine = k;
                break;
            }
        }
        if (mine >= 0)
        {
            static int s_logged;
            const int  older = Npc_TheirsWins(from, age, mine, charaId);
            if (!older && !Npc_DupGivesWay(from, mine, row, charaId, now))
            {
                continue; /* ours stays; they give way when they hear ours */
            }
            if (s_logged < 40)
            {
                s_logged++;
                SH_DBG("[NETNPC] row %d: %s; ours gives way to %s's", row,
                       older ? "theirs is the one to keep" : "both of us were running it", Cut_NameOfId(from));
            }
            g_SysWork.npcs[mine].model.charaId = Chara_None;
            SysWork_NpcFlagClear(mine);
            CLEAR_FLAG(g_SysWork.field_228C, row);
            s_tracked[mine] = 0;
            s_target[mine]  = 0;
        }

        pp = &s_pup[row];
        /* Two partners sharing one row, until they settle it: stay with the one
         * we show. Following both rebuilt the puppet on every snapshot, which
         * blinked it between two places and split our hits between them. A
         * boss is the host's, so the host's copy takes over at once. */
        if (pp->used && pp->owner != from && now - pp->seenMs < NPC_OWNER_MS &&
            !(Npc_IsBoss(charaId) && from == ShSession_HostId()))
        {
            continue;
        }
        if (pp->used && (pp->charaId != charaId || !Pc_NetNpc_IsPuppet(pp->slot)))
        {
            Npc_PupFree(row);
        }
        if (pp->used && (pp->owner != from || pp->gen != gen))
        {
            /* The same monster from another player, or a fresh one: the body
             * stays and only its source changes. */
            pp->owner   = from;
            pp->gen     = (u8)gen;
            pp->palette = (u8)palette;
            pp->cur     = s;
            pp->curMs   = now;
        }
        if (!pp->used)
        {
            /* Only where we have the ground: a monster in a room of the map
             * we have not loaded would stand in the void. */
            s_CollisionSurface surf;
            Collision_SurfaceGet(&surf, s.x, s.z);
            if (surf.groundHeight == Q12(8.0f)) continue;
            if (!Npc_PupAlloc(row, charaId, palette, gen, hostSlot)) continue;
            pp->owner = from;
            pp->prev = pp->cur = s;
            pp->prevMs = pp->curMs = now;
        }
        else
        {
            pp->prev   = pp->cur;
            pp->prevMs = pp->curMs;
            pp->cur    = s;
            pp->curMs  = now;
        }
        pp->seenMs  = now;
        pp->age     = age;
        pp->ageAtMs = now;
    }

    ps = Npc_PeerSeq(from);
    for (i = 0; i < ns; i++)
    {
        int       row  = ShnGetU8(p, &o);
        int       seq  = ShnGetU8(p, &o);
        int       sfx  = ShnGetU16(p, &o);
        int       vol  = ShnGetU8(p, &o);
        int       kind = ShnGetU8(p, &o);
        int       ahead;
        VECTOR3   at;
        (void)ShnGetU8(p, &o);
        ahead = (int)(u8)(seq - s_peerSeq[ps].sfx);
        if (s_peerSeq[ps].sfxOk && (ahead == 0 || ahead >= 128)) continue;
        s_peerSeq[ps].sfxOk = 1;
        s_peerSeq[ps].sfx   = (u8)seq;
        if (row >= NPC_ROWS || !s_pup[row].used || s_pup[row].owner != from) continue;
        if (sfx <= Sfx_Base || sfx >= Sfx_Base + 420) continue;
        at.vx = g_SysWork.npcs[s_pup[row].slot].position.vx;
        at.vy = g_SysWork.npcs[s_pup[row].slot].position.vy;
        at.vz = g_SysWork.npcs[s_pup[row].slot].position.vz;
        if (kind & 1) func_8005DD44((e_SfxId)sfx, &at, (q23_8)vol, 0);
        else          func_8005DC1C((e_SfxId)sfx, &at, (q23_8)vol, 0);
    }
}

/* Host: a monster is as far away as the NEAREST player, so one chasing a
 * guest is not dropped for being far from the host. Same metric as the
 * despawn test in Game_NpcUpdate. */
u32 Pc_NetNpc_NearestPlayerD2(const s_SubCharacter* npc, u32 d2)
{
    const unsigned int now = ShNetPlat_Millis();
    int                i, n;
    if (!Npc_Coop()) return d2;
    n = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        u32                    d;
        if (!m || m->steamId == ShSession_SelfId() || m->poseMs == 0 ||
            m->mapIdx != (int)g_SavegamePtr->mapIdx || (int)(now - m->poseMs) > 3000)
        {
            continue;
        }
        d = Q12_SQUARE_PRECISE(Q12_TO_Q6(npc->position.vx) - Q12_TO_Q6(m->x)) +
            Q12_SQUARE_PRECISE(Q12_TO_Q6(npc->position.vz) - Q12_TO_Q6(m->z));
        if (d < d2) d2 = d;
    }
    return d2;
}

int Pc_NetNpc_GuestSkipRow(int row, int charaId, s32 spawnX, s32 spawnZ)
{
    int i, n;
    if (!Npc_Coop()) return 0;
    /* A row a partner is running is theirs (or ours as a puppet). */
    if (row >= 0 && row < NPC_ROWS)
    {
        if (s_pup[row].used) return 1;
        if (s_remote[row].ms != 0 && s_remote[row].map == (int)g_SavegamePtr->mapIdx &&
            s_remote[row].owner != ShSession_SelfId() && ShNetPlat_Millis() - s_remote[row].ms < NPC_REMOTE_MS)
        {
            return 1;
        }
    }
    /* A boss stays the host's: a guest spawns its own only for its own
     * intro, or while the host is elsewhere. */
    if (Npc_Role() != PC_NETNPC_GUEST || !Npc_IsBoss(charaId)) return 0;
    if (!Npc_BossIntroDone(charaId)) return 0;
    n = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        if (m && m->steamId == ShSession_HostId() && m->poseMs != 0 &&
            m->mapIdx == (int)g_SavegamePtr->mapIdx)
        {
            /* The host spawns inside our ring as it would its own and keeps
             * collision around us, so every table monster on this map is
             * the host's while the host is here. */
            (void)spawnX; (void)spawnZ;
            return (int)(ShNetPlat_Millis() - m->poseMs) <= 3000;
        }
    }
    return 0;
}

static s16 Npc_LerpAngle(s16 a, s16 b, int t)
{
    int d = ((int)(u16)b - (int)(u16)a) & 0xFFF;
    if (d >= 2048) d -= 4096;
    return (s16)(((int)a + ((d * t) >> 12)) & 0xFFF);
}

void Pc_NetNpc_PuppetTick(s_SubCharacter* npc, int slot, s_AnmHeader* hdr, GsCOORDINATE2* bones)
{
    const unsigned int now = ShNetPlat_Millis();
    int                row = s_slotRow[slot];
    Puppet*            pp;
    const NpcSample*   c;
    int                t = 4096;

    if (row < 0 || !s_pup[row].used) return;
    pp = &s_pup[row];
    c  = &pp->cur;

    /* One snapshot interval behind the newest, so the body walks between
     * two known samples instead of waiting on the next one. */
    {
        unsigned int span = pp->curMs - pp->prevMs;
        unsigned int age  = now - pp->curMs;
        if (span > 0 && span < 400u)
        {
            t = (int)((age * 4096u) / span);
            if (t > 4096) t = 4096;
        }
    }
    npc->position.vx = pp->prev.x + (int)(((long long)(c->x - pp->prev.x) * t) >> 12);
    npc->position.vy = pp->prev.y + (int)(((long long)(c->y - pp->prev.y) * t) >> 12);
    npc->position.vz = pp->prev.z + (int)(((long long)(c->z - pp->prev.z) * t) >> 12);
    npc->rotation.vx = c->rx;
    npc->rotation.vy = Npc_LerpAngle(pp->prev.ry, c->ry, t);
    npc->rotation.vz = c->rz;
    npc->health      = c->health;
    npc->flags       = c->flags;
    npc->timer_C6    = c->timer;
    npc->deathTimer  = c->deathTimer;
    memcpy(&npc->collision, c->col, 24);
    npc->collision.state    = (s8)c->colState;
    npc->collision.field_E0 = c->colE0;
    npc->model.paletteIdx   = pp->palette;
    /* Visibility stays ours: it is the guest's own fog and camera distance. */
    npc->model.anim.flags = (u16)((c->animFlags & ~AnimFlag_Visible) |
                                  (npc->model.anim.flags & AnimFlag_Visible) | AnimFlag_Unlocked);

    /* The host's pose. A pair that did not change between samples blends
     * its alpha; anything else shows the newer sample. */
    if (hdr != NULL)
    {
        int k0 = c->k0, k1 = c->k1, a = c->a;
        int maxKf = (hdr->keyframeCount > 0) ? (int)hdr->keyframeCount - 1 : 0;
        if (pp->prev.k0 == c->k0 && pp->prev.k1 == c->k1)
        {
            a = pp->prev.a + (((c->a - pp->prev.a) * t) >> 12);
        }
        if (k0 > maxKf) k0 = maxKf;
        if (k1 > maxKf) k1 = maxKf;
        Anim_BoneUpdate(hdr, bones, k0, k1, a);
        Math_RotMatrixZxyNegGte(&npc->rotation, &bones->coord);
        bones->coord.t[0] = Q12_TO_Q8(npc->position.vx);
        bones->coord.t[1] = Q12_TO_Q8(npc->position.vy);
        bones->coord.t[2] = Q12_TO_Q8(npc->position.vz);
        bones->flg = 0;
    }

    /* Our hit on it, lifted off before anything here reacts and sent to the
     * host, whose AI owns the reaction. */
    if (npc->damage.amount > 0 && npc->attackReceived >= 0)
    {
        shn_u8 b[24];
        int    o = 0, r;
        ShnPutU8(b, &o, (shn_u8)row);
        ShnPutU8(b, &o, pp->gen);
        ShnPutU16(b, &o, ++s_hitSeq);
        ShnPutS32(b, &o, npc->damage.amount);
        ShnPutS32(b, &o, npc->damage.position.vx);
        ShnPutS32(b, &o, npc->damage.position.vy);
        ShnPutS32(b, &o, npc->damage.position.vz);
        ShnPutU8(b, &o, (shn_u8)npc->attackReceived);
        ShnPutU8(b, &o, 0);
        for (r = 0; r < 2; r++)
        {
            ShSession_SendGame(SHNET_MSG_S_NPC_HIT, b, o, pp->owner, 1);
        }
    }
    npc->damage.amount      = 0;
    npc->damage.position.vx = 0;
    npc->damage.position.vy = 0;
    npc->damage.position.vz = 0;
    npc->attackReceived     = NO_VALUE;
}

/* Guest: a host monster hit US. Applied the way func_8008B714 writes a
 * monster's hit, with the attacker being our puppet of it. A grab is the
 * real grab: the puppet is the body we are held by (the grab states read
 * its position and heading), our own mashing breaks it, and the host's
 * monster lets go when our pose stops carrying the attack id. Only when
 * the puppet is not here does a grab land as a hard hit. */
static void Npc_ApplyAttack(unsigned long long from, const shn_u8* p, int len)
{
    static unsigned int s_winMs;
    static int          s_winN;
    s_SubCharacter*     me = &g_SysWork.playerWork.player;
    const unsigned int  now = ShNetPlat_Millis();
    int                 o = 0, row, atk;
    u16                 seq;
    s32                 amount, kbx, kby, kbz;

    if (len < 20) return;
    row    = ShnGetU8(p, &o);
    atk    = ShnGetU8(p, &o);
    seq    = ShnGetU16(p, &o);
    amount = ShnGetS32(p, &o);
    kbx    = ShnGetS32(p, &o);
    kby    = ShnGetS32(p, &o);
    kbz    = ShnGetS32(p, &o);

    {
        const int ps = Npc_PeerSeq(from);
        if (s_peerSeq[ps].atkOk && (s16)(seq - s_peerSeq[ps].atk) <= 0) return;
        s_peerSeq[ps].atkOk = 1;
        s_peerSeq[ps].atk   = seq;
    }
    if (now - s_winMs >= 1000u) { s_winMs = now; s_winN = 0; }
    if (++s_winN > 15) return;

    if (row >= NPC_ROWS || atk < 40 || atk >= 70 || amount < 0 || amount > Q12(100.0f)) return;
    if (amount == 0 && !Npc_IsGrabAtk(atk)) return;
    if (s_pupGated[row]) return; /* a boss we cannot see yet cannot hit us */
    if (g_SysWork.sysState != SysState_Gameplay || me->health <= Q12(0.0f) || g_Player_DisableDamage) return;
    if (Npc_IsGrabAtk(atk) && (!s_pup[row].used || s_pup[row].slot < 0)) atk = 43;
#define NPC_CLAMP_KB(v) ((v) > Q12(1.0f) ? Q12(1.0f) : (v) < -Q12(1.0f) ? -Q12(1.0f) : (v))
    me->damage.amount      += amount;
    me->damage.position.vx += NPC_CLAMP_KB(kbx);
    me->damage.position.vy += NPC_CLAMP_KB(kby);
    me->damage.position.vz += NPC_CLAMP_KB(kbz);
#undef NPC_CLAMP_KB
    me->attackReceived      = (s8)atk;
    me->field_40            = (s_pup[row].used) ? (s8)s_pup[row].slot : NO_VALUE;
    {
        static int s_logged;
        if (s_logged < 12)
        {
            s_logged++;
            SH_DBG("[NETNPC] %s's monster (row %d) hit me with attack %d for %d.%02d",
                   Cut_NameOfId(from), row, atk, amount >> 12, ((amount & 0xFFF) * 100) >> 12);
        }
    }
}

/* ------------------------------------------------------------------ */
/* The world's progress                                                */
/* ------------------------------------------------------------------ */

#define WORLD_FL_MS     500
#define EVENT_FLAG_WORDS 52
#define OVL_STATE_WORDS  45

/* Event flags another player's copy must not set on us: the boss intros,
 * whose fight code reads them the moment they are set, and every flag some
 * script CLEARS in normal play (positional latches, re-armed triggers,
 * per-frame zone flags): the host's set bit would undo the guest's clear
 * within half a second. The list is every Savegame_EventFlagClear site in
 * src/maps; the two computed sites are the ranges. 25 and 26 are the alley
 * death's (map0_s00 -> the cafe): each player's own death sets them, and
 * SHNET_CTRL_DIE makes that death everyone's (sh_net_cutscene.c). 13 to 19
 * are the alley's progress (its two gates, the dark closing in, the
 * lighter): the gates are area loads that each player walks through, and
 * the map picks its cameras and disables the gate triggers by these, so a
 * guest given the host's copy lost its camera and its gate. 45 is the cafe's
 * Air Screamer intro, which each machine plays itself (its script drives
 * slot 0), like the bosses'.
 *
 * 212 to 223 are the elevators' (hospital and Nowhere): which floor the car
 * is at, the floor picked and the floor reached. The panel's script clears
 * all of them by index (EventFlag_212 + i, EventFlag_216 + i), which the
 * list of literal clear sites missed. 238, 315, 341, 480 and 561 are read by
 * one thing only: each is the "done" flag of a move the game makes by itself
 * (a LoadRoom row with no trigger: out of the room a scene played in, out of
 * the elevator on its first trip to Nowhere's third floor). A player given a
 * partner's copy never makes the move: the one left in the elevator was then
 * handed the arrival's scene (561 is what starts it) in the car, announced it
 * from there, and the partner who had arrived was put back in the car to
 * join it, in a room whose walls were no longer loaded. */
static const u16 s_flagLocal[] = {
    13, 14, 15, 16, 17, 18, 19, 20, 25, 26, 45, 49, 50, 52, 65, 66, 78, 79, 80, 81, 82, 92, 99, 118, 119, 121, 129, 130, 163,
    172, 173, 174, 184, 185, 188, 219, 225, 288, 313, 324, 325, 335, 346, 348, 349,
    356, 357, 358, 359, 360, 362, 381, 395, 405, 406, 407, 408, 412, 414, 416, 420,
    428, 452, 454, 455, 476, 496, 497, 525, 549, 553, 554, 560, 575, 576, 591, 592, 593
};

static int Npc_FlagLocal(int idx);

int Pc_NetNpc_FlagLocal(int idx)
{
    return Npc_FlagLocal(idx);
}

static int Npc_FlagLocal(int idx)
{
    unsigned i;
    if ((idx >= 265 && idx <= 281) || (idx >= 511 && idx <= 519) || (idx >= 212 && idx <= 223)) return 1;
    if (idx == 238 || idx == 315 || idx == 341 || idx == 480 || idx == 561) return 1;
    for (i = 0; i < sizeof(s_flagLocal) / sizeof(s_flagLocal[0]); i++)
    {
        if (s_flagLocal[i] == idx) return 1;
    }
    return 0;
}

/* Everyone sends their event flags: progress is the union of what every
 * player has done (a guest who solves a puzzle or takes a key item first
 * sets the host's flag too). Only the host sends monster states. */
static int Npc_PlainGameplay(void);

static void Npc_SendWorldFlags(int isHost)
{
    static unsigned int s_lastMs;
    const unsigned int  now = ShNetPlat_Millis();
    shn_u8              b[8 + 4 * (EVENT_FLAG_WORDS + OVL_STATE_WORDS)];
    int                 o = 0, i;
    const int           no = isHost ? OVL_STATE_WORDS : 0;

    if (now - s_lastMs < WORLD_FL_MS || !Npc_PlainGameplay()) return; /* a script's flags wait for its end */
    s_lastMs = now;
    ShnPutU8(b, &o, (shn_u8)g_SavegamePtr->mapIdx);
    ShnPutU8(b, &o, EVENT_FLAG_WORDS);
    ShnPutU8(b, &o, (shn_u8)no);
    ShnPutU8(b, &o, 0);
    for (i = 0; i < EVENT_FLAG_WORDS; i++) ShnPutU32(b, &o, g_SavegamePtr->eventFlags[i]);
    for (i = 0; i < no; i++)               ShnPutU32(b, &o, (shn_u32)g_SavegamePtr->ovlEnemyStates[i]);
    ShSession_SendGame(SHNET_MSG_S_WORLD_FL, b, o, 0, 0);
}

/* Flags each player set themselves, sent one by one as SHNET_MSG_S_FLAG_SET.
 *
 * S_WORLD_FL is host-only on the way in (the session and the room server both
 * drop it from a guest), so a guest's progress never reached the host that
 * way: a guest who took the Key of Woodman (its own script, not
 * Event_ItemTake, which sends its flag) left the host without the pickup
 * flag, the Eclipse door skipped that lock on the host, and the key could not
 * go in. Now every flag a player sets is sent, reliably, and a partner's is
 * applied at the next moment of plain gameplay, as S_WORLD_FL's are.
 * s_flagSeen is what we already know of (ours and the partners'), so nothing
 * is sent back; it is rebuilt without sending after every load, except the
 * first time in each session, when every flag we have goes out once: a game
 * saved while this was missing gets the progress its host never heard of.
 * The session's outgoing queue holds a handful a tick, shared with everything
 * else, so a few go each frame and a full queue is tried again next frame. */
#define FLAG_SENDS_PER_TICK 2
static shn_u32 s_flagSeen[EVENT_FLAG_WORDS];
static shn_u32 s_flagPend[EVENT_FLAG_WORDS];
static int     s_flagSeenInit;
static int     s_flagCaughtUp;

static int Npc_SendFlag(int idx)
{
    shn_u8 b[4];
    int    o = 0;
    ShnPutU16(b, &o, (shn_u16)idx);
    ShnPutU16(b, &o, 0);
    return ShSession_SendGame(SHNET_MSG_S_FLAG_SET, b, o, 0, 1);
}

static int Npc_PlainGameplay(void)
{
    return g_GameWork.gameState == GameState_InGame && g_SysWork.sysState == SysState_Gameplay &&
           !(g_SysWork.sysFlags & SysFlag_CutsceneActive);
}

static void Npc_FlagsTick(int role)
{
    int i, bit, sent = 0;

    if (!ShSession_Active())
    {
        s_flagCaughtUp = 0;
    }
    if (role == PC_NETNPC_NONE)
    {
        s_flagSeenInit = 0;
        memset(s_flagPend, 0, sizeof(s_flagPend));
        return;
    }
    if (!s_flagSeenInit)
    {
        if (s_flagCaughtUp)
            memcpy(s_flagSeen, g_SavegamePtr->eventFlags, sizeof(s_flagSeen));
        else
            memset(s_flagSeen, 0, sizeof(s_flagSeen));
        s_flagSeenInit = 1;
        s_flagCaughtUp = 1;
    }
    if (Npc_PlainGameplay())
    {
        for (i = 0; i < EVENT_FLAG_WORDS; i++)
        {
            shn_u32 add = s_flagPend[i] & ~g_SavegamePtr->eventFlags[i];
            g_SavegamePtr->eventFlags[i] |= add;
            s_flagSeen[i] |= add;
            s_flagPend[i] = 0;
        }
    }
    /* Sent from plain gameplay only: a pickup script sets its flag while
     * "Take it?" is still up and clears it on No, so a flag that left
     * mid-script would take the item away from everyone for nothing. */
    for (i = 0; Npc_PlainGameplay() && i < EVENT_FLAG_WORDS && sent < FLAG_SENDS_PER_TICK; i++)
    {
        shn_u32 nw = g_SavegamePtr->eventFlags[i] & ~s_flagSeen[i];
        for (bit = 0; nw && bit < 32 && sent < FLAG_SENDS_PER_TICK; bit++)
        {
            if (!(nw & (1u << bit)))
            {
                continue;
            }
            if (!Npc_FlagLocal(i * 32 + bit))
            {
                if (!Npc_SendFlag(i * 32 + bit))
                {
                    sent = FLAG_SENDS_PER_TICK; /* the queue is full: next frame */
                    break;
                }
                sent++;
            }
            nw &= ~(1u << bit);
            s_flagSeen[i] |= 1u << bit;
        }
        if (nw == 0)
        {
            /* A cleared bit leaves s_flagSeen too, so a flag set again later
             * is sent again. */
            s_flagSeen[i] &= g_SavegamePtr->eventFlags[i];
        }
    }
}

static void Npc_WorldFlagsIn(unsigned long long from, const shn_u8* p, int len)
{
    int o = 0, i, ne, no;
    if (len < 4) return;
    (void)ShnGetU8(p, &o);
    ne = ShnGetU8(p, &o);
    no = ShnGetU8(p, &o);
    (void)ShnGetU8(p, &o);
    if (ne > EVENT_FLAG_WORDS || no > OVL_STATE_WORDS || 4 + 4 * (ne + no) > len) return;
    /* Applied only in plain gameplay: a flag landing mid-cutscene or mid-menu
     * would change what that script does next. Otherwise they wait with the
     * single flags (Npc_FlagsTick), and a warp takes them along
     * (Pc_NetNpc_MergePendingFlags): dropped, a guest brought through a
     * story door booted the map without the scene's flags the host sent. */
    {
        const int plain = g_GameWork.gameState == GameState_InGame && g_SysWork.sysState == SysState_Gameplay &&
                          !(g_SysWork.sysFlags & SysFlag_CutsceneActive);
        for (i = 0; i < ne; i++)
        {
            shn_u32 w = ShnGetU32(p, &o), add, bit;
            add = w & ~g_SavegamePtr->eventFlags[i];
            for (bit = 0; add && bit < 32; bit++)
            {
                if ((add & (1u << bit)) && Npc_FlagLocal(i * 32 + (int)bit)) add &= ~(1u << bit);
            }
            if (!plain)
            {
                s_flagPend[i] |= add;
                continue;
            }
            g_SavegamePtr->eventFlags[i] |= add;
            s_flagSeen[i] |= add;
        }
        if (!plain) return;
    }
    /* A kill clears a bit; the host's word is the truth for every map. */
    if (from != ShSession_HostId()) return;
    for (i = 0; i < no; i++)
    {
        g_SavegamePtr->ovlEnemyStates[i] &= (s32)ShnGetU32(p, &o);
    }
}

/* A guest's warp boots a copy of its savegame: the partners' flags still
 * waiting for plain gameplay go into it, so the map it boots is the one they
 * left. */
void Pc_NetNpc_MergePendingFlags(void* savegame)
{
    s_Savegame* sg = (s_Savegame*)savegame;
    int         i;
    if (sg == NULL) return;
    for (i = 0; i < EVENT_FLAG_WORDS; i++)
    {
        sg->eventFlags[i] |= s_flagPend[i];
    }
}

void Pc_NetNpc_PickupTaken(int eventFlagIdx)
{
    shn_u8 b[4];
    int    o = 0;
    if (!g_PcCoopGame || !ShSession_Active() || eventFlagIdx < 0 || eventFlagIdx >= EVENT_FLAG_WORDS * 32) return;
    ShnPutU16(b, &o, (shn_u16)eventFlagIdx);
    ShnPutU16(b, &o, 0);
    ShSession_SendGame(SHNET_MSG_S_FLAG_SET, b, o, 0, 1);
}

static void Npc_FlagSetIn(const shn_u8* p, int len)
{
    int o = 0, idx;
    if (len < 2) return;
    idx = ShnGetU16(p, &o);
    if (idx < 0 || idx >= EVENT_FLAG_WORDS * 32 || Npc_FlagLocal(idx)) return;
    /* Applied by Npc_FlagsTick in plain gameplay: a flag landing mid-cutscene
     * or mid-menu would change what that script does next. */
    s_flagPend[idx >> 5] |= 1u << (idx & 31);
}

/* ------------------------------------------------------------------ */
/* Taking over a monster its owner left                                */
/* ------------------------------------------------------------------ */

/* Its owner stopped sharing a monster we see (a room load took them away,
 * another map, out of the session). Alive and not killed, the player
 * nearest it takes it over: the same slot becomes a monster of ours at the
 * puppet's place and heading, its AI starting over from the spawn row's
 * state and its health put back once that has run. Two players taking the
 * same one over settle as any two copies do. 1 when taken. */
static int Npc_Adopt(int row)
{
    extern u8          g_PcNpcDebugSpawned[NPC_COUNT_MAX];
    const unsigned int now = ShNetPlat_Millis();
    Puppet*            pp  = &s_pup[row];
    const NpcSample    s   = pp->cur;
    const int          slot = pp->slot;
    long long          myD, dx, dz;
    int                i, n;
    s_SubCharacter*    npc;

    if (slot < 0 || slot >= NPC_COUNT_MAX || s.health <= 0 || g_SavegamePtr == NULL ||
        !HAS_FLAG(&g_SavegamePtr->ovlEnemyStates[g_SavegamePtr->mapIdx], row) ||
        g_SysWork.sysState != SysState_Gameplay || Npc_IsBoss(pp->charaId))
    {
        return 0;
    }
    dx  = (long long)g_SysWork.playerWork.player.position.vx - s.x;
    dz  = (long long)g_SysWork.playerWork.player.position.vz - s.z;
    myD = dx * dx + dz * dz;
    {
        /* Not from beyond our own spawn ring: a player in another room who
         * took a room's monsters let them go again on walking into it, and
         * the room's next spawn belongs to whoever is there. */
        const long long ring = Pc_LongViewActive() ? Q12(30.0f) : Q12(22.0f);
        if (myD > ring * ring) return 0;
    }
    n   = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        ShSessionPoseNow       pn;
        if (!m || m->steamId == ShSession_SelfId() || m->steamId == pp->owner || m->poseMs == 0 ||
            m->mapIdx != (int)g_SavegamePtr->mapIdx || (int)(now - m->poseMs) > 1500 || !ShSession_MemberPoseNow(i, &pn))
        {
            continue;
        }
        dx = (long long)pn.x - s.x;
        dz = (long long)pn.z - s.z;
        if (dx * dx + dz * dz < myD) return 0; /* theirs to take */
    }

    npc = &g_SysWork.npcs[slot];
    memset(npc, 0, sizeof(*npc));
    npc->model.charaId      = (e_CharaId)pp->charaId;
    npc->model.paletteIdx   = pp->palette;
    npc->field_40           = (s8)row;
    npc->model.controlState = 0;
    npc->model.stateStep    = g_MapOverlayHdr.charaSpawnInfos[0][row].flags;
    npc->position.vx        = s.x;
    npc->position.vy        = s.y;
    npc->position.vz        = s.z;
    npc->rotation.vy        = s.ry;
    npc->attackReceived     = NO_VALUE;
    npc->model.anim.flags  |= AnimFlag_Visible;
    SET_FLAG(&g_SysWork.npcFlags, slot);
    SET_FLAG(g_SysWork.field_228C, row);
    g_PcNpcDebugSpawned[slot] = 0; /* ours now: its kill is recorded */
    s_slotRow[slot] = -1;
    pp->used        = 0;
    Pc_NetNpc_OnSpawn(slot);
    s_claimMs[slot]   = now - (pp->age + (now - pp->ageAtMs)); /* the same monster, as old as it was */
    s_restoreHp[slot] = s.health;
    s_scaled[slot]    = 1; /* its health already carries the bonus */
    s_remote[row].ms  = 0;
    {
        static int s_logged;
        if (s_logged < 12)
        {
            s_logged++;
            SH_DBG("[NETNPC] took over row %d (chara %d) from %s at (%d, %d), health %d",
                   row, pp->charaId, Cut_NameOfId(pp->owner), s.x >> 12, s.z >> 12, s.health >> 12);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Per frame                                                           */
/* ------------------------------------------------------------------ */

void Pc_NetNpc_GameTick(void)
{
    const int role = Npc_Role();
    shn_u8    buf[SHNET_MAX_PAYLOAD];
    int       type, len, r;
    unsigned long long from;

    Npc_PupInit();

    while ((len = ShSession_TakeGame(&type, &from, buf, (int)sizeof(buf))) >= 0)
    {
        if (type == SHNET_MSG_S_NPC && role != PC_NETNPC_NONE && len >= 1 && from != ShSession_SelfId())
        {
            if (buf[0] == SHNET_NPC_SNAP)     Npc_SnapIn(from, buf + 1, len - 1);
            else if (buf[0] == SHNET_NPC_ATK) Npc_ApplyAttack(from, buf + 1, len - 1);
            else if (buf[0] == SHNET_NPC_RELEASE && len >= 6 && buf[1] == (shn_u8)g_SavegamePtr->mapIdx)
            {
                int          o    = 2;
                const shn_u32 mask = ShnGetU32(buf, &o);
                for (r = 0; r < NPC_ROWS; r++)
                {
                    if ((mask & (1u << r)) && s_pup[r].used && s_pup[r].owner == from)
                    {
                        s_pup[r].seenMs = ShNetPlat_Millis() - NPC_GONE_MS - 1u; /* taken over (or freed) below */
                    }
                }
            }
        }
        else if (type == SHNET_MSG_S_NPC_HIT && role != PC_NETNPC_NONE)
        {
            Npc_HostApplyHit(from, buf, len);
        }
        else if (type == SHNET_MSG_S_WORLD_FL && role != PC_NETNPC_NONE)
        {
            Npc_WorldFlagsIn(from, buf, len);
        }
        else if (type == SHNET_MSG_S_FLAG_SET && role != PC_NETNPC_NONE)
        {
            Npc_FlagSetIn(buf, len);
        }
        else if (type == SHNET_MSG_S_CTRL)
        {
            ShNet_CoopCtrlIn(from, buf, len);
        }
    }

    if (role != PC_NETNPC_NONE)
    {
        /* Co-op monsters are tougher, by the host's Enemy Health, applied
         * once the monster's own init has written its health (a frame or more
         * after the spawn), so the bonus is not overwritten by it. One taken
         * over gets back the health it had instead. */
        int k;
        for (k = 0; k < NPC_COUNT_MAX; k++)
        {
            s_SubCharacter* npc = &g_SysWork.npcs[k];
            if (!s_tracked[k] || npc->health <= 0 || npc->model.charaId != (e_CharaId)s_trackChara[k])
            {
                continue;
            }
            if (s_restoreHp[k] > 0)
            {
                npc->health       = s_restoreHp[k];
                s_restoreHp[k]    = 0;
                continue;
            }
            if (s_scaled[k])
            {
                continue;
            }
            npc->health = (q19_12)(((long long)npc->health * ShNet_CoopEnemyHealthPct()) / 100);
            if (npc->health <= 0) npc->health = 1;
            s_scaled[k] = 1;
        }
        Npc_OwnerSend();
    }
    if (role != PC_NETNPC_NONE)
    {
        Npc_SendWorldFlags(role == PC_NETNPC_HOST);
    }
    Npc_FlagsTick(role);

    /* Puppets outlive nothing: out of the session or wiped by a room load,
     * they are released; gone from the snapshots, they are taken over by the
     * player nearest them when still alive, else released. */
    for (r = 0; r < NPC_ROWS; r++)
    {
        Puppet* pp = &s_pup[r];
        if (!pp->used) continue;
        if (role == PC_NETNPC_NONE || g_SysWork.npcs[pp->slot].model.charaId != (e_CharaId)pp->charaId)
        {
            Npc_PupFree(r);
        }
        else if (ShNetPlat_Millis() - pp->seenMs > NPC_GONE_MS && g_SysWork.sysState == SysState_Gameplay)
        {
            /* In a menu it waits: taking it over needs our AI running. */
            if (!Npc_Adopt(r)) Npc_PupFree(r);
        }
    }
}
