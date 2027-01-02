/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_net_coopudp.c - co-op over the relay server. See sh_net_coopudp.h.
 *
 * Worker-thread only (pumped from ShSession_Tick). One UDP socket, the living
 * world's HELLO/WELCOME handshake, then ROOM_CREATE / ROOM_JOIN and COOP_RELAY.
 */

#include <string.h>
#include <stdio.h>

#include <SDL.h>

#include "sh_net_proto.h"
#include "sh_net_chat_filter.h" /* member and room names get the chat's slur mask */
#include "sh_net_platform.h"
#include "sh_net_coopudp.h"
#include "pc_config.h"
#include "sh_log.h"
#include "sh_master_embed.h"
#include "sh_net.h" /* ShNet_World*: ride the living-world link when unified */
#include "sh_build_hash.h"
#include "pc_split_screen.h" /* Player 2's window: its own name, never invitable */

#include <SDL.h> /* SDL_CreateThread for the embedded relay */

#define COOPUDP_MAX_MEMBERS 8
#define COOPUDP_RX_RING     256 /* seven partners send up to ~600 a second between them */
#define COOPUDP_MAX_ROOMS   256 /* the server pages 40 to a datagram; we walk the pages */

#define COOPUDP_HELLO_MS    1000u
#define COOPUDP_PING_MS     2000u
#define COOPUDP_TIMEOUT_MS  10000u

typedef struct { shn_u32 id; char name[SHNET_NAME_MAX]; shn_u16 tag; shn_u32 token; } CoopMember;
typedef struct { shn_u32 from; int len; shn_u8 buf[SHNET_MAX_PAYLOAD]; } CoopRx;
typedef struct { shn_u16 code; shn_u8 players, max, map, held; shn_u16 hostTag, hostPing; char host[SHNET_NAME_MAX]; } CoopRoom;

/* Room list entry sizes: code, players, max, host name, map; a social reply
 * adds host tag, host ping, held seats and a pad byte. */
#define COOPUDP_ROOM_ENTRY        (2 + 1 + 1 + SHNET_NAME_MAX + 1)
#define COOPUDP_ROOM_ENTRY_SOCIAL (COOPUDP_ROOM_ENTRY + 6)

static int          s_inited;
static ShNetSock*   s_sock;
static ShNetAddr    s_server;
static int          s_haveServer;
static int          s_connected;
static int          s_shared;        /* 1 = riding the living-world link, not our socket */
static shn_u32      s_session;
static shn_u32      s_cookie;        /* the relay's CHALLENGE, echoed in HELLO */
static int          s_sendPassword;  /* only to the configured community server */
static shn_u32      s_selfId;
static char         s_name[SHNET_NAME_MAX];

static unsigned int s_lastHelloMs;
static unsigned int s_lastPingMs;
static unsigned int s_lastRxMs;

/* Deferred until the WELCOME lands: 0 none, else a create (max in s_pendCreate)
 * or a join (code in s_pendJoin). */
static int          s_pendCreate;
static int          s_pendCreateHidden;
static shn_u16      s_pendJoin;
static int          s_pendJoinSet; /* separate flag: code 0 is a valid "any room" join */
static int          s_pendList;

static shn_u16      s_room;
static shn_u32      s_hostId;
static CoopMember   s_members[COOPUDP_MAX_MEMBERS];
static int          s_memberCount;

static CoopRx       s_rx[COOPUDP_RX_RING];
static int          s_rxHead, s_rxTail;

static CoopRoom     s_rooms[COOPUDP_MAX_ROOMS];
static int          s_roomCount;

/* Our /block list (address tokens), sent to the server whenever we host a
 * room, so the people on it are turned away at the door. */
static shn_u32      s_blocks[64];
static int          s_blockN;
static int          s_blocksSentFor; /* the room code they were last sent for */

static char         s_status[128];

/* ------------------------------------------------------------------ */

static void CoopUdp_SetStatus(const char* s)
{
    SDL_strlcpy(s_status, s ? s : "", sizeof(s_status));
}

static void CoopUdp_SendRaw(const shn_u8* buf, int len)
{
    if (s_shared)
    {
        ShNet_WorldSendCoop(buf, len); /* out on the living-world socket */
        return;
    }
    if (s_sock && s_haveServer)
    {
        ShNetPlat_Send(s_sock, &s_server, buf, len);
    }
}

static void CoopUdp_SendHello(void)
{
    shn_u8 buf[SHNET_HDR_SIZE + SHNET_HELLO_LEN];
    int    off = SHNET_HDR_SIZE;
    ShnPutU16(buf, &off, SHNET_PROTO_VER);
    ShnPutU8(buf, &off, 0);
    ShnPutU8(buf, &off, 0);              /* charaId; unused for co-op */
    ShnPutU32(buf, &off, s_session);     /* reconnect (0 while fresh) */
    ShnPutStr(buf, &off, s_name, SHNET_NAME_MAX);
    ShnPutStr(buf, &off, ShBuild_Short(), SHNET_BUILD_MAX);
    /* The community server's password, bound to this relay's cookie, and only
     * when this relay IS that server: a stranger's This-PC relay reached by IP
     * must not be handed something to guess the password from. */
    ShnPutU32(buf, &off, s_sendPassword ? ShnPasswordProof(g_PcConfig.onlinePassword, s_cookie) : 0);
    ShnPutU32(buf, &off, s_cookie);
    ShnPutU32(buf, &off, 0); /* uid: memos are the living world's, never left from here */
    ShnPutU32(buf, &off, SHNET_CAP_SOCIAL | (Pc_Split_Role() == 2 ? SHNET_CAP_SPLIT_P2 : 0));
    ShnPutHeader(buf, SHNET_MSG_HELLO, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(buf, off);
}

/* Player 2's window goes by Player 1's name with " (1)" after it. */
static void CoopUdp_SetName(void)
{
    const char* nm = g_PcConfig.onlineName;
    if (!nm || !nm[0]) nm = "Player";
    if (Pc_Split_Role() == 2)
    {
        char base[SHNET_NAME_MAX];
        SDL_strlcpy(base, nm, sizeof(base));
        base[SHNET_NAME_MAX - 5] = '\0';
        SDL_snprintf(s_name, sizeof(s_name), "%s (1)", base);
    }
    else
    {
        SDL_strlcpy(s_name, nm, sizeof(s_name));
    }
}

static void CoopUdp_SendBlocks(void)
{
    shn_u8 buf[SHNET_HDR_SIZE + 1 + 64 * 4];
    int    off = SHNET_HDR_SIZE, i;
    ShnPutU8(buf, &off, (shn_u8)s_blockN);
    for (i = 0; i < s_blockN; i++) ShnPutU32(buf, &off, s_blocks[i]);
    ShnPutHeader(buf, SHNET_MSG_ROOM_BLOCKS, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(buf, off);
    s_blocksSentFor = s_room;
}

static void CoopUdp_SendSimple(int type)
{
    shn_u8 buf[SHNET_HDR_SIZE];
    ShnPutHeader(buf, (shn_u8)type, 0, s_session);
    CoopUdp_SendRaw(buf, SHNET_HDR_SIZE);
}

static void CoopUdp_DoCreate(int maxPlayers, int hidden)
{
    shn_u8 buf[SHNET_HDR_SIZE + 2];
    int    off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)(maxPlayers < 2 ? 2 : (maxPlayers > COOPUDP_MAX_MEMBERS ? COOPUDP_MAX_MEMBERS : maxPlayers)));
    ShnPutU8(buf, &off, (shn_u8)(hidden ? 1 : 0));
    ShnPutHeader(buf, SHNET_MSG_ROOM_CREATE, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(buf, off);
}

static void CoopUdp_DoJoin(shn_u16 code)
{
    shn_u8 buf[SHNET_HDR_SIZE + 2];
    int    off = SHNET_HDR_SIZE;
    ShnPutU16(buf, &off, code);
    ShnPutHeader(buf, SHNET_MSG_ROOM_JOIN, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(buf, off);
}

static void CoopUdp_FlushPending(void)
{
    if (s_pendCreate) { CoopUdp_DoCreate(s_pendCreate, s_pendCreateHidden); s_pendCreate = 0; }
    if (s_pendJoinSet) { CoopUdp_DoJoin(s_pendJoin);     s_pendJoin = 0; s_pendJoinSet = 0; }
    if (s_pendList)   { CoopUdp_SendSimple(SHNET_MSG_ROOM_LIST_REQ); s_pendList = 0; }
}

/* ------------------------------------------------------------------ */
/* Receive                                                             */
/* ------------------------------------------------------------------ */

static void CoopUdp_OnWelcome(const shn_u8* p, int len)
{
    int off = 0;
    if (len < 8) return;
    s_session = ShnGetU32(p, &off);
    s_selfId  = ShnGetU32(p, &off);
    s_connected = 1;
    s_blocksSentFor = 0;
    CoopUdp_SetStatus("Connected");
    SH_DBG("[COOPUDP] connected (id %u)", s_selfId);
    CoopUdp_FlushPending();
}

static void CoopUdp_ReadRoster(const shn_u8* p, int len, int joined)
{
    int off = 0, i, n;
    if (joined) { if (len < 4) return; (void)ShnGetU32(p, &off); } /* yourId (== selfId) */
    if (off + 2 + 4 + 1 > len) return;
    s_room   = ShnGetU16(p, &off);
    s_hostId = ShnGetU32(p, &off);
    n        = (int)ShnGetU8(p, &off);
    if (n > COOPUDP_MAX_MEMBERS) n = COOPUDP_MAX_MEMBERS;
    s_memberCount = 0;
    {
        /* A server that read our caps adds each member's tag. */
        const int tagged = (n > 0 && (len - off) == n * (4 + SHNET_NAME_MAX + 1 + 8));
        for (i = 0; i < n; i++)
        {
            shn_u32 id;
            char    name[SHNET_NAME_MAX];
            if (off + 4 + SHNET_NAME_MAX + 1 + (tagged ? 8 : 0) > len) break;
            id = ShnGetU32(p, &off);
            ShnGetStr(p, &off, SHNET_NAME_MAX, name, SHNET_NAME_MAX);
            ShnSanitizeText(name);
            ShNetChat_Censor(name);
            (void)ShnGetU8(p, &off); /* isHost flag (derivable from s_hostId) */
            s_members[s_memberCount].id  = id;
            s_members[s_memberCount].tag   = 0;
            s_members[s_memberCount].token = 0;
            if (tagged)
            {
                s_members[s_memberCount].tag = ShnGetU16(p, &off);
                (void)ShnGetU16(p, &off);
                s_members[s_memberCount].token = ShnGetU32(p, &off);
            }
            SDL_strlcpy(s_members[s_memberCount].name, name, SHNET_NAME_MAX);
            s_memberCount++;
        }
    }
    /* Hosting: the door list goes to the server once per room. */
    if (s_room && s_hostId == s_selfId && s_hostId != 0 && s_blocksSentFor != s_room)
    {
        CoopUdp_SendBlocks();
    }
    if (s_hostId == 0)
    {
        /* Host left: the room ended. */
        s_room = 0; s_memberCount = 0;
        CoopUdp_SetStatus("Host left");
        SH_DBG("[COOPUDP] room ended (host left)");
    }
}

static void CoopUdp_OnReject(const shn_u8* p, int len)
{
    int  off = 0;
    char text[SHNET_REJECT_MAX];
    /* ROOM_REJECT is a reason byte and the text (SrvSendRoomReject), not the
     * connection REJECT's layout: reading that one dropped every room refusal. */
    if (len < 1 + SHNET_REJECT_MAX) return;
    (void)ShnGetU8(p, &off);
    ShnGetStr(p, &off, SHNET_REJECT_MAX, text, SHNET_REJECT_MAX);
    ShnSanitizeText(text);
    s_room = 0; s_memberCount = 0;
    CoopUdp_SetStatus(text[0] ? text : "Room refused");
    SH_DBG("[COOPUDP] room refused: %s", text);
}

/* The list request carries the page wanted (u8); an older server ignores it
 * and answers with its one page. */
static void CoopUdp_SendRoomListReq(int page)
{
    shn_u8 buf[SHNET_HDR_SIZE + 1];
    int    off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)page);
    ShnPutHeader(buf, SHNET_MSG_ROOM_LIST_REQ, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(buf, off);
}

static void CoopUdp_OnRoomList(const shn_u8* p, int len)
{
    int off = 0, i, n, page = 0, more = 0;
    if (len < 1) return;
    n = (int)ShnGetU8(p, &off);
    /* Entries first; a server that pages appends (u8 page, u8 more) after them.
     * Page 0 starts the list over, a later page extends it, and a page that
     * says more follow is asked for the next one. A social reply's entries
     * are longer (host tag, ping, held seats); the length tells which. */
    {
        const int rest   = len - off;
        const int social = (n > 0 && rest == n * COOPUDP_ROOM_ENTRY_SOCIAL + 2);
        const int entry  = social ? COOPUDP_ROOM_ENTRY_SOCIAL : COOPUDP_ROOM_ENTRY;
        const int paged  = social || rest == n * COOPUDP_ROOM_ENTRY + 2 || (n == 0 && rest == 2);
        if (paged)
        {
            page = (int)p[off + n * entry];
            more = (int)p[off + n * entry + 1];
        }
        if (page == 0 || s_roomCount > COOPUDP_MAX_ROOMS) s_roomCount = 0;
        for (i = 0; i < n && s_roomCount < COOPUDP_MAX_ROOMS; i++)
        {
            CoopRoom* r = &s_rooms[s_roomCount];
            if (off + 2 + 1 + 1 + SHNET_NAME_MAX > len) break;
            memset(r, 0, sizeof(*r));
            r->code    = ShnGetU16(p, &off);
            r->players = ShnGetU8(p, &off);
            r->max     = ShnGetU8(p, &off);
            ShnGetStr(p, &off, SHNET_NAME_MAX, r->host, SHNET_NAME_MAX);
            ShnSanitizeText(r->host);
            ShNetChat_Censor(r->host);
            /* The host's map, from a server that sends it. */
            r->map = (off < len) ? ShnGetU8(p, &off) : 0xFF;
            r->hostPing = 0xFFFF;
            if (social && off + 6 <= len)
            {
                r->hostTag  = ShnGetU16(p, &off);
                r->hostPing = ShnGetU16(p, &off);
                r->held     = ShnGetU8(p, &off);
                (void)ShnGetU8(p, &off);
            }
            s_roomCount++;
        }
    }
    if (more && page < 255 && s_roomCount < COOPUDP_MAX_ROOMS && s_connected)
    {
        CoopUdp_SendRoomListReq(page + 1);
    }
}

static void CoopUdp_OnRelay(const shn_u8* p, int len)
{
    int     off = 0, innerLen, next;
    shn_u32 from;
    if (len < 4) return;
    from     = ShnGetU32(p, &off);
    innerLen = len - off;
    if (innerLen <= 0 || innerLen > SHNET_MAX_PAYLOAD) return;
    next = (s_rxHead + 1) % COOPUDP_RX_RING;
    if (next == s_rxTail) /* full: drop oldest */
    {
        s_rxTail = (s_rxTail + 1) % COOPUDP_RX_RING;
    }
    s_rx[s_rxHead].from = from;
    s_rx[s_rxHead].len  = innerLen;
    memcpy(s_rx[s_rxHead].buf, p + off, (size_t)innerLen);
    s_rxHead = next;
}

/* Unified transport: ride the living-world client's connection instead of our
 * own socket, so a player on the community server uses ONE link -- and one
 * server slot -- for both the living world and co-op. The living-world worker
 * feeds us room/relay packets via CoopUdp_OnWorldPacket; our sends go out on its
 * socket (CoopUdp_SendRaw). Both run on that worker thread, so no locks. */
void CoopUdp_UseWorldLink(void)
{
    s_shared     = 1;
    s_haveServer = 1;
    s_connected  = 1;
    s_session    = ShNet_WorldSession();
    s_selfId     = ShNet_WorldSelfId();
    s_blocksSentFor = 0;
    CoopUdp_SetName();
    CoopUdp_SetStatus("On the community server");
}

void CoopUdp_OnWorldPacket(int type, const shn_u8* p, int len)
{
    if (!s_shared) return;
    switch (type)
    {
    case SHNET_MSG_ROOM_JOINED: CoopUdp_ReadRoster(p, len, 1); break;
    case SHNET_MSG_ROOM_ROSTER: CoopUdp_ReadRoster(p, len, 0); break;
    case SHNET_MSG_ROOM_REJECT: CoopUdp_OnReject(p, len);      break;
    case SHNET_MSG_ROOM_LIST:   CoopUdp_OnRoomList(p, len);    break;
    case SHNET_MSG_COOP_RELAY:  CoopUdp_OnRelay(p, len);       break;
    default: break;
    }
}

static void CoopUdp_Drain(unsigned int now)
{
    shn_u8    buf[SHNET_MTU];
    ShNetAddr from;
    int       budget = 64;

    while (budget-- > 0)
    {
        shn_u8  type;
        shn_u16 payLen;
        shn_u32 session;
        const shn_u8* pay;
        int n = ShNetPlat_Recv(s_sock, &from, buf, (int)sizeof(buf));
        if (n <= 0) break;
        if (!ShnParseHeader(buf, n, &type, &payLen, &session)) continue;
        /* Only the relay we connected to speaks on this socket, and once it
         * admitted us, only with our session: anything else could forge a
         * roster (or a host) and then relay as any member of it. */
        if (!s_haveServer || !ShNetPlat_AddrEqual(&from, &s_server)) continue;
        if (s_connected && session != s_session &&
            type != SHNET_MSG_WELCOME && type != SHNET_MSG_REJECT && type != SHNET_MSG_CHALLENGE) continue;
        pay = buf + SHNET_HDR_SIZE;
        s_lastRxMs = now;
        switch (type)
        {
        case SHNET_MSG_CHALLENGE:
            if (payLen >= 4 && !s_connected)
            {
                int co = 0;
                s_cookie = ShnGetU32(pay, &co);
                s_lastHelloMs = now;
                CoopUdp_SendHello();
            }
            break;
        case SHNET_MSG_WELCOME:     CoopUdp_OnWelcome(pay, (int)payLen);     break;
        case SHNET_MSG_REJECT:      CoopUdp_SetStatus("Server refused the connection"); break;
        case SHNET_MSG_ROOM_JOINED: CoopUdp_ReadRoster(pay, (int)payLen, 1); break;
        case SHNET_MSG_ROOM_ROSTER: CoopUdp_ReadRoster(pay, (int)payLen, 0); break;
        case SHNET_MSG_ROOM_REJECT: CoopUdp_OnReject(pay, (int)payLen);      break;
        case SHNET_MSG_ROOM_LIST:   CoopUdp_OnRoomList(pay, (int)payLen);    break;
        case SHNET_MSG_COOP_RELAY:  CoopUdp_OnRelay(pay, (int)payLen);       break;
        case SHNET_MSG_PONG:        break;
        default:                    break; /* ignore living-world traffic */
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public                                                              */
/* ------------------------------------------------------------------ */

void CoopUdp_Init(void)
{
    if (s_inited) return;
    if (!ShNetPlat_Init()) { SH_DBG("[COOPUDP] platform init failed"); return; }
    s_sock = ShNetPlat_Open();
    if (!s_sock) { SH_DBG("[COOPUDP] socket open failed"); return; }
    s_inited = 1;
}

/* ------------------------------------------------------------------ */
/* Embedded relay (co-op listen host)                                  */
/* ------------------------------------------------------------------ */
/* Hosting "on this PC" runs the real relay server (online_server/sh_master.c,
 * built in with SH_MASTER_EMBED) on a worker thread and points our own client at
 * 127.0.0.1, so there is one relay implementation and guests reach this machine's
 * address directly -- no separate server process. */
static SDL_Thread* s_srvThread;

static int CoopUdp_ServerThread(void* unused)
{
    (void)unused;
    ShMaster_Serve(); /* blocks until ShMaster_RequestStop */
    return 0;
}

static void CoopUdp_StopServer(void)
{
    if (!s_srvThread) return;
    ShMaster_RequestStop();
    SDL_WaitThread(s_srvThread, NULL);
    s_srvThread = NULL;
    SH_DBG("[COOPUDP] embedded relay stopped");
}

void CoopUdp_HostListen(unsigned short port, int maxPlayers)
{
    if (port == 0) port = SHNET_DEFAULT_PORT;
    if (!s_srvThread)
    {
        ShMaster_SetConfig(port, maxPlayers, NULL);
        s_srvThread = SDL_CreateThread(CoopUdp_ServerThread, "sh-coop-relay", NULL);
        if (!s_srvThread) { SH_DBG("[COOPUDP] could not start embedded relay"); return; }
        SH_DBG("[COOPUDP] embedded relay hosting on UDP %u (max %d)", (unsigned)port, maxPlayers);
    }
    CoopUdp_SetServer("127.0.0.1", port);
    CoopUdp_CreateRoom(maxPlayers, 0); /* a listen room lives only on this host's relay */
}

void CoopUdp_Shutdown(void)
{
    if (!s_inited) return;
    if (s_room && s_connected) CoopUdp_SendSimple(SHNET_MSG_ROOM_LEAVE);
    if (s_sock) { ShNetPlat_Close(s_sock); s_sock = NULL; }
    CoopUdp_StopServer();
    s_inited = 0;
}

int CoopUdp_SetServer(const char* host, unsigned short port)
{
    ShNetAddr a;
    if (!s_inited || !host || !host[0]) return 0;
    if (!ShNetPlat_Resolve(host, port, &a)) { CoopUdp_SetStatus("Cannot resolve server"); return 0; }
    /* Changing servers resets everything. */
    s_server      = a;
    s_haveServer  = 1;
    s_connected   = 0;
    s_session     = 0;
    s_cookie      = 0;
    s_sendPassword = g_PcConfig.onlinePassword[0] && g_PcConfig.onlineServer[0] &&
                     SDL_strcasecmp(host, g_PcConfig.onlineServer) == 0 &&
                     port == (unsigned short)(g_PcConfig.onlinePort > 0 ? g_PcConfig.onlinePort : SHNET_DEFAULT_PORT);
    s_selfId      = 0;
    s_room        = 0;
    s_memberCount = 0;
    s_rxHead = s_rxTail = 0;
    s_lastHelloMs = 0;
    {
        CoopUdp_SetName();
    }
    CoopUdp_SetStatus("Connecting...");
    return 1;
}

void CoopUdp_CreateRoom(int maxPlayers, int hidden)
{
    if (!s_haveServer) return;
    if (s_connected) CoopUdp_DoCreate(maxPlayers, hidden);
    else             { s_pendCreate = maxPlayers; s_pendCreateHidden = hidden; }
}

void CoopUdp_JoinRoom(unsigned short code)
{
    if (!s_haveServer) return;
    if (s_connected) CoopUdp_DoJoin(code);
    else             { s_pendJoin = code; s_pendJoinSet = 1; }
}

void CoopUdp_RequestRoomList(void)
{
    if (!s_haveServer) return;
    if (s_connected) CoopUdp_SendSimple(SHNET_MSG_ROOM_LIST_REQ);
    else             s_pendList = 1;
}

void CoopUdp_SetBlocks(const unsigned int* toks, int n)
{
    int i, same = (n == s_blockN);
    if (n < 0) n = 0;
    if (n > 64) n = 64;
    for (i = 0; same && i < n; i++) same = (s_blocks[i] == toks[i]);
    if (same) return;
    for (i = 0; i < n; i++) s_blocks[i] = toks[i];
    s_blockN = n;
    if (s_connected && s_room && s_hostId == s_selfId) CoopUdp_SendBlocks();
}

unsigned int CoopUdp_TokenOf(unsigned long long id)
{
    int i;
    for (i = 0; i < s_memberCount; i++)
        if (s_members[i].id == (shn_u32)id) return s_members[i].token;
    return 0;
}

unsigned int CoopUdp_TagOf(unsigned long long id)
{
    int i;
    for (i = 0; i < s_memberCount; i++)
        if (s_members[i].id == (shn_u32)id) return s_members[i].tag;
    return 0;
}

int CoopUdp_RoomListGetEx(int i, int* hostTag, int* hostPing, int* held)
{
    if (i < 0 || i >= s_roomCount) return 0;
    if (hostTag)  *hostTag  = s_rooms[i].hostTag;
    if (hostPing) *hostPing = (s_rooms[i].hostPing == 0xFFFF) ? -1 : (int)s_rooms[i].hostPing;
    if (held)     *held     = s_rooms[i].held;
    return 1;
}

void CoopUdp_Kick(unsigned long long id)
{
    shn_u8 buf[SHNET_HDR_SIZE + 4];
    int    off = SHNET_HDR_SIZE;
    if (!s_connected || !s_room || s_hostId != s_selfId) return;
    ShnPutU32(buf, &off, (shn_u32)id);
    ShnPutHeader(buf, SHNET_MSG_ROOM_KICK, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(buf, off);
}

void CoopUdp_Leave(void)
{
    if (s_connected && s_room) CoopUdp_SendSimple(SHNET_MSG_ROOM_LEAVE);
    s_room = 0; s_memberCount = 0;
    s_pendCreate = 0; s_pendJoin = 0; s_pendJoinSet = 0;
}

void CoopUdp_Disconnect(void)
{
    CoopUdp_Leave();
    CoopUdp_StopServer(); /* if we were the listen host, tear the relay down too */
    s_shared     = 0;     /* stop riding the living-world link (it stays up) */
    s_haveServer = 0;
    s_connected  = 0;
    s_session    = 0;
    s_selfId     = 0;
    CoopUdp_SetStatus("");
}

void CoopUdp_Tick(unsigned int nowMs)
{
    if (!s_inited) return;

    if (s_shared)
    {
        /* The living-world link carries co-op; room/relay packets arrive via
         * CoopUdp_OnWorldPacket. Just track its session/self, and stand down if
         * that link dropped. */
        if (!ShNet_WorldConnected())
        {
            s_shared = 0; s_connected = 0; s_haveServer = 0;
            s_room = 0; s_hostId = 0; s_memberCount = 0;
            CoopUdp_SetStatus("");
            return;
        }
        s_session = ShNet_WorldSession();
        s_selfId  = ShNet_WorldSelfId();
        return;
    }

    if (!s_haveServer) return;

    if (!s_connected)
    {
        if (nowMs - s_lastHelloMs >= COOPUDP_HELLO_MS)
        {
            s_lastHelloMs = nowMs;
            CoopUdp_SendHello();
        }
    }
    else
    {
        if (nowMs - s_lastPingMs >= COOPUDP_PING_MS)
        {
            shn_u8 buf[SHNET_HDR_SIZE + 4];
            int    off = SHNET_HDR_SIZE;
            s_lastPingMs = nowMs;
            ShnPutU32(buf, &off, nowMs);
            ShnPutHeader(buf, SHNET_MSG_PING, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
            CoopUdp_SendRaw(buf, off);
        }
        if (s_lastRxMs && nowMs - s_lastRxMs > COOPUDP_TIMEOUT_MS)
        {
            /* Lost the server: fall back to reconnecting. */
            s_connected = 0;
            s_room = 0; s_memberCount = 0;
            CoopUdp_SetStatus("Lost the server, reconnecting...");
        }
    }

    CoopUdp_Drain(nowMs);
}

int                CoopUdp_Connected(void) { return s_connected; }
int                CoopUdp_Active(void)    { return s_connected && s_room != 0; }
int                CoopUdp_IsHost(void)    { return s_room != 0 && s_hostId == s_selfId; }
unsigned long long CoopUdp_HostId(void)    { return s_room != 0 ? (unsigned long long)s_hostId : 0; }
unsigned long long CoopUdp_SelfId(void)    { return (unsigned long long)s_selfId; }
unsigned long long CoopUdp_RoomId(void)    { return (unsigned long long)s_room; }
int                CoopUdp_MemberCount(void) { return s_memberCount; }

unsigned long long CoopUdp_Member(int i)
{
    return (i >= 0 && i < s_memberCount) ? (unsigned long long)s_members[i].id : 0;
}

const char* CoopUdp_NameOf(unsigned long long id)
{
    int i;
    for (i = 0; i < s_memberCount; i++)
        if ((unsigned long long)s_members[i].id == id) return s_members[i].name;
    return "";
}

void CoopUdp_StatusLine(char* out, int cap)
{
    if (!out || cap <= 0) return;
    if (s_room)
    {
        snprintf(out, cap, "Room %u  -  %d player%s%s", (unsigned)s_room,
                 s_memberCount, s_memberCount == 1 ? "" : "s",
                 CoopUdp_IsHost() ? "  (hosting)" : "");
    }
    else
    {
        SDL_strlcpy(out, s_status, (size_t)cap);
    }
}

int CoopUdp_Send(unsigned long long to, const unsigned char* buf, int len)
{
    shn_u8 out[SHNET_MTU];
    int    off = SHNET_HDR_SIZE;
    if (!s_connected || !s_room || len <= 0) return 0;
    if (len > SHNET_MAX_PAYLOAD - 4) return 0;
    ShnPutU32(out, &off, (shn_u32)to);           /* target member, 0 = whole room */
    memcpy(out + off, buf, (size_t)len); off += len;
    ShnPutHeader(out, SHNET_MSG_COOP_RELAY, (shn_u16)(off - SHNET_HDR_SIZE), s_session);
    CoopUdp_SendRaw(out, off);
    return len;
}

int CoopUdp_Recv(unsigned long long* from, unsigned char* buf, int cap)
{
    int len;
    if (s_rxTail == s_rxHead) return 0;
    len = s_rx[s_rxTail].len;
    if (len > cap) len = cap;
    if (from) *from = (unsigned long long)s_rx[s_rxTail].from;
    memcpy(buf, s_rx[s_rxTail].buf, (size_t)len);
    s_rxTail = (s_rxTail + 1) % COOPUDP_RX_RING;
    return len;
}

int CoopUdp_RoomListCount(void) { return s_roomCount; }

int CoopUdp_RoomListGet(int i, unsigned short* code, int* players, int* max, int* map,
                        char* host, int hostCap)
{
    if (i < 0 || i >= s_roomCount) return 0;
    if (code)    *code    = s_rooms[i].code;
    if (players) *players = s_rooms[i].players;
    if (max)     *max     = s_rooms[i].max;
    if (map)     *map     = (s_rooms[i].map == 0xFF) ? -1 : (int)s_rooms[i].map;
    if (host && hostCap > 0) SDL_strlcpy(host, s_rooms[i].host, (size_t)hostCap);
    return 1;
}
