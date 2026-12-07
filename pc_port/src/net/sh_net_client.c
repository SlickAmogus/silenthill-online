/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_net_client.c - Silent Hill Online protocol client.
 *
 * Owns the socket, the connection state machine and every byte of the wire
 * protocol. Includes NO game header: everything here is plain C plus SDL's
 * thread primitives, which keeps the piece that can be reasoned about (and
 * broken) independently of the engine.
 *
 * Two threads, one lock:
 *
 *   WORKER  runs the loop below at ~200Hz. It is the only thread that ever
 *           touches the socket. Everything it learns lands in s_sh under
 *           s_lock.
 *   GAME    calls ShNet_PublishLocal + ShNet_PumpToGameThread once a frame
 *           (both from ShNet_GameTick). PumpToGameThread copies s_sh into
 *           s_gt, and every accessor the renderer and UI use reads s_gt with
 *           no lock — so the world-draw path never blocks on the network.
 *
 * The worker never allocates and never blocks except in getaddrinfo, which is
 * exactly why it is not on the game thread.
 *
 * The browser build has no threads. There the game thread runs one worker step
 * a frame itself (ShNet_Service), and the lock is SDL's no-op stand-in; the
 * socket is a WebSocket, so there is no getaddrinfo to block on.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

#include "sh_net.h"
#include "sh_net_platform.h"
#include "sh_net_internal.h"
#include "sh_net_session.h"
#include "sh_net_coopudp.h" /* unified co-op rides this connection */
#include "sh_build_hash.h"  /* this build's id, sent in HELLO */
#include "sh_net_steam.h"
#include "sh_net_chat_filter.h" /* names get the chat's slur mask */
#include "pc_config.h"
#include "sh_log.h"

/* How often this player's position goes out. 10Hz is the rate the ghost
 * interpolator is tuned for and costs ~2.8 kbit/s up. */
#define SHNET_STATE_MS      100
#define SHNET_PING_MS       2000
#define SHNET_HELLO_MS      1000
#define SHNET_RETRY_MS      1500
/* Retries for the two requests that expect an answer. A server started with
 * --no-memos answers a MEMO_QUERY with silence, so an unbounded retry would
 * send one every SHNET_RETRY_MS for the rest of the session. Giving up is
 * safe: both are re-armed by a map change or by the player asking. */
#define SHNET_REQ_TRIES     5
#define SHNET_TIMEOUT_MS    8000
#define SHNET_HELLO_MAX     30    /* ~30s of retries before reporting failure */

/* A ghost older than this is dropped: the other player quit, changed map, or
 * their connection died. Deliberately longer than SHNET_TIMEOUT_MS so a brief
 * packet-loss burst does not make everyone flicker out. */
#define SHNET_GHOST_STALE_MS 3000

#if defined(__EMSCRIPTEN__)
#define SHNET_INLINE_WORKER 1
#else
#define SHNET_INLINE_WORKER 0
#endif

/* Outbound commands the game thread queues for the worker. Kept as a tiny
 * ring rather than a malloc'd list so the game thread's enqueue is a memcpy
 * under the lock and can never fail in a way that matters. */
typedef struct
{
    int            kind; /* SHNET_MSG_* */
    int            a, b, c, d;
    unsigned int   u0;
    unsigned short w0, w1, w2, w3;
    short          s0;
    char           str[SHNET_CHAT_MAX]; /* LOOKUP query, WHISPER text, REPORT reason */
} ShNetCmd;

#define SHNET_CMD_RING 32
#define SHNET_CHAT_RING 16

static struct
{
    int          status;
    char         statusText[96];
    char         serverName[SHNET_SERVER_MAX];
    char         motd[SHNET_MOTD_MAX];
    unsigned int selfId;
    int          pingMs;
    int          serverFlags;
    int          tickMs;

    ShNetGhost   ghosts[SHNET_MAX_GHOSTS];
    int          ghostCount;

    ShNetMemo    memos[SHNET_MAX_MEMOS];
    int          memoCount;
    int          memoMap;      /* which map the list above belongs to */

    ShNetPeer    peers[SHNET_MAX_PEERS];
    int          peerCount;
    int          peerTotal;

    char         events[SHNET_MAX_EVENTS][SHNET_EVENT_MAX];
    int          eventHead;
    int          eventTail;

    /* Chat, both directions. Text does not fit the ShNetCmd ring, so chat gets
     * its own tiny rings; both are drained by the thread on the far side. */
    struct { int scope; char text[SHNET_CHAT_MAX]; } chatOut[SHNET_CHAT_RING];
    int          chatOutHead, chatOutTail;
    struct { int scope; unsigned int fromId; char name[SHNET_NAME_MAX];
             char text[SHNET_CHAT_MAX]; unsigned int tag, rf, token; } chatIn[SHNET_CHAT_RING];
    int          chatInHead, chatInTail;

    /* Living-world invites in (SHNET_MSG_INVITE), drained by sh_net_invite.c. */
    struct { unsigned int fromId; int action; int code; int extra; char name[SHNET_NAME_MAX]; } invIn[8];
    int          invInHead, invInTail;

    /* Social answers in: lookups and whispers, drained by sh_net_social.c. */
    ShNetLookup  lookIn[8];
    int          lookInHead, lookInTail;
    /* The leaderboard's answers: the newest of each is all anyone asks for. */
    ShNetScorePage scorePage;
    int            scorePageFresh;
    int            scoreAckReq, scoreAckTaken, scoreAckFresh;
    unsigned int   scoreAckRank, scoreAckTotal;
    ShNetWhisper pmIn[16];
    int          pmInHead, pmInTail;
    unsigned int selfTag;

    int          localValid;
    int          localMap;
    int          localChara;
    int          localFlags;
    int          localX, localY, localZ;
    short        localRotY;
    short        localHealth;
    unsigned short localAnim, localFrame;

    ShNetCmd     cmds[SHNET_CMD_RING];
    int          cmdHead, cmdTail;

    int          wantRoster;
    int          wantMemos;
    int          wantReconnect;
    /* ShNet_ApplySettings: new server/name/living-world switch, taken by the
     * worker with the reconnect so it alone ever writes s_host and friends. */
    int            applyPending;
    int            applyMasterOn;
    char           applyHost[128];
    unsigned short applyPort;
    char           applyName[SHNET_NAME_MAX];
} s_sh;

/* Game-thread-private mirror. Never touched by the worker. */
static struct
{
    int          status;
    char         statusText[96];
    char         serverName[SHNET_SERVER_MAX];
    char         motd[SHNET_MOTD_MAX];
    unsigned int selfId;
    int          pingMs;
    int          serverFlags;

    ShNetGhost   ghosts[SHNET_MAX_GHOSTS];
    int          ghostCount;
    ShNetMemo    memos[SHNET_MAX_MEMOS];
    int          memoCount;
    ShNetPeer    peers[SHNET_MAX_PEERS];
    int          peerCount;
    int          peerTotal;
} s_gt;

static SDL_mutex*  s_lock;
static SDL_Thread* s_thread;
static volatile int s_quit;
static volatile int s_workerDone; /* the worker has returned */
static int          s_inline;     /* the worker is stepped from the game thread */
/* This install's persistent id (online_uid): what memos are attributed to. */
static unsigned int s_uid;
static int          s_enabled;   /* the worker is running at all */
static int          s_masterOn;  /* the master-server half is wanted */

static char           s_host[128];
static unsigned short s_port;
static char           s_name[SHNET_NAME_MAX];
static char           s_password[64];

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void ShNet_SetStatus(int st, const char* text)
{
    s_sh.status = st;
    if (text)
    {
        SDL_strlcpy(s_sh.statusText, text, sizeof(s_sh.statusText));
    }
}

static void ShNet_PushEvent(const char* line)
{
    int next = (s_sh.eventHead + 1) % SHNET_MAX_EVENTS;
    if (next == s_sh.eventTail)
    {
        /* Full: drop the oldest. An event feed that blocks would be worse
         * than one that loses a join message. */
        s_sh.eventTail = (s_sh.eventTail + 1) % SHNET_MAX_EVENTS;
    }
    SDL_strlcpy(s_sh.events[s_sh.eventHead], line, SHNET_EVENT_MAX);
    s_sh.eventHead = next;
}

/* Strip anything that would make a name unreadable in the game's font or
 * useful to someone trying to inject control characters into a log line. */
static void ShNet_SanitizeName(char* s)
{
    int i;
    int keep = 0;
    for (i = 0; s[i]; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 32 || c > 126)
        {
            s[i] = '?';
        }
        if (s[i] != ' ')
        {
            keep = 1;
        }
    }
    if (!keep)
    {
        SDL_strlcpy(s, "Wanderer", SHNET_NAME_MAX);
    }
    /* Masked here too, not only by the server: an older server passes names
     * through as typed, and the local name is shown to its own player. */
    ShNetChat_Censor(s);
}

const char* ShNet_LocalName(void)
{
    return s_name;
}

/* ------------------------------------------------------------------ */
/* Worker: send                                                        */
/* ------------------------------------------------------------------ */

typedef struct
{
    ShNetSock*   sock;
    ShNetAddr    server;
    unsigned int session;
    unsigned int cookie;       /* from the server's CHALLENGE, echoed in HELLO */
    unsigned int lastStateMs;
    unsigned int lastPingMs;
    unsigned int lastHelloMs;
    unsigned int lastRxMs;
    unsigned int lastRosterMs;
    unsigned int lastMemoMs;
    unsigned int pingSentMs;
    int          helloTries;
    int          rosterPending;
    int          memoPending;
    int          memoPendingMap;
    int          rosterTries;
    int          memoTries;
    int          resolved;
    int          napping;      /* backing off until napUntil */
    unsigned int napUntil;
} ShNetWorker;

static ShNetWorker s_w;

static void ShNetW_Send(ShNetWorker* w, const unsigned char* buf, int len)
{
    ShNetPlat_Send(w->sock, &w->server, buf, len);
}

/* The live worker, for the unified co-op path. Set once the worker starts and
 * only ever touched from that one thread, so no synchronisation is needed. */
static ShNetWorker* s_activeW;

int ShNet_WorldConnected(void)
{
    return s_activeW && s_activeW->sock && s_sh.status == SHNET_ST_CONNECTED && s_sh.selfId != 0;
}

unsigned int ShNet_WorldSelfId(void)  { return s_sh.selfId; }
unsigned int ShNet_WorldSession(void) { return s_activeW ? s_activeW->session : 0; }

void ShNet_WorldSendCoop(const unsigned char* buf, int len)
{
    if (s_activeW && s_activeW->sock) ShNetW_Send(s_activeW, buf, len);
}

static void ShNetW_SendHello(ShNetWorker* w, int charaId)
{
    unsigned char buf[SHNET_HDR_SIZE + 128];
    int           off = SHNET_HDR_SIZE;

    ShnPutU16(buf, &off, SHNET_PROTO_VER);
    ShnPutU8(buf, &off, 0);
    ShnPutU8(buf, &off, (shn_u8)charaId);
    ShnPutU32(buf, &off, w->session);
    ShnPutStr(buf, &off, s_name, SHNET_NAME_MAX);
    ShnPutStr(buf, &off, ShBuild_Short(), SHNET_BUILD_MAX); /* exe hash: the server may allow-list it */
    ShnPutU32(buf, &off, ShnPasswordProof(s_password, w->cookie));
    ShnPutU32(buf, &off, w->cookie);
    ShnPutU32(buf, &off, s_uid);
    ShnPutU32(buf, &off, SHNET_CAP_SOCIAL | SHNET_CAP_MEMO2);

    ShnPutHeader(buf, SHNET_MSG_HELLO, (shn_u16)(off - SHNET_HDR_SIZE), w->session);
    ShNetW_Send(w, buf, off);
}

static void ShNetW_SendState(ShNetWorker* w)
{
    unsigned char buf[SHNET_HDR_SIZE + 64];
    int           off = SHNET_HDR_SIZE;
    static unsigned int seq;

    ShnPutU32(buf, &off, ++seq);
    ShnPutU8(buf, &off, (shn_u8)s_sh.localMap);
    ShnPutU8(buf, &off, (shn_u8)s_sh.localChara);
    ShnPutU8(buf, &off, (shn_u8)s_sh.localFlags);
    ShnPutU8(buf, &off, 0);
    ShnPutS32(buf, &off, s_sh.localX);
    ShnPutS32(buf, &off, s_sh.localY);
    ShnPutS32(buf, &off, s_sh.localZ);
    ShnPutS16(buf, &off, s_sh.localRotY);
    ShnPutS16(buf, &off, s_sh.localHealth);
    ShnPutU16(buf, &off, s_sh.localAnim);
    ShnPutU16(buf, &off, s_sh.localFrame);

    ShnPutHeader(buf, SHNET_MSG_STATE, (shn_u16)(off - SHNET_HDR_SIZE), w->session);
    ShNetW_Send(w, buf, off);
}

static void ShNetW_SendPing(ShNetWorker* w, unsigned int now)
{
    unsigned char buf[SHNET_HDR_SIZE + 8];
    int           off = SHNET_HDR_SIZE;
    w->pingSentMs = now;
    ShnPutU32(buf, &off, now);
    /* The round trip the last PONG measured, for the server's log; an older
     * server reads only the first word. */
    ShnPutU32(buf, &off, (unsigned int)(s_sh.pingMs > 0 ? s_sh.pingMs : 0));
    ShnPutHeader(buf, SHNET_MSG_PING, (shn_u16)(off - SHNET_HDR_SIZE), w->session);
    ShNetW_Send(w, buf, off);
}

static void ShNetW_SendSimple(ShNetWorker* w, int type)
{
    unsigned char buf[SHNET_HDR_SIZE];
    ShnPutHeader(buf, (shn_u8)type, 0, w->session);
    ShNetW_Send(w, buf, SHNET_HDR_SIZE);
}

static void ShNetW_SendMemoQuery(ShNetWorker* w, int mapIdx)
{
    unsigned char buf[SHNET_HDR_SIZE + 8];
    int           off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)mapIdx);
    ShnPutU8(buf, &off, 0xFF); /* every kind */
    ShnPutU16(buf, &off, 0);
    ShnPutU32(buf, &off, 0);
    ShnPutHeader(buf, SHNET_MSG_MEMO_QUERY, (shn_u16)(off - SHNET_HDR_SIZE), w->session);
    ShNetW_Send(w, buf, off);
}

static void ShNetW_SendCmd(ShNetWorker* w, const ShNetCmd* c)
{
    unsigned char buf[SHNET_HDR_SIZE + 8 + SHNET_CHAT_MAX];
    int           off = SHNET_HDR_SIZE;

    switch (c->kind)
    {
    case SHNET_MSG_LOOKUP:
        ShnPutU16(buf, &off, c->w0);                /* request id */
        ShnPutU16(buf, &off, 0);
        ShnPutStr(buf, &off, c->str, SHNET_QUERY_MAX);
        break;

    case SHNET_MSG_SCORE_SUBMIT:
    {
        unsigned int seconds = 0, cfg = 0;
        sscanf(c->str, "%u %u", &seconds, &cfg);    /* the two that had no field of their own */
        ShnPutU16(buf, &off, c->w0);                /* request id */
        ShnPutU8(buf, &off, (shn_u8)c->a);          /* mode */
        ShnPutU8(buf, &off, (shn_u8)c->b);          /* players */
        ShnPutU32(buf, &off, c->u0);                /* seed */
        ShnPutS32(buf, &off, c->c);                 /* score */
        ShnPutS32(buf, &off, c->d);                 /* team */
        ShnPutU32(buf, &off, seconds);
        ShnPutU16(buf, &off, c->w1);                /* kills */
        ShnPutU16(buf, &off, c->w2);                /* items */
        ShnPutU16(buf, &off, c->w3);                /* areas */
        ShnPutU16(buf, &off, (shn_u16)c->s0);       /* flags */
        ShnPutU32(buf, &off, cfg);
        break;
    }

    case SHNET_MSG_SCORE_LIST_REQ:
        ShnPutU16(buf, &off, c->w0);
        ShnPutU8(buf, &off, (shn_u8)c->a);          /* board */
        ShnPutU8(buf, &off, (shn_u8)c->b);          /* page */
        break;

    case SHNET_MSG_WHISPER:
        ShnPutU32(buf, &off, c->u0);
        ShnPutStr(buf, &off, c->str, SHNET_CHAT_MAX);
        break;

    case SHNET_MSG_REPORT:
        ShnPutU32(buf, &off, c->u0);
        ShnPutStr(buf, &off, c->str, SHNET_REPORT_MAX);
        break;

    case SHNET_MSG_MEMO_PLACE:
        ShnPutU8(buf, &off, (shn_u8)c->a);          /* kind */
        ShnPutU8(buf, &off, (shn_u8)c->b);          /* mapIdx */
        ShnPutU16(buf, &off, c->w0);                /* phraseA */
        ShnPutU16(buf, &off, c->w1);                /* wordA */
        ShnPutU16(buf, &off, c->w2);                /* phraseB */
        ShnPutU16(buf, &off, c->w3);                /* wordB */
        ShnPutU16(buf, &off, 0);
        ShnPutS32(buf, &off, c->c);
        ShnPutS32(buf, &off, c->d);
        ShnPutS32(buf, &off, (shn_s32)c->u0);
        ShnPutS16(buf, &off, c->s0);
        ShnPutU16(buf, &off, 0);
        if (c->a == SHNET_MARK_MEMO && c->w1 == SHNET_MEMO_NONE)
        {
            ShnPutStr(buf, &off, c->str, SHNET_MEMO_TEXT_MAX); /* the typed word */
        }
        break;

    case SHNET_MSG_ADMIN:
    {
        /* Made here, at the send, from the session this very datagram goes
         * out on: a proof for any other session is refused. */
        const unsigned long long proof =
            ShnAdminProof(g_PcConfig.onlineAdminKey, w->session, s_sh.selfId, c->a, c->u0);
        ShnPutU8(buf, &off, (shn_u8)c->a);
        ShnPutU8(buf, &off, 0);
        ShnPutU16(buf, &off, 0);
        ShnPutU32(buf, &off, c->u0);
        ShnPutU32(buf, &off, (shn_u32)(proof & 0xFFFFFFFFu));
        ShnPutU32(buf, &off, (shn_u32)(proof >> 32));
        break;
    }

    case SHNET_MSG_MEMO_RATE:
        ShnPutU32(buf, &off, c->u0);
        ShnPutU8(buf, &off, (shn_u8)(signed char)c->a);
        ShnPutU8(buf, &off, 0);
        ShnPutU16(buf, &off, 0);
        break;

    case SHNET_MSG_INVITE:
        ShnPutU32(buf, &off, c->u0);                /* to */
        ShnPutU8(buf, &off, (shn_u8)c->a);          /* SHNET_INV_* */
        ShnPutU8(buf, &off, (shn_u8)c->b);          /* seats on a yes, SHNET_INVJ_* on a JOIN */
        ShnPutU16(buf, &off, c->w0);                /* room code (JOIN) */
        break;

    default:
        return;
    }

    ShnPutHeader(buf, (shn_u8)c->kind, (shn_u16)(off - SHNET_HDR_SIZE), w->session);
    ShNetW_Send(w, buf, off);
}

static void ShNetW_SendChat(ShNetWorker* w, int scope, const char* text)
{
    unsigned char buf[SHNET_HDR_SIZE + 4 + SHNET_CHAT_MAX];
    int           off = SHNET_HDR_SIZE;

    ShnPutU8(buf, &off, (shn_u8)scope);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutStr(buf, &off, text, SHNET_CHAT_MAX);
    ShnPutHeader(buf, SHNET_MSG_CHAT_SAY, (shn_u16)(off - SHNET_HDR_SIZE), w->session);
    ShNetW_Send(w, buf, off);
}

/* ------------------------------------------------------------------ */
/* Worker: receive                                                     */
/* ------------------------------------------------------------------ */

/* Fold a snapshot entry into the ghost table, preserving the previous sample
 * so the renderer has two points to walk between. */
static void ShNetW_GhostUpdate(unsigned int playerId, int charaId, int flags,
                               int x, int y, int z, short rotY,
                               unsigned short anim, unsigned short frame,
                               unsigned int now)
{
    int i;
    ShNetGhost* g = NULL;

    /* The renderer's distance tests subtract these from our position. */
    if (x > SHNET_COORD_MAX) x = SHNET_COORD_MAX; else if (x < -SHNET_COORD_MAX) x = -SHNET_COORD_MAX;
    if (y > SHNET_COORD_MAX) y = SHNET_COORD_MAX; else if (y < -SHNET_COORD_MAX) y = -SHNET_COORD_MAX;
    if (z > SHNET_COORD_MAX) z = SHNET_COORD_MAX; else if (z < -SHNET_COORD_MAX) z = -SHNET_COORD_MAX;

    for (i = 0; i < s_sh.ghostCount; i++)
    {
        if (s_sh.ghosts[i].playerId == playerId)
        {
            g = &s_sh.ghosts[i];
            break;
        }
    }

    if (!g)
    {
        if (s_sh.ghostCount >= SHNET_MAX_GHOSTS)
        {
            /* The server sends the nearest peers first, so one this snapshot
             * did not refresh is farther than every peer it carries: give its
             * slot to the newcomer instead of making them wait out the stale
             * timer. */
            int victim = -1;
            for (i = 0; i < s_sh.ghostCount; i++)
            {
                if (s_sh.ghosts[i].curMs != now &&
                    (victim < 0 || s_sh.ghosts[i].curMs < s_sh.ghosts[victim].curMs))
                {
                    victim = i;
                }
            }
            if (victim < 0)
            {
                return;
            }
            s_sh.ghosts[victim] = s_sh.ghosts[s_sh.ghostCount - 1];
            s_sh.ghostCount--;
        }
        g = &s_sh.ghosts[s_sh.ghostCount++];
        memset(g, 0, sizeof(*g));
        g->playerId = playerId;
        SH_DBG("[NET] player %u appeared on this map at (%d.%03d, %d.%03d) - %d ghost(s) here",
               playerId, x >> 12, ((x & 0xFFF) * 1000) >> 12,
               z >> 12, ((z & 0xFFF) * 1000) >> 12, s_sh.ghostCount);
        /* First sight: both samples are the same point, so the ghost appears
         * standing still rather than sliding in from the origin. */
        g->prevX    = x;
        g->prevY    = y;
        g->prevZ    = z;
        g->prevRotY = rotY;
        g->prevMs   = now;
        SDL_strlcpy(g->name, "?", SHNET_NAME_MAX);
    }
    else
    {
        g->prevX    = g->curX;
        g->prevY    = g->curY;
        g->prevZ    = g->curZ;
        g->prevRotY = g->curRotY;
        g->prevMs   = g->curMs;
    }

    g->charaId   = charaId;
    g->flags     = flags;
    g->curX      = x;
    g->curY      = y;
    g->curZ      = z;
    g->curRotY   = rotY;
    g->curMs     = now;
    g->animIdx   = anim;
    g->animFrame = frame;
}

static void ShNetW_GhostExpire(unsigned int now)
{
    int i = 0;
    while (i < s_sh.ghostCount)
    {
        if (now - s_sh.ghosts[i].curMs > SHNET_GHOST_STALE_MS)
        {
            SH_DBG("[NET] player %u left this map (%d ghost(s) here)",
                   s_sh.ghosts[i].playerId, s_sh.ghostCount - 1);
            s_sh.ghosts[i] = s_sh.ghosts[s_sh.ghostCount - 1];
            s_sh.ghostCount--;
        }
        else
        {
            i++;
        }
    }
}

/* Roster names are the only place a ghost's name can come from — SNAPSHOT
 * carries ids only, so that a busy map's position feed stays small. */
static void ShNetW_NameGhosts(void)
{
    int i, j;
    for (i = 0; i < s_sh.ghostCount; i++)
    {
        for (j = 0; j < s_sh.peerCount; j++)
        {
            if (s_sh.peers[j].playerId == s_sh.ghosts[i].playerId)
            {
                SDL_strlcpy(s_sh.ghosts[i].name, s_sh.peers[j].name, SHNET_NAME_MAX);
                s_sh.ghosts[i].tag   = s_sh.peers[j].tag;
                s_sh.ghosts[i].rf    = s_sh.peers[j].rf;
                s_sh.ghosts[i].token = s_sh.peers[j].token;
                break;
            }
        }
    }
}

static void ShNetW_HandleWelcome(ShNetWorker* w, const unsigned char* p, int len)
{
    int off = 0;
    if (len < 4 + 4 + 2 + 2 + 2 + 2 + SHNET_SERVER_MAX + SHNET_MOTD_MAX)
    {
        return;
    }
    w->session     = ShnGetU32(p, &off);
    s_sh.selfId    = ShnGetU32(p, &off);
    (void)ShnGetU16(p, &off);
    s_sh.tickMs    = (int)ShnGetU16(p, &off);
    (void)ShnGetU16(p, &off);
    s_sh.serverFlags = (int)ShnGetU16(p, &off);
    ShnGetStr(p, &off, SHNET_SERVER_MAX, s_sh.serverName, sizeof(s_sh.serverName));
    ShnGetStr(p, &off, SHNET_MOTD_MAX, s_sh.motd, sizeof(s_sh.motd));
    s_sh.selfTag = (len >= off + 4) ? ShnGetU16(p, &off) : 0;
    ShnSanitizeText(s_sh.serverName);
    ShnSanitizeText(s_sh.motd);

    if (s_sh.tickMs < 33)  s_sh.tickMs = 33;
    if (s_sh.tickMs > 1000) s_sh.tickMs = 1000;
    /* A rejoin after a stall would otherwise report the round trip measured
     * across that stall as this session's first ping. */
    s_sh.pingMs = 0;

    ShNet_SetStatus(SHNET_ST_CONNECTED, s_sh.serverName);
    w->helloTries = 0;
    SH_DBG("[NET] connected to \"%s\" as id %u (tick %dms, flags 0x%X)",
           s_sh.serverName, s_sh.selfId, s_sh.tickMs, s_sh.serverFlags);
    if (s_sh.motd[0])
    {
        SH_DBG("[NET] motd: %s", s_sh.motd);
    }

    /* A reconnect must not inherit the old map's markers or a roster of
     * players who have since left. */
    s_sh.ghostCount = 0;
    s_sh.memoCount  = 0;
    s_sh.memoMap    = -1;
    s_sh.peerCount  = 0;
    s_sh.wantMemos  = 1;
    s_sh.wantRoster = 1;
}

static void ShNetW_HandleSnapshot(const unsigned char* p, int len, unsigned int now)
{
    int off = 0;
    int count;
    int i;

    if (len < 8)
    {
        return;
    }
    (void)ShnGetU32(p, &off); /* server clock, reserved for lag compensation */
    count = (int)ShnGetU16(p, &off);
    (void)ShnGetU16(p, &off);

    if (count < 0 || count > SHNET_SNAP_MAX ||
        8 + count * SHNET_SNAP_ENTRY > len)
    {
        return;
    }

    for (i = 0; i < count; i++)
    {
        unsigned int   id    = ShnGetU32(p, &off);
        int            chara = (int)ShnGetU8(p, &off);
        int            flags = (int)ShnGetU8(p, &off);
        int            x     = ShnGetS32(p, &off);
        int            y     = ShnGetS32(p, &off);
        int            z     = ShnGetS32(p, &off);
        short          rotY  = ShnGetS16(p, &off);
        unsigned short anim  = ShnGetU16(p, &off);
        unsigned short frame = ShnGetU16(p, &off);

        if (id == s_sh.selfId)
        {
            continue;
        }
        ShNetW_GhostUpdate(id, chara, flags, x, y, z, rotY, anim, frame, now);
    }
    ShNetW_GhostExpire(now);
    ShNetW_NameGhosts();
}

static void ShNetW_HandleRoster(ShNetWorker* w, const unsigned char* p, int len)
{
    int off = 0;
    int total, count, first, i, entry;

    if (len < 8)
    {
        return;
    }
    total = (int)ShnGetU16(p, &off);
    count = (int)ShnGetU16(p, &off);
    first = (int)ShnGetU16(p, &off);
    /* A server that read our caps says how long its entries are. */
    entry = (int)ShnGetU16(p, &off);
    if (entry != SHNET_ROSTER_ENTRY_SOCIAL) entry = SHNET_ROSTER_ENTRY;

    if (count < 0 || count > (SHNET_MAX_PAYLOAD - 8) / SHNET_ROSTER_ENTRY ||
        8 + count * entry > len)
    {
        return;
    }

    s_sh.peerTotal = total;
    /* first == 0 starts a fresh listing; later pages append. */
    if (first == 0)
    {
        s_sh.peerCount = 0;
    }

    for (i = 0; i < count; i++)
    {
        ShNetPeer tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.playerId  = ShnGetU32(p, &off);
        tmp.mapIdx    = (int)ShnGetU8(p, &off);
        tmp.charaId   = (int)ShnGetU8(p, &off);
        tmp.flags     = (int)ShnGetU8(p, &off);
        (void)ShnGetU8(p, &off);
        tmp.pingMs    = (int)ShnGetU16(p, &off);
        tmp.uptimeMin = (int)ShnGetU16(p, &off);
        ShnGetStr(p, &off, SHNET_NAME_MAX, tmp.name, SHNET_NAME_MAX);
        ShNet_SanitizeName(tmp.name);
        if (entry == SHNET_ROSTER_ENTRY_SOCIAL)
        {
            tmp.tag   = ShnGetU16(p, &off);
            tmp.rf    = ShnGetU8(p, &off);
            (void)ShnGetU8(p, &off);
            tmp.token = ShnGetU32(p, &off);
        }

        if (s_sh.peerCount < SHNET_MAX_PEERS)
        {
            s_sh.peers[s_sh.peerCount++] = tmp;
        }
    }
    w->rosterPending = 0;
    ShNetW_NameGhosts();
}

static void ShNetW_HandleMemoList(ShNetWorker* w, const unsigned char* p, int len)
{
    int off = 0;
    int mapIdx, count, i;
    int entryLen, named;

    if (len < 8)
    {
        return;
    }
    mapIdx = (int)ShnGetU8(p, &off);
    (void)ShnGetU8(p, &off);
    count = (int)ShnGetU16(p, &off);
    (void)ShnGetU32(p, &off);

    if (count < 0 || count > SHNET_MEMO_MAX ||
        8 + count * SHNET_MEMO_ENTRY > len)
    {
        return;
    }
    /* A newer server appends the author's name to every entry. */
    entryLen = (count > 0) ? (len - 8) / count : SHNET_MEMO_ENTRY;
    named    = entryLen >= SHNET_MEMO_ENTRY_NAMED;

    /* A list for a map the player has already left is stale by definition. */
    if (mapIdx != s_sh.localMap)
    {
        w->memoPending = 0;
        return;
    }

    if (s_sh.memoMap != mapIdx)
    {
        s_sh.memoCount = 0;
        s_sh.memoMap   = mapIdx;
    }

    for (i = 0; i < count; i++)
    {
        ShNetMemo m;
        int       j;
        int       dup = 0;
        const int start = off;
        char      wire[SHNET_NAME_MAX];

        wire[0] = '\0';
        memset(&m, 0, sizeof(m));
        m.memoId  = ShnGetU32(p, &off);
        m.ownerId = ShnGetU32(p, &off);
        m.kind    = (int)ShnGetU8(p, &off);
        m.mapIdx  = (int)ShnGetU8(p, &off);
        m.rating  = ShnGetS16(p, &off);
        m.phraseA = ShnGetU16(p, &off);
        m.wordA   = ShnGetU16(p, &off);
        m.phraseB = ShnGetU16(p, &off);
        m.wordB   = ShnGetU16(p, &off);
        m.x       = ShnGetS32(p, &off);
        m.y       = ShnGetS32(p, &off);
        m.z       = ShnGetS32(p, &off);
        m.rotY    = ShnGetS16(p, &off);
        if (named)
        {
            ShnGetStr(p, &off, SHNET_NAME_MAX, wire, SHNET_NAME_MAX);
        }
        if (entryLen >= SHNET_MEMO_ENTRY_V2)
        {
            m.likes    = ShnGetU16(p, &off);
            m.dislikes = ShnGetU16(p, &off);
            m.mine     = (signed char)ShnGetU8(p, &off);
            (void)ShnGetU8(p, &off);
            ShnGetStr(p, &off, SHNET_MEMO_TEXT_MAX, m.text, SHNET_MEMO_TEXT_MAX);
            /* The server masked it; this is for a server that did not. */
            ShNet_SanitizeName(m.text);
            ShNetChat_Censor(m.text);
        }
        off = start + entryLen;

        /* Ours by this install's id (or the session's, for an old server);
         * otherwise the name the server recorded when it was left, and for
         * an old server the roster, the way ghosts are named. */
        if (m.ownerId == s_uid || (!named && m.ownerId == s_sh.selfId))
        {
            SDL_strlcpy(m.owner, s_name, SHNET_NAME_MAX);
            m.own = 1;
        }
        else if (wire[0])
        {
            SDL_strlcpy(m.owner, wire, SHNET_NAME_MAX);
        }
        else
        {
            for (j = 0; j < s_sh.peerCount; j++)
            {
                if (s_sh.peers[j].playerId == m.ownerId)
                {
                    SDL_strlcpy(m.owner, s_sh.peers[j].name, SHNET_NAME_MAX);
                    break;
                }
            }
        }

        for (j = 0; j < s_sh.memoCount; j++)
        {
            if (s_sh.memos[j].memoId == m.memoId)
            {
                /* The server's table of votes forgets in time and this game
                 * does not: a vote cast this session stays cast. */
                if (!m.mine) m.mine = s_sh.memos[j].mine;
                s_sh.memos[j] = m;
                dup = 1;
                break;
            }
        }
        if (!dup && s_sh.memoCount < SHNET_MAX_MEMOS)
        {
            s_sh.memos[s_sh.memoCount++] = m;
        }
    }
    w->memoPending = 0;
}

/* A marker left the map while we stand on it: its days ran out, an admin
 * took it down, or its owner's newer one replaced it. */
static void ShNetW_HandleMemoGone(const unsigned char* p, int len)
{
    int          off = 0, j;
    unsigned int id;

    if (len < 8)
    {
        return;
    }
    id = ShnGetU32(p, &off);
    for (j = 0; j < s_sh.memoCount; j++)
    {
        if (s_sh.memos[j].memoId == id)
        {
            s_sh.memos[j] = s_sh.memos[--s_sh.memoCount];
            return;
        }
    }
}

static void ShNetW_HandleEvent(const unsigned char* p, int len)
{
    int  off = 0;
    char text[SHNET_EVENT_MAX];
    int  kind;

    if (len < 8 + SHNET_EVENT_MAX)
    {
        return;
    }
    kind = (int)ShnGetU8(p, &off);
    (void)ShnGetU8(p, &off);
    (void)ShnGetU16(p, &off);
    (void)ShnGetU32(p, &off);
    ShnGetStr(p, &off, SHNET_EVENT_MAX, text, sizeof(text));
    ShNet_SanitizeName(text);
    if ((kind == SHNET_EV_JOIN || kind == SHNET_EV_LEAVE) && g_PcConfig.onlineJoinsHidden)
    {
        return;
    }
    ShNet_PushEvent(text);
}

static void ShNetW_HandleReject(const unsigned char* p, int len)
{
    int  off = 0;
    char text[SHNET_REJECT_MAX];
    int  reason;

    if (len < 4 + SHNET_REJECT_MAX)
    {
        return;
    }
    reason = (int)ShnGetU8(p, &off);
    (void)ShnGetU8(p, &off);
    (void)ShnGetU16(p, &off);
    ShnGetStr(p, &off, SHNET_REJECT_MAX, text, sizeof(text));
    ShNet_SanitizeName(text);

    ShNet_SetStatus(SHNET_ST_REJECTED, text[0] ? text : "Refused by server");
    SH_DBG("[NET] rejected (reason %d): %s", reason, text);
}

static void ShNetW_Receive(ShNetWorker* w, unsigned int now)
{
    unsigned char buf[SHNET_MTU];
    ShNetAddr     from;
    int           budget = 64;

    while (budget-- > 0)
    {
        shn_u8       type;
        shn_u16      payLen;
        shn_u32      session;
        const unsigned char* pay;
        int          n = ShNetPlat_Recv(w->sock, &from, buf, (int)sizeof(buf));

        if (n <= 0)
        {
            break;
        }
        if (!ShnParseHeader(buf, n, &type, &payLen, &session))
        {
            continue;
        }
        /* Everything must come from the server this client is talking to.
         * Without this a third party who guesses the ephemeral port could
         * inject ghosts and memos. */
        if (!ShNetPlat_AddrEqual(&from, &w->server))
        {
            continue;
        }
        /* Once admitted, everything the server sends us carries our session;
         * a datagram spoofed from the server's address without it is not
         * from the server. */
        if (w->session != 0 && session != w->session &&
            type != SHNET_MSG_WELCOME && type != SHNET_MSG_REJECT && type != SHNET_MSG_CHALLENGE)
        {
            continue;
        }
        if (type == SHNET_MSG_CHALLENGE)
        {
            if (payLen >= 4)
            {
                int co = 0;
                w->cookie      = ShnGetU32(buf + SHNET_HDR_SIZE, &co);
                w->lastHelloMs = 0; /* answer it now, not on the next retry tick */
            }
            continue;
        }

        pay        = buf + SHNET_HDR_SIZE;
        w->lastRxMs = now;

        SDL_LockMutex(s_lock);
        switch (type)
        {
        case SHNET_MSG_WELCOME:
            ShNetW_HandleWelcome(w, pay, (int)payLen);
            break;
        case SHNET_MSG_REJECT:
            ShNetW_HandleReject(pay, (int)payLen);
            break;
        case SHNET_MSG_PONG:
            if (payLen >= 8)
            {
                int off = 0;
                unsigned int echoed = ShnGetU32(pay, &off);
                s_sh.pingMs = (int)(now - echoed);
                if (s_sh.pingMs < 0)   s_sh.pingMs = 0;
                if (s_sh.pingMs > 9999) s_sh.pingMs = 9999;
            }
            break;
        case SHNET_MSG_SNAPSHOT:
            ShNetW_HandleSnapshot(pay, (int)payLen, now);
            break;
        case SHNET_MSG_ROSTER:
            ShNetW_HandleRoster(w, pay, (int)payLen);
            break;
        case SHNET_MSG_MEMO_LIST:
            ShNetW_HandleMemoList(w, pay, (int)payLen);
            break;
        case SHNET_MSG_MEMO_ACK:
            /* The placement landed; the next MEMO_LIST carries it back with a
             * server-assigned id, so nothing to do but stop retrying. */
            s_sh.wantMemos = 1;
            break;
        case SHNET_MSG_MEMO_GONE:
            ShNetW_HandleMemoGone(pay, (int)payLen);
            break;
        case SHNET_MSG_EVENT:
            ShNetW_HandleEvent(pay, (int)payLen);
            break;
        case SHNET_MSG_INVITE:
            if (payLen >= 8 + SHNET_NAME_MAX)
            {
                int off  = 0;
                int next = (s_sh.invInHead + 1) % 8;
                if (next == s_sh.invInTail)
                {
                    s_sh.invInTail = (s_sh.invInTail + 1) % 8;
                }
                s_sh.invIn[s_sh.invInHead].fromId = ShnGetU32(pay, &off);
                s_sh.invIn[s_sh.invInHead].action = (int)ShnGetU8(pay, &off);
                s_sh.invIn[s_sh.invInHead].extra  = (int)ShnGetU8(pay, &off);
                s_sh.invIn[s_sh.invInHead].code   = (int)ShnGetU16(pay, &off);
                ShnGetStr(pay, &off, SHNET_NAME_MAX, s_sh.invIn[s_sh.invInHead].name, SHNET_NAME_MAX);
                ShNet_SanitizeName(s_sh.invIn[s_sh.invInHead].name);
                s_sh.invInHead = next;
            }
            break;
        case SHNET_MSG_CHAT_MSG:
            if (payLen >= 8 + SHNET_NAME_MAX + SHNET_CHAT_MAX)
            {
                int          off   = 0;
                int          scope = (int)ShnGetU8(pay, &off);
                unsigned int fromId;
                int          next  = (s_sh.chatInHead + 1) % SHNET_CHAT_RING;
                (void)ShnGetU8(pay, &off);
                (void)ShnGetU16(pay, &off);
                fromId = ShnGetU32(pay, &off);
                if (next == s_sh.chatInTail)
                {
                    s_sh.chatInTail = (s_sh.chatInTail + 1) % SHNET_CHAT_RING;
                }
                s_sh.chatIn[s_sh.chatInHead].scope  = scope;
                s_sh.chatIn[s_sh.chatInHead].fromId = fromId;
                ShnGetStr(pay, &off, SHNET_NAME_MAX, s_sh.chatIn[s_sh.chatInHead].name, SHNET_NAME_MAX);
                ShnGetStr(pay, &off, SHNET_CHAT_MAX, s_sh.chatIn[s_sh.chatInHead].text, SHNET_CHAT_MAX);
                ShnSanitizeText(s_sh.chatIn[s_sh.chatInHead].text);
                ShNet_SanitizeName(s_sh.chatIn[s_sh.chatInHead].name);
                s_sh.chatIn[s_sh.chatInHead].tag = s_sh.chatIn[s_sh.chatInHead].rf = s_sh.chatIn[s_sh.chatInHead].token = 0;
                if (payLen >= off + 8)
                {
                    s_sh.chatIn[s_sh.chatInHead].tag   = ShnGetU16(pay, &off);
                    s_sh.chatIn[s_sh.chatInHead].rf    = ShnGetU8(pay, &off);
                    (void)ShnGetU8(pay, &off);
                    s_sh.chatIn[s_sh.chatInHead].token = ShnGetU32(pay, &off);
                }
                s_sh.chatInHead = next;
            }
            break;
        case SHNET_MSG_SCORE_ACK:
            if (payLen >= 12)
            {
                int off = 0;
                s_sh.scoreAckReq   = ShnGetU16(pay, &off);
                s_sh.scoreAckTaken = ShnGetU8(pay, &off);
                off++;
                s_sh.scoreAckRank  = ShnGetU32(pay, &off);
                s_sh.scoreAckTotal = ShnGetU32(pay, &off);
                s_sh.scoreAckFresh = 1;
            }
            break;
        case SHNET_MSG_SCORE_LIST:
            if (payLen >= 10)
            {
                int             off = 0, i;
                ShNetScorePage* sp  = &s_sh.scorePage;
                memset(sp, 0, sizeof(*sp));
                sp->req   = ShnGetU16(pay, &off);
                sp->board = ShnGetU8(pay, &off);
                sp->page  = ShnGetU8(pay, &off);
                sp->more  = ShnGetU8(pay, &off);
                sp->count = ShnGetU8(pay, &off);
                sp->total = ShnGetU32(pay, &off);
                if (sp->count > SHNET_SCORES_PER_PAGE) sp->count = SHNET_SCORES_PER_PAGE;
                if (payLen < 10 + sp->count * SHNET_SCORE_ENTRY) sp->count = (payLen - 10) / SHNET_SCORE_ENTRY;
                for (i = 0; i < sp->count; i++)
                {
                    ShNetScoreRow* r = &sp->rows[i];
                    ShnGetStr(pay, &off, SHNET_NAME_MAX, r->name, SHNET_NAME_MAX);
                    ShNet_SanitizeName(r->name);
                    r->score    = ShnGetS32(pay, &off);
                    r->team     = ShnGetS32(pay, &off);
                    r->seed     = ShnGetU32(pay, &off);
                    r->seconds  = ShnGetU32(pay, &off);
                    r->players  = ShnGetU8(pay, &off);
                    off += 3;
                    r->unixTime = ShnGetU32(pay, &off);
                }
                s_sh.scorePageFresh = 1;
            }
            break;
        case SHNET_MSG_LOOKUP:
            if (payLen >= 4 + SHNET_LOOKUP_ENTRY)
            {
                int          off  = 0;
                int          next = (s_sh.lookInHead + 1) % 8;
                ShNetLookup* l    = &s_sh.lookIn[s_sh.lookInHead];
                if (next == s_sh.lookInTail) s_sh.lookInTail = (s_sh.lookInTail + 1) % 8;
                memset(l, 0, sizeof(*l));
                l->req      = ShnGetU16(pay, &off);
                l->status   = ShnGetU8(pay, &off);
                l->matches  = ShnGetU8(pay, &off);
                l->playerId = ShnGetU32(pay, &off);
                l->tag      = ShnGetU16(pay, &off);
                l->rf       = ShnGetU8(pay, &off);
                l->mapIdx   = ShnGetU8(pay, &off);
                if (l->mapIdx == 0xFF) l->mapIdx = -1;
                l->token    = ShnGetU32(pay, &off);
                ShnGetStr(pay, &off, SHNET_NAME_MAX, l->name, SHNET_NAME_MAX);
                ShNet_SanitizeName(l->name);
                l->room     = ShnGetU16(pay, &off);
                l->roomCount = ShnGetU8(pay, &off);
                l->roomMax  = ShnGetU8(pay, &off);
                s_sh.lookInHead = next;
            }
            break;
        case SHNET_MSG_WHISPER:
            if (payLen >= 12 + SHNET_NAME_MAX + SHNET_CHAT_MAX)
            {
                int           off  = 0;
                int           next = (s_sh.pmInHead + 1) % 16;
                ShNetWhisper* m    = &s_sh.pmIn[s_sh.pmInHead];
                if (next == s_sh.pmInTail) s_sh.pmInTail = (s_sh.pmInTail + 1) % 16;
                m->otherId = ShnGetU32(pay, &off);
                m->tag     = ShnGetU16(pay, &off);
                m->dir     = ShnGetU8(pay, &off);
                m->rf      = ShnGetU8(pay, &off);
                m->token   = ShnGetU32(pay, &off);
                ShnGetStr(pay, &off, SHNET_NAME_MAX, m->name, SHNET_NAME_MAX);
                ShnGetStr(pay, &off, SHNET_CHAT_MAX, m->text, SHNET_CHAT_MAX);
                ShNet_SanitizeName(m->name);
                ShnSanitizeText(m->text);
                s_sh.pmInHead = next;
            }
            break;
        case SHNET_MSG_ROOM_JOINED:
        case SHNET_MSG_ROOM_ROSTER:
        case SHNET_MSG_ROOM_REJECT:
        case SHNET_MSG_ROOM_LIST:
        case SHNET_MSG_COOP_RELAY:
            /* Unified co-op: the room/relay half of this connection, handed to
             * the co-op client that is riding this link. */
            CoopUdp_OnWorldPacket((int)type, pay, (int)payLen);
            break;
        default:
            break;
        }
        SDL_UnlockMutex(s_lock);
    }
}

/* ------------------------------------------------------------------ */
/* Worker loop                                                         */
/* ------------------------------------------------------------------ */

/* A back-off served across steps rather than slept: the browser build steps
 * the worker on the game thread, which must never stall. */
static void ShNetW_Nap(ShNetWorker* w, unsigned int ms)
{
    w->napping  = 1;
    w->napUntil = ShNetPlat_Millis() + ms;
}

static int ShNetW_Begin(ShNetWorker* w)
{
    memset(w, 0, sizeof(*w));
    s_activeW = w;

    if (!ShNetPlat_Init())
    {
        SDL_LockMutex(s_lock);
        ShNet_SetStatus(SHNET_ST_REJECTED, "Socket layer unavailable");
        SDL_UnlockMutex(s_lock);
        return 0;
    }

    if (s_masterOn)
    {
        w->sock = ShNetPlat_Open();
        if (!w->sock)
        {
            SDL_LockMutex(s_lock);
            ShNet_SetStatus(SHNET_ST_REJECTED, "Could not open a UDP socket");
            SDL_UnlockMutex(s_lock);
            ShNetPlat_Shutdown();
            return 0;
        }
    }

    /* Steam is brought up on THIS thread and used from nowhere else. */
    ShSession_Init();

    /* Prefer the Steam persona for the name others see, so a Steam player shows
     * up as their real handle rather than the config default. Done here, on the
     * worker, after Steam is up and BEFORE the first HELLO carries the name. */
    if (!g_PcConfig.onlineName[0] && ShSteam_Available() && ShSteam_PersonaName()[0])
    {
        SDL_strlcpy(s_name, ShSteam_PersonaName(), sizeof(s_name));
        ShNet_SanitizeName(s_name);
    }

    return 1;
}

/* One pass of the worker loop. Never sleeps. */
static void ShNetW_Step(ShNetWorker* w)
{
    {
        unsigned int now = ShNetPlat_Millis();
        int          st;
        int          reconnect;
        int          chara;

        if (w->napping)
        {
            if ((int)(now - w->napUntil) < 0 && !s_sh.wantReconnect)
            {
                return;
            }
            w->napping = 0;
        }

        SDL_LockMutex(s_lock);
        reconnect = s_sh.wantReconnect;
        s_sh.wantReconnect = 0;
        if (reconnect && s_sh.applyPending)
        {
            s_sh.applyPending = 0;
            SDL_strlcpy(s_host, s_sh.applyHost, sizeof(s_host));
            s_port = s_sh.applyPort;
            SDL_strlcpy(s_name, s_sh.applyName, sizeof(s_name));
            if (w->session && w->sock && (!s_sh.applyMasterOn || s_masterOn))
            {
                /* Leaving this server (or switching off): say so now rather
                 * than leave our ghost standing for the timeout. */
                ShNetW_SendSimple(w, SHNET_MSG_BYE);
            }
            s_masterOn = s_sh.applyMasterOn;
            if (!s_masterOn)
            {
                s_sh.ghostCount = 0;
                s_sh.peerCount  = 0;
                s_sh.selfId     = 0;
                ShNet_SetStatus(SHNET_ST_OFF, "Living world off");
            }
        }
        if (reconnect && s_masterOn)
        {
            ShNet_SetStatus(SHNET_ST_RESOLVING, "Looking up server...");
        }
        chara = s_sh.localChara;
        SDL_UnlockMutex(s_lock);

        if (reconnect)
        {
            w->resolved     = 0;
            w->session    = 0;
            w->helloTries = 0;
            w->napping    = 0;
        }

        if (s_masterOn && !w->sock)
        {
            w->sock = ShNetPlat_Open();
            if (!w->sock)
            {
                SDL_LockMutex(s_lock);
                ShNet_SetStatus(SHNET_ST_REJECTED, "Could not open a UDP socket");
                SDL_UnlockMutex(s_lock);
                ShNetW_Nap(w, 5000);
                return;
            }
        }

        if (!s_masterOn)
        {
            /* Steam-session-only: no master server to talk to, but the session
             * still needs its callbacks pumped and its pings sent. */
            ShSession_Tick(now);
            return;
        }

        if (!w->resolved)
        {
            char text[128];
            if (ShNetPlat_Resolve(s_host, s_port, &w->server))
            {
                char addr[64];
                ShNetPlat_AddrToString(&w->server, addr, (int)sizeof(addr));
                w->resolved     = 1;
                w->helloTries = 0;
                w->lastHelloMs = 0;
                SDL_LockMutex(s_lock);
                SDL_snprintf(text, sizeof(text), "Connecting to %s...", addr);
                ShNet_SetStatus(SHNET_ST_CONNECTING, text);
                SDL_UnlockMutex(s_lock);
                SH_DBG("[NET] %s resolved to %s", s_host, addr);
            }
            else
            {
                SDL_LockMutex(s_lock);
                SDL_snprintf(text, sizeof(text), "Cannot resolve \"%s\"", s_host);
                ShNet_SetStatus(SHNET_ST_LOST, text);
                SDL_UnlockMutex(s_lock);
                /* A failed lookup is usually "no network yet"; retrying every
                 * few seconds costs nothing and recovers on its own. */
                ShNetW_Nap(w, 4000);
                return;
            }
        }

        SDL_LockMutex(s_lock);
        st = s_sh.status;
        SDL_UnlockMutex(s_lock);

        if (st == SHNET_ST_CONNECTING || st == SHNET_ST_LOST)
        {
            if (now - w->lastHelloMs >= SHNET_HELLO_MS)
            {
                w->lastHelloMs = now;
                if (w->helloTries < SHNET_HELLO_MAX)
                {
                    w->helloTries++;
                    ShNetW_SendHello(w, chara);
                }
                else
                {
                    SDL_LockMutex(s_lock);
                    ShNet_SetStatus(SHNET_ST_LOST, "No reply from server");
                    SDL_UnlockMutex(s_lock);
                    /* Back off rather than spinning HELLOs at a dead host. */
                    w->helloTries = 0;
                    ShNetW_Nap(w, 5000);
                    return;
                }
            }
        }
        else if (st == SHNET_ST_CONNECTED)
        {
            int  localValid;
            int  tick;
            int  wantRoster, wantMemos, memoMap;
            ShNetCmd pending[SHNET_CMD_RING];
            int  pendingCount = 0;

            SDL_LockMutex(s_lock);
            localValid = s_sh.localValid;
            tick       = s_sh.tickMs ? s_sh.tickMs : SHNET_STATE_MS;
            wantRoster = s_sh.wantRoster;
            wantMemos  = s_sh.wantMemos;
            memoMap    = s_sh.localMap;
            s_sh.wantRoster = 0;
            s_sh.wantMemos  = 0;
            while (s_sh.cmdTail != s_sh.cmdHead && pendingCount < SHNET_CMD_RING)
            {
                pending[pendingCount++] = s_sh.cmds[s_sh.cmdTail];
                s_sh.cmdTail = (s_sh.cmdTail + 1) % SHNET_CMD_RING;
            }
            SDL_UnlockMutex(s_lock);

            if (localValid && now - w->lastStateMs >= (unsigned int)tick)
            {
                w->lastStateMs = now;
                SDL_LockMutex(s_lock);
                ShNetW_SendState(w);
                SDL_UnlockMutex(s_lock);
            }

            if (now - w->lastPingMs >= SHNET_PING_MS)
            {
                w->lastPingMs = now;
                ShNetW_SendPing(w, now);
            }

            {
                int i;
                for (i = 0; i < pendingCount; i++)
                {
                    ShNetW_SendCmd(w, &pending[i]);
                }
            }

            for (;;)
            {
                int  scope;
                char line[SHNET_CHAT_MAX];
                SDL_LockMutex(s_lock);
                if (s_sh.chatOutTail == s_sh.chatOutHead)
                {
                    SDL_UnlockMutex(s_lock);
                    break;
                }
                scope = s_sh.chatOut[s_sh.chatOutTail].scope;
                SDL_strlcpy(line, s_sh.chatOut[s_sh.chatOutTail].text, sizeof(line));
                s_sh.chatOutTail = (s_sh.chatOutTail + 1) % SHNET_CHAT_RING;
                SDL_UnlockMutex(s_lock);
                ShNetW_SendChat(w, scope, line);
            }

            if (wantRoster)
            {
                w->rosterPending = 1;
                w->rosterTries   = 0;
                w->lastRosterMs  = 0;
            }
            if (w->rosterPending && now - w->lastRosterMs >= SHNET_RETRY_MS)
            {
                w->lastRosterMs = now;
                if (++w->rosterTries > SHNET_REQ_TRIES)
                {
                    w->rosterPending = 0;
                }
                else
                {
                    ShNetW_SendSimple(w, SHNET_MSG_ROSTER_REQ);
                }
            }

            if (wantMemos)
            {
                w->memoPending    = 1;
                w->memoTries      = 0;
                w->memoPendingMap = memoMap;
                w->lastMemoMs     = 0;
            }
            if (w->memoPending && now - w->lastMemoMs >= SHNET_RETRY_MS)
            {
                w->lastMemoMs = now;
                if (++w->memoTries > SHNET_REQ_TRIES)
                {
                    w->memoPending = 0;
                }
                else
                {
                    ShNetW_SendMemoQuery(w, w->memoPendingMap);
                }
            }

            if (now - w->lastRxMs > SHNET_TIMEOUT_MS)
            {
                SDL_LockMutex(s_lock);
                ShNet_SetStatus(SHNET_ST_LOST, "Lost contact, reconnecting...");
                s_sh.ghostCount = 0;
                SDL_UnlockMutex(s_lock);
                w->helloTries  = 0;
                w->lastHelloMs = 0;
                SH_DBG("[NET] timed out after %u ms of silence", now - w->lastRxMs);
            }
        }

        ShNetW_Receive(w, now);
        ShSession_Tick(now);

        /* Expire ghosts even when SNAPSHOTs have stopped, or a server that
         * went quiet would leave everyone frozen in place forever. */
        SDL_LockMutex(s_lock);
        ShNetW_GhostExpire(now);
        SDL_UnlockMutex(s_lock);
    }
}

static void ShNetW_End(ShNetWorker* w)
{
    SH_DBG("[NET] worker stopping: co-op session");
    ShSession_Shutdown();
    SH_DBG("[NET] worker stopping: living world");
    if (w->session)
    {
        ShNetW_SendSimple(w, SHNET_MSG_BYE);
    }
    ShNetPlat_Close(w->sock);
    w->sock = NULL;
    ShNetPlat_Shutdown();
}

static int SDLCALL ShNet_Worker(void* unused)
{
    (void)unused;
    if (ShNetW_Begin(&s_w))
    {
        while (!s_quit)
        {
            ShNetW_Step(&s_w);
            SDL_Delay(5);
        }
        ShNetW_End(&s_w);
    }
    s_workerDone = 1;
    return 0;
}

/* The browser build's worker: stepped from ShNet_GameTick and from every
 * yield to the browser (g_PsyX_FrameYieldHook), since movies and loads run
 * for seconds without a game frame and the server drops a silent client.
 * The yield can come thousands of times a second inside a CD wait, hence the
 * floor; and a yield inside a step must not start another. */
void ShNet_Service(void)
{
    static unsigned int s_lastMs;
    static int          s_inStep;
    unsigned int        now;
    if (!s_inline || s_quit || s_inStep)
    {
        return;
    }
    now = ShNetPlat_Millis();
    if (now - s_lastMs < 4u)
    {
        return;
    }
    s_lastMs = now;
    s_inStep = 1;
    ShNetW_Step(&s_w);
    s_inStep = 0;
}


/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void ShNet_Init(void)
{
    if (s_thread || s_inline)
    {
        return;
    }

    memset(&s_sh, 0, sizeof(s_sh));
    memset(&s_gt, 0, sizeof(s_gt));
    s_sh.memoMap  = -1;
    s_sh.localMap = -1;
    s_sh.tickMs   = SHNET_STATE_MS;

    /* The master-server (living-world) half still only runs when online_enabled
     * is set. The worker itself always comes up, though: this build always
     * offers the Multiplayer menu, and host/join need the Steam session half
     * ready. ShSession_Init no-ops gracefully when Steam is absent, so a plain
     * single-player launch just has an idle worker and no visible effect. */
    s_masterOn = g_PcConfig.onlineEnabled;

    SDL_strlcpy(s_host, g_PcConfig.onlineServer[0] ? g_PcConfig.onlineServer : "127.0.0.1",
                sizeof(s_host));
    s_port = (unsigned short)(g_PcConfig.onlinePort > 0 ? g_PcConfig.onlinePort
                                                        : SHNET_DEFAULT_PORT);
    SDL_strlcpy(s_name, g_PcConfig.onlineName[0] ? g_PcConfig.onlineName : "Wanderer",
                sizeof(s_name));
    ShNet_SanitizeName(s_name);
    SDL_strlcpy(s_password, g_PcConfig.onlinePassword, sizeof(s_password));
    /* Made once and kept in config.cfg; below 0x10000 cannot collide with
     * the player ids memos were attributed to before. */
    s_uid = g_PcConfig.onlineUid;
    if (s_uid < 0x10000u)
    {
        char v[16];
        unsigned long long t = SDL_GetPerformanceCounter();
        s_uid = (unsigned int)(t ^ (t >> 32)) ^ (SDL_GetTicks() * 2654435761u) ^ (unsigned int)(size_t)&v;
        if (s_uid < 0x10000u) s_uid += 0x10000u;
        g_PcConfig.onlineUid = s_uid;
        SDL_snprintf(v, sizeof(v), "%u", s_uid);
        PcConfig_SaveKeyValue("online_uid", v);
        SH_DBG("[NET] new player id %u for this install", s_uid);
    }
    /* Logged so an admin can read the id of an approved build straight off a
     * client log (the server also logs it on every join). */
    SH_DBG("[NET] build id %s  (sha256 %s)", ShBuild_Short(), ShBuild_Hash());

    s_lock = SDL_CreateMutex();
    if (!s_lock)
    {
        SH_DBG("[NET] SDL_CreateMutex failed: %s", SDL_GetError());
        return;
    }

    s_quit       = 0;
    s_workerDone = 0;
    s_enabled    = 1;
    if (s_masterOn)
    {
        ShNet_SetStatus(SHNET_ST_RESOLVING, "Looking up server...");
        s_gt.status = SHNET_ST_RESOLVING;
    }
    else
    {
        ShNet_SetStatus(SHNET_ST_OFF, "Steam session only");
        s_gt.status = SHNET_ST_OFF;
    }

#if SHNET_INLINE_WORKER
    {
        extern void (*g_PsyX_FrameYieldHook)(void); /* PsyCross, browser build */
        g_PsyX_FrameYieldHook = ShNet_Service;
    }
    s_inline = ShNetW_Begin(&s_w);
    if (!s_inline)
    {
        SH_DBG("[NET] online client could not start");
        SDL_DestroyMutex(s_lock);
        s_lock    = NULL;
        s_enabled = 0;
        return;
    }
#else
    s_thread = SDL_CreateThread(ShNet_Worker, "SH_NET", NULL);
    if (!s_thread)
    {
        SH_DBG("[NET] SDL_CreateThread failed: %s", SDL_GetError());
        SDL_DestroyMutex(s_lock);
        s_lock    = NULL;
        s_enabled = 0;
        return;
    }
#endif

    SH_DBG("[NET] online client started: %s:%u as \"%s\"", s_host, (unsigned)s_port, s_name);
}

void ShNet_Shutdown(void)
{
    if (s_inline)
    {
        s_quit = 1;
#if SHNET_INLINE_WORKER
        {
            extern void (*g_PsyX_FrameYieldHook)(void);
            g_PsyX_FrameYieldHook = NULL;
        }
#endif
        ShNetW_End(&s_w);
        s_inline  = 0;
        SDL_DestroyMutex(s_lock);
        s_lock    = NULL;
        s_enabled = 0;
        return;
    }
    if (!s_thread)
    {
        return;
    }
    s_quit = 1;
    {
        /* Bounded: Steam's own shutdown can block from this thread, and an
         * exit that waits on it is a game that has to be killed. */
        const unsigned int t0 = SDL_GetTicks();
        while (!s_workerDone && SDL_GetTicks() - t0 < 2500u)
        {
            SDL_Delay(10);
        }
    }
    if (s_workerDone)
    {
        SDL_WaitThread(s_thread, NULL);
    }
    else
    {
        SH_DBG("[NET] worker did not stop in time; left behind");
        SDL_DetachThread(s_thread);
        s_thread = NULL;
        return; /* its mutex stays: the thread may still take it */
    }
    s_thread = NULL;
    if (s_lock)
    {
        SDL_DestroyMutex(s_lock);
        s_lock = NULL;
    }
    s_enabled = 0;
}

void ShNet_ApplySettings(void)
{
    if (!s_enabled || !s_lock)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    s_sh.applyMasterOn = g_PcConfig.onlineEnabled;
    SDL_strlcpy(s_sh.applyHost, g_PcConfig.onlineServer[0] ? g_PcConfig.onlineServer : "127.0.0.1",
                sizeof(s_sh.applyHost));
    s_sh.applyPort = (unsigned short)(g_PcConfig.onlinePort > 0 ? g_PcConfig.onlinePort
                                                                : SHNET_DEFAULT_PORT);
    SDL_strlcpy(s_sh.applyName, g_PcConfig.onlineName[0] ? g_PcConfig.onlineName : "Wanderer",
                sizeof(s_sh.applyName));
    ShNet_SanitizeName(s_sh.applyName);
    s_sh.applyPending  = 1;
    s_sh.wantReconnect = 1;
    SDL_UnlockMutex(s_lock);
    SH_DBG("[NET] settings changed: server %s, living world %s, name \"%s\"",
           s_sh.applyHost, s_sh.applyMasterOn ? "on" : "off", s_sh.applyName);
}

void ShNet_Reconnect(void)
{
    if (!s_enabled || !s_lock)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    s_sh.wantReconnect = 1;
    SDL_UnlockMutex(s_lock);
}

/* ------------------------------------------------------------------ */
/* Game-thread interface                                               */
/* ------------------------------------------------------------------ */

void ShNet_PublishLocal(int valid, int mapIdx, int charaId, int flags,
                        int x, int y, int z, short rotY, short health,
                        unsigned short animIdx, unsigned short animFrame)
{
    if (!s_enabled || !s_lock)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    /* A map change invalidates this map's marker list; ask for the new one. */
    if (valid && mapIdx != s_sh.localMap)
    {
        s_sh.memoCount  = 0;
        s_sh.memoMap    = -1;
        s_sh.ghostCount = 0;
        s_sh.wantMemos  = 1;
    }
    s_sh.localValid  = valid;
    s_sh.localMap    = mapIdx;
    s_sh.localChara  = charaId;
    s_sh.localFlags  = flags;
    s_sh.localX      = x;
    s_sh.localY      = y;
    s_sh.localZ      = z;
    s_sh.localRotY   = rotY;
    s_sh.localHealth = health;
    s_sh.localAnim   = animIdx;
    s_sh.localFrame  = animFrame;
    SDL_UnlockMutex(s_lock);
}

void ShNet_PumpToGameThread(void)
{
    if (!s_enabled || !s_lock)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    s_gt.status      = s_sh.status;
    s_gt.selfId      = s_sh.selfId;
    s_gt.pingMs      = s_sh.pingMs;
    s_gt.serverFlags = s_sh.serverFlags;
    memcpy(s_gt.statusText, s_sh.statusText, sizeof(s_gt.statusText));
    memcpy(s_gt.serverName, s_sh.serverName, sizeof(s_gt.serverName));
    memcpy(s_gt.motd, s_sh.motd, sizeof(s_gt.motd));

    s_gt.ghostCount = s_sh.ghostCount;
    if (s_gt.ghostCount > 0)
    {
        memcpy(s_gt.ghosts, s_sh.ghosts, sizeof(ShNetGhost) * (size_t)s_gt.ghostCount);
    }
    s_gt.memoCount = s_sh.memoCount;
    if (s_gt.memoCount > 0)
    {
        memcpy(s_gt.memos, s_sh.memos, sizeof(ShNetMemo) * (size_t)s_gt.memoCount);
    }
    s_gt.peerCount = s_sh.peerCount;
    s_gt.peerTotal = s_sh.peerTotal;
    if (s_gt.peerCount > 0)
    {
        memcpy(s_gt.peers, s_sh.peers, sizeof(ShNetPeer) * (size_t)s_gt.peerCount);
    }
    SDL_UnlockMutex(s_lock);
}

/* ------------------------------------------------------------------ */
/* Accessors (game thread, lock-free against s_gt)                     */
/* ------------------------------------------------------------------ */

int ShNet_Status(void)
{
    return s_gt.status;
}

int ShNet_LiveWorld(void)
{
    extern int g_ShNetCoopActive;
    return g_ShNetCoopActive || s_gt.status == SHNET_ST_CONNECTED;
}

int ShNet_Enabled(void)
{
    /* Written once on the game thread in ShNet_Init and never again, so a
     * plain read is the whole synchronisation. Distinct from ShNet_Status:
     * a Steam-session-only build has no master-server status but is very
     * much running. */
    return s_enabled;
}

const char* ShNet_StatusText(void)
{
    return s_gt.statusText;
}

const char* ShNet_ServerName(void)
{
    return s_gt.serverName;
}

const char* ShNet_Motd(void)
{
    return s_gt.motd;
}

int ShNet_PingMs(void)
{
    return s_gt.pingMs;
}

unsigned int ShNet_SelfId(void)
{
    return s_gt.selfId;
}

int ShNet_ServerFlags(void)
{
    return s_gt.serverFlags;
}

int ShNet_GhostCount(void)
{
    return s_gt.ghostCount;
}

const ShNetGhost* ShNet_Ghost(int i)
{
    if (i < 0 || i >= s_gt.ghostCount)
    {
        return NULL;
    }
    return &s_gt.ghosts[i];
}

int ShNet_GhostInterp(int i, int* outX, int* outY, int* outZ, short* outRotY)
{
    const ShNetGhost* g;
    unsigned int      now;
    unsigned int      span;
    unsigned int      age;
    int               t; /* Q12 blend factor */

    if (i < 0 || i >= s_gt.ghostCount)
    {
        return 0;
    }
    g = &s_gt.ghosts[i];

    /* Do NOT cull on CUTSCENE or MENU. Those bits proved unreliable -- a player
     * running with a flashlight in the town was reported as flags 0x2F
     * (CUTSCENE|MENU set), so culling on them made other players invisible
     * during ordinary play. A player is drawn wherever their latest pose puts
     * them; only a genuinely stale ghost (no updates) is dropped. */
    now = ShNetPlat_Millis();
    age = now - g->curMs;
    if (age > SHNET_GHOST_STALE_MS)
    {
        { static int once = 0; if (!once) { once = 1;
            SH_DBG("[NET] ghost %u culled: stale %ums (> %u)", g->playerId, age, (unsigned)SHNET_GHOST_STALE_MS); } }
        return 0;
    }

    /* Play the samples one interval BEHIND the newest one. Rendering at the
     * newest sample means every frame between two packets has to extrapolate,
     * which overshoots on every direction change; a fixed delay turns the same
     * problem into plain interpolation between two known points. */
    span = (g->curMs > g->prevMs) ? (g->curMs - g->prevMs) : 1u;
    if (span > 1000u)
    {
        /* A long gap means the ghost was not being updated (map change,
         * packet loss). Snap rather than sliding across the room. */
        t = 4096;
    }
    else
    {
        t = (int)((age * 4096u) / span);
        if (t > 4096) t = 4096;
        if (t < 0)    t = 0;
        /* age is measured from the NEWEST sample, so it walks prev->cur as it
         * grows; that is the one-interval delay described above. */
    }

    if (outX) *outX = g->prevX + (int)(((long long)(g->curX - g->prevX) * t) >> 12);
    if (outY) *outY = g->prevY + (int)(((long long)(g->curY - g->prevY) * t) >> 12);
    if (outZ) *outZ = g->prevZ + (int)(((long long)(g->curZ - g->prevZ) * t) >> 12);

    if (outRotY)
    {
        /* Q3.12 angles wrap at 4096; blending 4000 -> 100 the short way round
         * means folding the difference into [-2048, 2048) first. */
        int d = (int)((unsigned short)g->curRotY - (unsigned short)g->prevRotY) & 0xFFF;
        if (d > 2048)
        {
            d -= 4096;
        }
        *outRotY = (short)((((unsigned short)g->prevRotY) + ((d * t) >> 12)) & 0xFFF);
    }
    return 1;
}

int ShNet_MemoCount(void)
{
    return s_gt.memoCount;
}

const ShNetMemo* ShNet_Memo(int i)
{
    if (i < 0 || i >= s_gt.memoCount)
    {
        return NULL;
    }
    return &s_gt.memos[i];
}

int ShNet_PeerCount(void)
{
    return s_gt.peerCount;
}

const ShNetPeer* ShNet_Peer(int i)
{
    if (i < 0 || i >= s_gt.peerCount)
    {
        return NULL;
    }
    return &s_gt.peers[i];
}

int ShNet_PeerTotal(void)
{
    return s_gt.peerTotal;
}

/* ------------------------------------------------------------------ */
/* Commands out                                                        */
/* ------------------------------------------------------------------ */

static int ShNet_QueueCmd(const ShNetCmd* c)
{
    int next;
    if (!s_enabled || !s_lock)
    {
        return 0;
    }
    SDL_LockMutex(s_lock);
    next = (s_sh.cmdHead + 1) % SHNET_CMD_RING;
    if (next == s_sh.cmdTail)
    {
        SDL_UnlockMutex(s_lock);
        return 0;
    }
    s_sh.cmds[s_sh.cmdHead] = *c;
    s_sh.cmdHead            = next;
    SDL_UnlockMutex(s_lock);
    return 1;
}

int ShNet_PlaceMarker(int kind, int x, int y, int z, short rotY,
                      unsigned short phraseA, unsigned short wordA,
                      unsigned short phraseB, unsigned short wordB)
{
    ShNetCmd c;

    if (!s_enabled || !s_lock)
    {
        return 0;
    }
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_MEMO_PLACE;
    c.a    = kind;
    SDL_LockMutex(s_lock);
    c.b = s_sh.localMap;
    SDL_UnlockMutex(s_lock);
    c.c    = x;
    c.d    = y;
    c.u0   = (unsigned int)z;
    c.s0   = rotY;
    c.w0   = phraseA;
    c.w1   = wordA;
    c.w2   = phraseB;
    c.w3   = wordB;
    return ShNet_QueueCmd(&c);
}

void ShNet_ReportDeath(int x, int y, int z, short rotY)
{
    ShNet_PlaceMarker(SHNET_MARK_DEATH, x, y, z, rotY, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF);
}

void ShNet_RateMemo(unsigned int memoId, int delta)
{
    ShNetCmd  c;
    const int dir = (delta >= 0) ? 1 : -1;
    int       j;

    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_MEMO_RATE;
    c.u0   = memoId;
    c.a    = dir;
    if (!ShNet_QueueCmd(&c))
    {
        return;
    }
    /* Marked as cast at once, on the game's copy and on the worker's, so the
     * prompt goes and a second press is the game's again before the server's
     * new totals arrive. */
    for (j = 0; j < s_gt.memoCount; j++)
    {
        if (s_gt.memos[j].memoId == memoId) s_gt.memos[j].mine = (signed char)dir;
    }
    SDL_LockMutex(s_lock);
    for (j = 0; j < s_sh.memoCount; j++)
    {
        if (s_sh.memos[j].memoId == memoId) s_sh.memos[j].mine = (signed char)dir;
    }
    SDL_UnlockMutex(s_lock);
}

int ShNet_PlaceMemoTyped(int x, int y, int z, short rotY, unsigned short phrase, const char* typed,
                         unsigned short emoji)
{
    ShNetCmd c;

    if (!s_enabled || !s_lock || !typed || !typed[0] || !(ShNet_ServerFlags() & SHNET_SF_MEMO2))
    {
        return 0;
    }
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_MEMO_PLACE;
    c.a    = SHNET_MARK_MEMO;
    SDL_LockMutex(s_lock);
    c.b = s_sh.localMap;
    SDL_UnlockMutex(s_lock);
    c.c    = x;
    c.d    = y;
    c.u0   = (unsigned int)z;
    c.s0   = rotY;
    c.w0   = phrase;
    c.w1   = SHNET_MEMO_NONE;
    c.w2   = SHNET_MEMO_NONE;
    c.w3   = emoji;
    SDL_strlcpy(c.str, typed, SHNET_MEMO_TEXT_MAX);
    return ShNet_QueueCmd(&c);
}

int ShNet_AdminRemove(unsigned int memoId)
{
    ShNetCmd c;

    if (!s_enabled || !s_lock || !g_PcConfig.onlineAdminKey[0])
    {
        return 0;
    }
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_ADMIN;
    c.a    = SHNET_ADMIN_REMOVE;
    c.u0   = memoId;
    return ShNet_QueueCmd(&c);
}

void ShNet_RequestMemos(void)
{
    if (!s_enabled || !s_lock)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    s_sh.wantMemos = 1;
    SDL_UnlockMutex(s_lock);
}

void ShNet_RequestRoster(void)
{
    if (!s_enabled || !s_lock)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    s_sh.wantRoster = 1;
    SDL_UnlockMutex(s_lock);
}

void ShNet_SendChat(int scope, const char* text)
{
    int next;
    if (!s_enabled || !s_lock || !text || !text[0])
    {
        return;
    }
    SDL_LockMutex(s_lock);
    next = (s_sh.chatOutHead + 1) % SHNET_CHAT_RING;
    if (next != s_sh.chatOutTail) /* full -> drop, never block the game thread */
    {
        s_sh.chatOut[s_sh.chatOutHead].scope = scope;
        SDL_strlcpy(s_sh.chatOut[s_sh.chatOutHead].text, text, SHNET_CHAT_MAX);
        s_sh.chatOutHead = next;
    }
    SDL_UnlockMutex(s_lock);
}

int ShNet_PopChat(int* outScope, unsigned int* outFromId, char* outName, int nameCap,
                  char* outText, int textCap)
{
    return ShNet_PopChatEx(outScope, outFromId, outName, nameCap, outText, textCap, NULL, NULL, NULL);
}

int ShNet_PopChatEx(int* outScope, unsigned int* outFromId, char* outName, int nameCap,
                    char* outText, int textCap, unsigned int* outTag, unsigned int* outRf, unsigned int* outToken)
{
    int got = 0;
    if (!s_enabled || !s_lock || !outText || textCap <= 0)
    {
        return 0;
    }
    SDL_LockMutex(s_lock);
    if (s_sh.chatInTail != s_sh.chatInHead)
    {
        if (outTag)    *outTag    = s_sh.chatIn[s_sh.chatInTail].tag;
        if (outRf)     *outRf     = s_sh.chatIn[s_sh.chatInTail].rf;
        if (outToken)  *outToken  = s_sh.chatIn[s_sh.chatInTail].token;
        if (outScope)  *outScope  = s_sh.chatIn[s_sh.chatInTail].scope;
        if (outFromId) *outFromId = s_sh.chatIn[s_sh.chatInTail].fromId;
        if (outName && nameCap > 0)
            SDL_strlcpy(outName, s_sh.chatIn[s_sh.chatInTail].name, (size_t)nameCap);
        SDL_strlcpy(outText, s_sh.chatIn[s_sh.chatInTail].text, (size_t)textCap);
        s_sh.chatInTail = (s_sh.chatInTail + 1) % SHNET_CHAT_RING;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}

int ShNet_SendInvite(unsigned int toId, int action, int code)
{
    return ShNet_SendInviteEx(toId, action, code, 0);
}

int ShNet_SendInviteEx(unsigned int toId, int action, int code, int extra)
{
    ShNetCmd c;
    if (!s_enabled || !s_lock || toId == 0)
    {
        return 0;
    }
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_INVITE;
    c.u0   = toId;
    c.a    = action;
    c.b    = extra;
    c.w0   = (unsigned short)code;
    return ShNet_QueueCmd(&c);
}

int ShNet_SendLookup(int req, const char* query)
{
    ShNetCmd c;
    if (!s_enabled || !s_lock || !query) return 0;
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_LOOKUP;
    c.w0   = (unsigned short)req;
    SDL_strlcpy(c.str, query, SHNET_QUERY_MAX);
    return ShNet_QueueCmd(&c);
}

int ShNet_SubmitScore(int req, int mode, int players, unsigned int seed, int score, int team, unsigned int seconds,
                      int kills, int items, int areas, int flags, unsigned int settingsHash)
{
    ShNetCmd c;
    if (!s_enabled || !s_lock || !ShNet_WorldConnected()) return 0;
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_SCORE_SUBMIT;
    c.w0   = (unsigned short)req;
    c.a    = mode;
    c.b    = players;
    c.u0   = seed;
    c.c    = score;
    c.d    = team;
    c.w1   = (unsigned short)(kills > 65535 ? 65535 : kills);
    c.w2   = (unsigned short)(items > 65535 ? 65535 : items);
    c.w3   = (unsigned short)(areas > 65535 ? 65535 : areas);
    c.s0   = (short)flags;
    snprintf(c.str, sizeof(c.str), "%u %u", seconds, settingsHash);
    return ShNet_QueueCmd(&c);
}

int ShNet_TakeScoreAck(int* req, int* taken, unsigned int* rank, unsigned int* total)
{
    int got = 0;
    if (!s_enabled || !s_lock) return 0;
    SDL_LockMutex(s_lock);
    if (s_sh.scoreAckFresh)
    {
        if (req)   *req   = s_sh.scoreAckReq;
        if (taken) *taken = s_sh.scoreAckTaken;
        if (rank)  *rank  = s_sh.scoreAckRank;
        if (total) *total = s_sh.scoreAckTotal;
        s_sh.scoreAckFresh = 0;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}

int ShNet_RequestScores(int req, int board, int page)
{
    ShNetCmd c;
    if (!s_enabled || !s_lock || !ShNet_WorldConnected()) return 0;
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_SCORE_LIST_REQ;
    c.w0   = (unsigned short)req;
    c.a    = board;
    c.b    = page;
    return ShNet_QueueCmd(&c);
}

int ShNet_TakeScorePage(ShNetScorePage* out)
{
    int got = 0;
    if (!s_enabled || !s_lock || !out) return 0;
    SDL_LockMutex(s_lock);
    if (s_sh.scorePageFresh)
    {
        *out = s_sh.scorePage;
        s_sh.scorePageFresh = 0;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}

int ShNet_SendWhisper(unsigned int toId, const char* text)
{
    ShNetCmd c;
    if (!s_enabled || !s_lock || !toId || !text || !text[0]) return 0;
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_WHISPER;
    c.u0   = toId;
    SDL_strlcpy(c.str, text, SHNET_CHAT_MAX);
    return ShNet_QueueCmd(&c);
}

int ShNet_SendReport(unsigned int who, const char* reason)
{
    ShNetCmd c;
    if (!s_enabled || !s_lock || !who) return 0;
    memset(&c, 0, sizeof(c));
    c.kind = SHNET_MSG_REPORT;
    c.u0   = who;
    SDL_strlcpy(c.str, reason ? reason : "", SHNET_REPORT_MAX);
    return ShNet_QueueCmd(&c);
}

int ShNet_TakeLookup(ShNetLookup* out)
{
    int got = 0;
    if (!s_enabled || !s_lock || !out) return 0;
    SDL_LockMutex(s_lock);
    if (s_sh.lookInTail != s_sh.lookInHead)
    {
        *out = s_sh.lookIn[s_sh.lookInTail];
        s_sh.lookInTail = (s_sh.lookInTail + 1) % 8;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}

int ShNet_TakeWhisper(ShNetWhisper* out)
{
    int got = 0;
    if (!s_enabled || !s_lock || !out) return 0;
    SDL_LockMutex(s_lock);
    if (s_sh.pmInTail != s_sh.pmInHead)
    {
        *out = s_sh.pmIn[s_sh.pmInTail];
        s_sh.pmInTail = (s_sh.pmInTail + 1) % 16;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}

unsigned int ShNet_SelfTag(void)
{
    unsigned int t;
    if (!s_lock) return 0;
    SDL_LockMutex(s_lock);
    t = s_sh.selfTag;
    SDL_UnlockMutex(s_lock);
    return t;
}

int ShNet_TakeInvite(unsigned int* outFromId, int* outAction, int* outCode, char* outName, int nameCap)
{
    return ShNet_TakeInviteEx(outFromId, outAction, outCode, outName, nameCap, NULL);
}

int ShNet_TakeInviteEx(unsigned int* outFromId, int* outAction, int* outCode, char* outName, int nameCap, int* outExtra)
{
    int got = 0;
    if (!s_enabled || !s_lock)
    {
        return 0;
    }
    SDL_LockMutex(s_lock);
    if (s_sh.invInTail != s_sh.invInHead)
    {
        if (outFromId) *outFromId = s_sh.invIn[s_sh.invInTail].fromId;
        if (outAction) *outAction = s_sh.invIn[s_sh.invInTail].action;
        if (outCode)   *outCode   = s_sh.invIn[s_sh.invInTail].code;
        if (outExtra)  *outExtra  = s_sh.invIn[s_sh.invInTail].extra;
        if (outName && nameCap > 0)
            SDL_strlcpy(outName, s_sh.invIn[s_sh.invInTail].name, (size_t)nameCap);
        s_sh.invInTail = (s_sh.invInTail + 1) % 8;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}

void ShNet_PostLocalEvent(const char* line)
{
    if (!s_lock || !line)
    {
        return;
    }
    SDL_LockMutex(s_lock);
    ShNet_PushEvent(line);
    SDL_UnlockMutex(s_lock);
}

int ShNet_PopEvent(char* out, int cap)
{
    int got = 0;
    if (!s_enabled || !s_lock || !out || cap <= 0)
    {
        return 0;
    }
    SDL_LockMutex(s_lock);
    if (s_sh.eventTail != s_sh.eventHead)
    {
        SDL_strlcpy(out, s_sh.events[s_sh.eventTail], (size_t)cap);
        s_sh.eventTail = (s_sh.eventTail + 1) % SHNET_MAX_EVENTS;
        got = 1;
    }
    SDL_UnlockMutex(s_lock);
    return got;
}
