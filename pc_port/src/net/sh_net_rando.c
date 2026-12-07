/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_net_rando.c - the randomizer as a multiplayer game mode.
 *
 * The run itself is pc_rando.c; a room's run is rolled from the room's seed
 * and each map alone, so nothing about the world needs sending beyond the
 * seed, the settings and one number: the stage (0 = exploring, 1 = the party
 * has entered enough areas and every door leads to the boss). The host owns
 * all three. Each player counts its own kills, pickups, damage and areas and
 * tells the room; the party's area count is the furthest anyone has got.
 */

#include <stdio.h>
#include <string.h>

#include "game.h"
#include "bodyprog/bodyprog.h"

#include "pc_config.h"
#include "pc_rando.h"
#include "pc_rando_config.h"
#include "sh_net.h"
#include "sh_net_proto.h"
#include "sh_net_session.h"
#include "sh_net_platform.h"
#include "sh_net_rando.h"
#include "sh_log.h"

#define RANDO_EXTRA_MAGIC 0x52 /* 'R' */
#define RANDO_TELL_MS     2000u
#define RANDO_SCORE_STALE 15000u

extern int g_PcCoopGame;
extern int Pc_CoopMenu_StartMode(void);

/* "" once the player has left the room. */
static const char* Rando_MemberName(unsigned long long id)
{
    int i, n = ShSession_MemberCount();
    for (i = 0; i < n; i++)
    {
        const ShSessionMember* m = ShSession_Member(i);
        if (m && m->steamId == id) return m->name;
    }
    return "";
}
extern const char* ShNet_LocalName(void);
extern void        ShNet_PostLocalEvent(const char* line);

static unsigned int  s_tellMs;
static unsigned int  s_scoreMs;
static int           s_dirty;
static int           s_hostStage;
static int           s_hostEnding;
static int           s_stageTold = -1;

/* A guest plays on the host's settings; its own are put back afterwards. */
static s_RandoConfig s_ownConfig;
static int           s_ownSaved;

typedef struct
{
    unsigned long long id;
    int                kills, items, damage, areas, score, atBoss;
    unsigned int       heardMs;
    char               name[32];
} RandoPeer;
static RandoPeer       s_peers[SHSESSION_MAX_MEMBERS];
static ShNetRandoScore s_view[SHSESSION_MAX_MEMBERS + 1];
static int             s_viewN;

static void Rando_RestoreOwn(void)
{
    if (s_ownSaved)
    {
        g_RandoConfig = s_ownConfig;
        s_ownSaved    = 0;
    }
}

static void Rando_Reset(void)
{
    memset(s_peers, 0, sizeof(s_peers));
    s_hostStage  = 0;
    s_hostEnding = 0;
    s_stageTold  = -1;
    s_viewN      = 0;
}

int ShNetRando_HostStart(void)
{
    Rando_Reset();
    Rando_RestoreOwn();
    if (Pc_CoopMenu_StartMode() != 1)
    {
        Pc_Rando_NetEnd();
        return -1;
    }
    Pc_Rando_NetArm((unsigned int)g_RandoConfig.seed);
    s_dirty = 1;
    SH_DBG("[RANDO] hosting a randomizer room, seed %u", Pc_Rando_Seed());
    return Pc_Rando_StartMap();
}

static int Rando_PutState(unsigned char* b, int cap)
{
    int          o = 0, n;
    unsigned int seed = Pc_Rando_Seed();
    if (cap < 6 + RANDO_CONFIG_WIRE_MAX) return 0;
    b[o++] = (unsigned char)(seed);
    b[o++] = (unsigned char)(seed >> 8);
    b[o++] = (unsigned char)(seed >> 16);
    b[o++] = (unsigned char)(seed >> 24);
    b[o++] = (unsigned char)s_hostStage;
    b[o++] = (unsigned char)s_hostEnding;
    n = Pc_RandoConfig_Pack(b + o, cap - o);
    if (n <= 0) return 0;
    return o + n;
}

/* Returns 1 and the fields when the block parses. Takes the settings too. */
static int Rando_GetState(const unsigned char* p, int len, unsigned int* seed, int* stage, int* ending)
{
    if (len < 7) return 0;
    *seed   = (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
    *stage  = p[4];
    *ending = p[5];
    if (*seed == 0 || *ending >= RANDO_END_COUNT) return 0;
    if (!s_ownSaved)
    {
        s_ownConfig = g_RandoConfig;
        s_ownSaved  = 1;
    }
    if (!Pc_RandoConfig_Unpack(p + 6, len - 6))
    {
        return 0;
    }
    return 1;
}

int ShNetRando_BuildWorldExtra(unsigned char* out, int cap)
{
    int n;
    if (!Pc_Rando_Shared() || !Pc_Rando_Active() || cap < 2) return 0;
    out[0] = RANDO_EXTRA_MAGIC;
    n      = Rando_PutState(out + 1, cap - 1);
    return n > 0 ? 1 + n : 0;
}

void ShNetRando_TakeWorldExtra(const unsigned char* in, int len)
{
    unsigned int seed;
    int          stage, ending;
    if (in == NULL || len < 2 || in[0] != RANDO_EXTRA_MAGIC || !Rando_GetState(in + 1, len - 1, &seed, &stage, &ending))
    {
        /* A story room. */
        if (Pc_Rando_Shared())
        {
            Pc_Rando_NetEnd();
            Rando_RestoreOwn();
            Rando_Reset();
        }
        return;
    }
    if (!(Pc_Rando_Shared() && Pc_Rando_Active() && Pc_Rando_Seed() == seed))
    {
        Rando_Reset();
    }
    Pc_Rando_NetJoin(seed, stage, ending);
    SH_DBG("[RANDO] joined a randomizer room, seed %u, stage %d", seed, stage);
}

void ShNetRando_SettingsChanged(void)
{
    s_dirty = 1;
}

static RandoPeer* Rando_Peer(unsigned long long id, int make)
{
    int i, free = -1;
    for (i = 0; i < SHSESSION_MAX_MEMBERS; i++)
    {
        if (s_peers[i].id == id && s_peers[i].heardMs != 0) return &s_peers[i];
        if (s_peers[i].heardMs == 0 && free < 0) free = i;
    }
    if (!make || free < 0) return NULL;
    memset(&s_peers[free], 0, sizeof(s_peers[free]));
    s_peers[free].id = id;
    return &s_peers[free];
}

void ShNetRando_CtrlIn(unsigned long long from, const unsigned char* p, int len)
{
    if (len < 1) return;
    if (p[0] == SHNET_CTRL_RANDO)
    {
        unsigned int seed;
        int          stage, ending;
        if (from != ShSession_HostId() || ShSession_IsHost() || !Pc_Rando_Shared()) return;
        if (len < 8) return;
        /* Another seed is another run: that one starts through S_WORLD. */
        seed = (unsigned int)p[1] | ((unsigned int)p[2] << 8) | ((unsigned int)p[3] << 16) | ((unsigned int)p[4] << 24);
        if (seed != Pc_Rando_Seed()) return;
        if (!Rando_GetState(p + 1, len - 1, &seed, &stage, &ending)) return;
        Pc_Rando_NetSetStage(stage, ending);
    }
    else if (p[0] == SHNET_CTRL_RANDO_SCORE)
    {
        RandoPeer* r;
        if (len < 14 || !Pc_Rando_Shared()) return;
        r = Rando_Peer(from, 1);
        if (r == NULL) return;
        r->kills   = p[1] | (p[2] << 8);
        r->items   = p[3] | (p[4] << 8);
        r->damage  = p[5] | (p[6] << 8);
        r->areas   = p[7] | (p[8] << 8);
        r->score   = (int)((unsigned int)p[9] | ((unsigned int)p[10] << 8) | ((unsigned int)p[11] << 16) | ((unsigned int)p[12] << 24));
        r->atBoss  = p[13] & 1;
        r->heardMs = ShNetPlat_Millis() | 1u;
    }
}

static void Rando_BuildView(unsigned int now)
{
    int i, n = 0;
    ShNetRandoScore* v = &s_view[n++];
    memset(v, 0, sizeof(*v));
    v->id   = ShSession_SelfId();
    v->self = 1;
    snprintf(v->name, sizeof(v->name), "%s", ShNet_LocalName());
    Pc_Rando_Stats(&v->kills, &v->items, &v->damage, &v->areas, &v->score);
    for (i = 0; i < SHSESSION_MAX_MEMBERS; i++)
    {
        RandoPeer* r = &s_peers[i];
        if (r->heardMs == 0) continue;
        const char* name = Rando_MemberName(r->id);
        if (name[0] != '\0')
        {
            snprintf(r->name, sizeof(r->name), "%s", name);
        }
        else if (now - r->heardMs > RANDO_SCORE_STALE)
        {
            r->heardMs = 0;
            continue;
        }
        v = &s_view[n++];
        memset(v, 0, sizeof(*v));
        v->id = r->id;
        snprintf(v->name, sizeof(v->name), "%s", r->name[0] ? r->name : "A player");
        v->kills  = r->kills;
        v->items  = r->items;
        v->damage = r->damage;
        v->areas  = r->areas;
        v->score  = r->score;
        v->atBoss = r->atBoss;
    }
    s_viewN = n;
}

int ShNetRando_ScoreCount(void) { return (Pc_Rando_Shared() && Pc_Rando_Active()) ? s_viewN : 0; }
const ShNetRandoScore* ShNetRando_Score(int i) { return (i >= 0 && i < s_viewN) ? &s_view[i] : NULL; }

int ShNetRando_TeamScore(void)
{
    int i, t = 0;
    for (i = 0; i < s_viewN; i++) t += s_view[i].score;
    return t;
}

void ShNetRando_Tick(int inGame)
{
    unsigned int now = ShNetPlat_Millis();

    if (!Pc_Rando_Shared()) return;
    /* The room is gone, or this game is not the room's (single player after
     * leaving): the run ends with it. */
    if (!ShSession_Active())
    {
        Pc_Rando_NetEnd();
        Rando_RestoreOwn();
        Rando_Reset();
        return;
    }
    if (!inGame || !g_PcCoopGame || !Pc_Rando_Active()) return;

    Rando_BuildView(now);

    if (ShSession_IsHost())
    {
        /* The party's progress is the furthest anyone has got. */
        int i, far = 0;
        for (i = 0; i < s_viewN; i++)
        {
            if (s_view[i].areas > far) far = s_view[i].areas;
        }
        if (s_hostStage == 0 && far >= g_RandoConfig.areasToBoss)
        {
            s_hostStage = 1;
            s_dirty     = 1;
        }
        /* The ending is settled when the way opens, from the party's average
         * unless the host named one. */
        if (g_RandoConfig.ending != RANDO_END_BY_SCORE)
        {
            if (s_hostEnding != g_RandoConfig.ending) s_dirty = 1;
            s_hostEnding = g_RandoConfig.ending;
        }
        else if (s_hostStage == 0 || s_hostEnding == 0)
        {
            int avg = s_viewN > 0 ? ShNetRando_TeamScore() / s_viewN : 0;
            s_hostEnding = avg >= 3000 ? RANDO_END_GOOD_PLUS : avg >= 2000 ? RANDO_END_GOOD : avg >= 1000 ? RANDO_END_BAD_PLUS : RANDO_END_BAD;
        }
        Pc_Rando_NetSetStage(s_hostStage, s_hostEnding);

        if (s_dirty || now - s_tellMs >= RANDO_TELL_MS)
        {
            unsigned char b[8 + RANDO_CONFIG_WIRE_MAX];
            int           n;
            b[0] = SHNET_CTRL_RANDO;
            n    = Rando_PutState(b + 1, (int)sizeof(b) - 1);
            if (n > 0)
            {
                int r;
                for (r = 0; r < (s_dirty ? 2 : 1); r++) ShSession_SendGame(SHNET_MSG_S_CTRL, b, 1 + n, 0, 1);
            }
            s_tellMs = now;
            s_dirty  = 0;
        }
    }

    if (Pc_Rando_Stage() != s_stageTold)
    {
        if (Pc_Rando_Stage() >= 1 && s_stageTold == 0)
        {
            ShNet_PostLocalEvent("The way out is open: every door now leads to the end");
        }
        s_stageTold = Pc_Rando_Stage();
    }

    if (now - s_scoreMs >= RANDO_TELL_MS)
    {
        unsigned char b[14];
        const ShNetRandoScore* me = &s_view[0];
        int dmg = me->damage > 65535 ? 65535 : me->damage;
        b[0]  = SHNET_CTRL_RANDO_SCORE;
        b[1]  = (unsigned char)me->kills;  b[2] = (unsigned char)(me->kills >> 8);
        b[3]  = (unsigned char)me->items;  b[4] = (unsigned char)(me->items >> 8);
        b[5]  = (unsigned char)dmg;        b[6] = (unsigned char)(dmg >> 8);
        b[7]  = (unsigned char)me->areas;  b[8] = (unsigned char)(me->areas >> 8);
        b[9]  = (unsigned char)me->score;  b[10] = (unsigned char)((unsigned int)me->score >> 8);
        b[11] = (unsigned char)((unsigned int)me->score >> 16);
        b[12] = (unsigned char)((unsigned int)me->score >> 24);
        b[13] = (unsigned char)((Pc_Rando_CurrentMapIdx() == MapIdx_MAP7_S03) ? 1 : 0);
        ShSession_SendGame(SHNET_MSG_S_CTRL, b, (int)sizeof(b), 0, 1);
        s_scoreMs = now;
    }
}
