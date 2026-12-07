/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * shnet_selftest.c - drives a running sh_master with two synthetic players and
 * checks that the protocol does what sh_net_proto.h says it does.
 *
 * The game client cannot be unit tested (it needs an engine, a window and a
 * disc image), but everything it says on the wire can be. This program speaks
 * the same protocol from the same header, so a mismatch between the two ends
 * shows up here in a second rather than as "ghosts do not appear" after a
 * ten-minute build and a manual playthrough.
 *
 *   gcc -O2 -I../pc_port/include shnet_selftest.c -o shnet_selftest.exe -lws2_32
 *   sh_master -p 27899 -d selftest.db -i 100 --max 128 &
 *   shnet_selftest 127.0.0.1 27899 [password]
 *
 * -i 100 because every synthetic player shares 127.0.0.1, and the crowd test
 * needs more of them than the default per-address cap allows.
 *
 *   sh_master -p 27899 --ws 27900 -d selftest.db -i 100 --max 128 &
 *   shnet_selftest --ws 27900 127.0.0.1 27899
 * runs every check with the synthetic players on WebSocket instead, the way
 * the browser build connects.
 */
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET    TSock;
typedef int       TSockLen;
#define T_SLEEP(ms) Sleep(ms)
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
typedef int       TSock;
typedef socklen_t TSockLen;
#define T_SLEEP(ms) usleep((ms) * 1000)
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sh_net_proto.h"
#include "sh_net_chat_filter.h" /* what the server masks in a typed word */

static int g_fail;

#define CHECK(cond, ...)                                     \
    do {                                                     \
        if (cond) { printf("  ok   " __VA_ARGS__); printf("\n"); }      \
        else      { printf("  FAIL " __VA_ARGS__); printf("\n"); g_fail++; } \
    } while (0)

static unsigned short g_wsPort; /* --ws: talk WebSocket to this TCP port */
static char           g_adminKey[SHNET_ADMIN_KEY_MAX + 1];

typedef struct
{
    TSock              sock;
    int                rlen;      /* WebSocket: bytes of rbuf not yet parsed */
    shn_u8             rbuf[8192];
    struct sockaddr_in server;
    shn_u32            session;
    shn_u32            playerId;
    char               name[SHNET_NAME_MAX];
    const char*        build; /* NULL = "selftest" */
    shn_u32            caps;  /* SHNET_CAP_*: 0 = the older HELLO without uid or caps */
    shn_u16            tag;   /* from WELCOME, when the server sends one */
} Peer;

static void PeerSetNonBlocking(TSock s)
{
#if defined(_WIN32)
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

/* Blocking connect and HTTP upgrade, then non-blocking like the UDP peer. */
static void PeerOpenWs(Peer* p, const char* host)
{
    struct sockaddr_in a;
    char               req[256];
    int                n, got = 0;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons(g_wsPort);
    a.sin_addr.s_addr = inet_addr(host);
    p->sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connect(p->sock, (struct sockaddr*)&a, sizeof(a)) != 0)
    {
        printf("  FAIL cannot connect to WebSocket port %u\n", (unsigned)g_wsPort);
        g_fail++;
        return;
    }
    n = snprintf(req, sizeof(req),
                 "GET / HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n", host);
    send(p->sock, req, n, 0);
    while (got < (int)sizeof(p->rbuf) - 1)
    {
        n = (int)recv(p->sock, (char*)p->rbuf + got, (int)sizeof(p->rbuf) - 1 - got, 0);
        if (n <= 0) break;
        got += n;
        p->rbuf[got] = 0;
        if (strstr((char*)p->rbuf, "\r\n\r\n")) break;
    }
    {
        char* end = strstr((char*)p->rbuf, "\r\n\r\n");
        /* RFC 6455's own sample key, so the expected answer is its sample too. */
        if (!end || strncmp((char*)p->rbuf, "HTTP/1.1 101", 12) != 0 ||
            !strstr((char*)p->rbuf, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="))
        {
            printf("  FAIL WebSocket upgrade refused\n");
            g_fail++;
            return;
        }
        end += 4;
        p->rlen = got - (int)(end - (char*)p->rbuf);
        memmove(p->rbuf, end, (size_t)p->rlen);
    }
    PeerSetNonBlocking(p->sock);
}

static void PeerOpen(Peer* p, const char* host, unsigned short port, const char* name)
{
    memset(p, 0, sizeof(*p));
    if (g_wsPort)
    {
        snprintf(p->name, sizeof(p->name), "%s", name);
        PeerOpenWs(p, host);
        return;
    }
    p->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    p->server.sin_family      = AF_INET;
    p->server.sin_port        = htons(port);
    p->server.sin_addr.s_addr = inet_addr(host);
    snprintf(p->name, sizeof(p->name), "%s", name);
#if defined(_WIN32)
    { u_long nb = 1; ioctlsocket(p->sock, FIONBIO, &nb); }
#else
    { int fl = fcntl(p->sock, F_GETFL, 0); fcntl(p->sock, F_SETFL, fl | O_NONBLOCK); }
#endif
    {
        struct sockaddr_in any;
        memset(&any, 0, sizeof(any));
        any.sin_family      = AF_INET;
        any.sin_addr.s_addr = INADDR_ANY;
        bind(p->sock, (struct sockaddr*)&any, sizeof(any));
    }
}

static void PeerSend(Peer* p, const shn_u8* buf, int len)
{
    if (g_wsPort)
    {
        shn_u8 f[SHNET_MTU + 8];
        int    o = 0, i;
        static const shn_u8 mask[4] = { 0x12, 0x34, 0x56, 0x78 };
        if (len > SHNET_MTU) return;
        f[o++] = 0x82;
        if (len < 126) f[o++] = (shn_u8)(0x80 | len);
        else { f[o++] = 0x80 | 126; f[o++] = (shn_u8)(len >> 8); f[o++] = (shn_u8)len; }
        memcpy(f + o, mask, 4);
        o += 4;
        for (i = 0; i < len; i++) f[o++] = (shn_u8)(buf[i] ^ mask[i & 3]);
        send(p->sock, (const char*)f, o, 0);
        return;
    }
    sendto(p->sock, (const char*)buf, (size_t)len, 0,
           (struct sockaddr*)&p->server, (TSockLen)sizeof(p->server));
}

/* One datagram out of the WebSocket stream, or 0 when none is whole yet. */
static int PeerRecvWs(Peer* p, shn_u8* out, int cap)
{
    for (;;)
    {
        if (p->rlen >= 2)
        {
            int len = p->rbuf[1] & 0x7F, hdr = 2, op = p->rbuf[0] & 0x0F;
            if (len == 126)
            {
                if (p->rlen < 4) goto more;
                len = (p->rbuf[2] << 8) | p->rbuf[3];
                hdr = 4;
            }
            if (p->rlen >= hdr + len)
            {
                int n = (op == 0x2 && len <= cap) ? len : 0;
                if (n) memcpy(out, p->rbuf + hdr, (size_t)n);
                memmove(p->rbuf, p->rbuf + hdr + len, (size_t)(p->rlen - hdr - len));
                p->rlen -= hdr + len;
                if (n) return n;
                continue;
            }
        }
    more:
        {
            int n = (int)recv(p->sock, (char*)p->rbuf + p->rlen, (int)sizeof(p->rbuf) - p->rlen, 0);
            if (n <= 0) return 0;
            p->rlen += n;
        }
    }
}

/* Waits up to `ms` for a datagram of `want`, returning its payload length or
 * -1. Everything else that arrives is discarded, which is what makes this
 * usable for "did the SNAPSHOT come" while PONGs are also in flight. */
static int PeerWait(Peer* p, int want, int ms, shn_u8* payOut, int payCap)
{
    unsigned int spent = 0;
    while (spent < (unsigned int)ms)
    {
        shn_u8  buf[SHNET_MTU];
        int     n = g_wsPort ? PeerRecvWs(p, buf, (int)sizeof(buf))
                             : (int)recv(p->sock, (char*)buf, sizeof(buf), 0);
        if (n > 0)
        {
            shn_u8  type;
            shn_u16 payLen;
            shn_u32 session;
            if (ShnParseHeader(buf, n, &type, &payLen, &session) && type == want)
            {
                if (payOut && payLen <= (shn_u16)payCap)
                {
                    memcpy(payOut, buf + SHNET_HDR_SIZE, payLen);
                }
                return (int)payLen;
            }
            continue;
        }
        T_SLEEP(10);
        spent += 10;
    }
    return -1;
}

static const char* g_password = ""; /* argv[3], when the server runs with -w */

static void PeerSimple(Peer* p, int type);

/* withCookie = 0 sends the outdated layout (no cookie field at all). */
static void PeerSendHello(Peer* p, shn_u32 reconnect, int withCookie, shn_u32 cookie)
{
    shn_u8 buf[SHNET_HDR_SIZE + 128];
    int    off = SHNET_HDR_SIZE;

    ShnPutU16(buf, &off, SHNET_PROTO_VER);
    ShnPutU8(buf, &off, 0);
    ShnPutU8(buf, &off, 0);
    ShnPutU32(buf, &off, reconnect);
    ShnPutStr(buf, &off, p->name, SHNET_NAME_MAX);
    ShnPutStr(buf, &off, p->build ? p->build : "selftest", SHNET_BUILD_MAX);
    ShnPutU32(buf, &off, withCookie ? ShnPasswordProof(g_password, cookie) : 0);
    if (withCookie)
    {
        ShnPutU32(buf, &off, cookie);
        if (p->caps)
        {
            ShnPutU32(buf, &off, 0); /* uid */
            ShnPutU32(buf, &off, p->caps);
        }
    }
    ShnPutHeader(buf, SHNET_MSG_HELLO, (shn_u16)(off - SHNET_HDR_SIZE), 0);
    PeerSend(p, buf, off);
}

/* The real handshake: HELLO with no cookie, CHALLENGE back, HELLO again
 * echoing it, then WELCOME. */
static int PeerHelloAs(Peer* p, shn_u32 reconnect)
{
    shn_u8  pay[SHNET_MAX_PAYLOAD];
    shn_u32 cookie;
    int     n, o = 0;

    PeerSendHello(p, reconnect, 1, 0);
    n = PeerWait(p, SHNET_MSG_CHALLENGE, 2000, pay, sizeof(pay));
    if (n < 4)
    {
        return 0;
    }
    cookie = ShnGetU32(pay, &o);

    PeerSendHello(p, reconnect, 1, cookie);
    n = PeerWait(p, SHNET_MSG_WELCOME, 2000, pay, sizeof(pay));
    if (n < 8)
    {
        return 0;
    }
    o = 0;
    p->session  = ShnGetU32(pay, &o);
    p->playerId = ShnGetU32(pay, &o);
    if (n >= 16 + SHNET_SERVER_MAX + SHNET_MOTD_MAX + 4)
    {
        o = 16 + SHNET_SERVER_MAX + SHNET_MOTD_MAX;
        p->tag = ShnGetU16(pay, &o);
    }
    return 1;
}

static int PeerHello(Peer* p)
{
    return PeerHelloAs(p, 0);
}

static int RosterTotal(Peer* p)
{
    shn_u8 pay[SHNET_MAX_PAYLOAD];
    int    n, o = 0;
    PeerSimple(p, SHNET_MSG_ROSTER_REQ);
    n = PeerWait(p, SHNET_MSG_ROSTER, 1500, pay, sizeof(pay));
    if (n < 2)
    {
        return -1;
    }
    return (int)ShnGetU16(pay, &o);
}

static void PeerRelay(Peer* p, const shn_u8* inner, int innerLen)
{
    shn_u8 buf[SHNET_MTU];
    int    off = SHNET_HDR_SIZE;
    ShnPutU32(buf, &off, 0);
    memcpy(buf + off, inner, (size_t)innerLen);
    off += innerLen;
    ShnPutHeader(buf, SHNET_MSG_COOP_RELAY, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

static void PeerState(Peer* p, int mapIdx, int x, int y, int z, int rotY, int flags)
{
    shn_u8 buf[SHNET_HDR_SIZE + 64];
    int    off = SHNET_HDR_SIZE;
    static shn_u32 seq;

    ShnPutU32(buf, &off, ++seq);
    ShnPutU8(buf, &off, (shn_u8)mapIdx);
    ShnPutU8(buf, &off, 0);
    ShnPutU8(buf, &off, (shn_u8)flags);
    ShnPutU8(buf, &off, 0);
    ShnPutS32(buf, &off, x);
    ShnPutS32(buf, &off, y);
    ShnPutS32(buf, &off, z);
    ShnPutS16(buf, &off, (shn_s16)rotY);
    ShnPutS16(buf, &off, 100);
    ShnPutU16(buf, &off, 1);
    ShnPutU16(buf, &off, 2);
    ShnPutHeader(buf, SHNET_MSG_STATE, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

static void PeerPlace(Peer* p, int kind, int mapIdx, int x, int y, int z,
                      int phraseA, int wordA)
{
    shn_u8 buf[SHNET_HDR_SIZE + 64];
    int    off = SHNET_HDR_SIZE;

    ShnPutU8(buf, &off, (shn_u8)kind);
    ShnPutU8(buf, &off, (shn_u8)mapIdx);
    ShnPutU16(buf, &off, (shn_u16)phraseA);
    ShnPutU16(buf, &off, (shn_u16)wordA);
    ShnPutU16(buf, &off, 0xFFFF);
    ShnPutU16(buf, &off, 0xFFFF);
    ShnPutU16(buf, &off, 0);
    ShnPutS32(buf, &off, x);
    ShnPutS32(buf, &off, y);
    ShnPutS32(buf, &off, z);
    ShnPutS16(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutHeader(buf, SHNET_MSG_MEMO_PLACE, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

static void PeerSimple(Peer* p, int type)
{
    shn_u8 buf[SHNET_HDR_SIZE];
    ShnPutHeader(buf, (shn_u8)type, 0, p->session);
    PeerSend(p, buf, SHNET_HDR_SIZE);
}

static void PeerChat(Peer* p, int scope, const char* text)
{
    shn_u8 buf[SHNET_HDR_SIZE + 4 + SHNET_CHAT_MAX];
    int    off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)scope);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutStr(buf, &off, text, SHNET_CHAT_MAX);
    ShnPutHeader(buf, SHNET_MSG_CHAT_SAY, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

/* A message whose word was typed: no word index, the text after the fixed part. */
static void PeerPlaceTyped(Peer* p, int mapIdx, int x, int z, int phraseA, const char* typed)
{
    shn_u8 buf[SHNET_HDR_SIZE + 96];
    int    off = SHNET_HDR_SIZE;

    ShnPutU8(buf, &off, SHNET_MARK_MEMO);
    ShnPutU8(buf, &off, (shn_u8)mapIdx);
    ShnPutU16(buf, &off, (shn_u16)phraseA);
    ShnPutU16(buf, &off, SHNET_MEMO_NONE);
    ShnPutU16(buf, &off, 0xFFFF);
    ShnPutU16(buf, &off, 0xFFFF);
    ShnPutU16(buf, &off, 0);
    ShnPutS32(buf, &off, x);
    ShnPutS32(buf, &off, 0);
    ShnPutS32(buf, &off, z);
    ShnPutS16(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutStr(buf, &off, typed, SHNET_MEMO_TEXT_MAX);
    ShnPutHeader(buf, SHNET_MSG_MEMO_PLACE, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

static void PeerRate(Peer* p, shn_u32 memoId, int delta)
{
    shn_u8 buf[SHNET_HDR_SIZE + 8];
    int    off = SHNET_HDR_SIZE;
    ShnPutU32(buf, &off, memoId);
    ShnPutU8(buf, &off, (shn_u8)(signed char)delta);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutHeader(buf, SHNET_MSG_MEMO_RATE, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

static void PeerAdmin(Peer* p, int op, shn_u32 arg, unsigned long long proof)
{
    shn_u8 buf[SHNET_HDR_SIZE + 16];
    int    off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)op);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutU32(buf, &off, arg);
    ShnPutU32(buf, &off, (shn_u32)(proof & 0xFFFFFFFFu));
    ShnPutU32(buf, &off, (shn_u32)(proof >> 32));
    ShnPutHeader(buf, SHNET_MSG_ADMIN, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

/* 1 when a toast holding this text arrives in time. Others (someone joining)
 * come on the same type, so the first one is not necessarily it. */
static int PeerWaitEventText(Peer* p, const char* text, int ms)
{
    shn_u8       pay[SHNET_MAX_PAYLOAD];
    const size_t want = strlen(text);
    int          tries;
    for (tries = 0; tries < 8; tries++)
    {
        const int n = PeerWait(p, SHNET_MSG_EVENT, ms, pay, sizeof(pay));
        int       i;
        if (n < 0)
        {
            return 0;
        }
        for (i = 0; i + (int)want <= n; i++)
        {
            if (!memcmp(pay + i, text, want))
            {
                return 1;
            }
        }
    }
    return 0;
}

/* One entry of a list or a push as a client that sent SHNET_CAP_MEMO2 reads it. */
typedef struct
{
    shn_u32 id;
    int     kind, wordA, likes, dislikes, mine, entryLen, count;
    char    text[SHNET_MEMO_TEXT_MAX];
} MemoRead;

/* The entry with this id out of a MEMO_LIST payload; 0 when it is not there. */
static int MemoFind(const shn_u8* pay, int n, shn_u32 id, MemoRead* out)
{
    int o = 2, i, count;
    memset(out, 0, sizeof(*out));
    if (n < 8)
    {
        return 0;
    }
    count = (int)ShnGetU16(pay, &o);
    out->count    = count;
    out->entryLen = count > 0 ? (n - 8) / count : 0;
    for (i = 0; i < count; i++)
    {
        int at = 8 + i * out->entryLen;
        if (ShnGetU32(pay, &at) != id)
        {
            continue;
        }
        out->id = id;
        at += 4;
        out->kind = (int)ShnGetU8(pay, &at);
        at += 1 + 2 + 2;
        out->wordA = (int)ShnGetU16(pay, &at);
        if (out->entryLen >= SHNET_MEMO_ENTRY_V2)
        {
            at = 8 + i * out->entryLen + SHNET_MEMO_ENTRY_NAMED;
            out->likes    = (int)ShnGetU16(pay, &at);
            out->dislikes = (int)ShnGetU16(pay, &at);
            out->mine     = (int)(signed char)ShnGetU8(pay, &at);
            at++;
            ShnGetStr(pay, &at, SHNET_MEMO_TEXT_MAX, out->text, SHNET_MEMO_TEXT_MAX);
        }
        return 1;
    }
    return 0;
}

static void PeerQueryMemos(Peer* p, int mapIdx)
{
    shn_u8 buf[SHNET_HDR_SIZE + 8];
    int    off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)mapIdx);
    ShnPutU8(buf, &off, 0xFF);
    ShnPutU16(buf, &off, 0);
    ShnPutU32(buf, &off, 0);
    ShnPutHeader(buf, SHNET_MSG_MEMO_QUERY, (shn_u16)(off - SHNET_HDR_SIZE), p->session);
    PeerSend(p, buf, off);
}

/* --votes 1 | 2 [--memo ID]: the two halves of the restart check that
 * store_selftest.sh runs around a restart of the server on the same store.
 * The first leaves a message with a typed word, likes it from another player
 * and prints its id. The second expects the like, the typed word and the fact
 * that this address voted to have survived, and a second like to be refused:
 * a like is a day of a message's life, so a restart must neither lose one nor
 * let it be cast again. */
static int VotesAcrossRestart(const char* host, unsigned short port, int half, shn_u32 id)
{
    Peer     c, d;
    MemoRead r;
    shn_u8   pay[SHNET_MAX_PAYLOAD];
    int      n, o = 0, tries;

    memset(&r, 0, sizeof(r));
    PeerOpen(&d, host, port, "VoteReader");
    d.caps = SHNET_CAP_MEMO2;
    if (half == 1)
    {
        PeerOpen(&c, host, port, "VoteAuthor");
        c.caps = SHNET_CAP_MEMO2;
        CHECK(PeerHello(&c) && PeerHello(&d), "two players joined");
        PeerState(&c, 7, 10 << 12, 0, 10 << 12, 0, SHNET_PF_ALIVE);
        PeerState(&d, 7, 11 << 12, 0, 10 << 12, 0, SHNET_PF_ALIVE);
        T_SLEEP(150);
        PeerPlaceTyped(&c, 7, 10 << 12, 10 << 12, 3, "kept across a restart");
        n = PeerWait(&c, SHNET_MSG_MEMO_ACK, 1500, pay, sizeof(pay));
        CHECK(n >= 8, "a message with a typed word was left");
        if (n >= 8)
        {
            id = ShnGetU32(pay, &o);
        }
        PeerRate(&d, id, 1);
        /* The reader is sent the new message first and the vote's totals after. */
        for (tries = 0; tries < 4 && r.likes != 1; tries++)
        {
            n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
            if (n <= 0 || !MemoFind(pay, n, id, &r))
            {
                break;
            }
        }
        CHECK(r.likes == 1 && r.mine == 1, "another player liked it (%d for, own vote %d)", r.likes, r.mine);
        PeerSimple(&c, SHNET_MSG_BYE);
        printf("VOTED_ID=%u\n", (unsigned)id);
    }
    else
    {
        CHECK(PeerHello(&d), "the same player joined the restarted server");
        PeerState(&d, 7, 11 << 12, 0, 10 << 12, 0, SHNET_PF_ALIVE);
        T_SLEEP(150);
        PeerQueryMemos(&d, 7);
        n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r), "the message is still there after the restart");
        CHECK(r.likes == 1 && r.dislikes == 0, "with its like (%d for, %d against)", r.likes, r.dislikes);
        CHECK(!strcmp(r.text, "kept across a restart"), "and its typed word (\"%s\")", r.text);
        CHECK(r.mine == 1, "and the server still knows this address cast that like (own vote %d)", r.mine);
        PeerRate(&d, id, 1);
        CHECK(PeerWait(&d, SHNET_MSG_MEMO_LIST, 600, pay, sizeof(pay)) < 0, "so a second like from it is refused");
        PeerQueryMemos(&d, 7);
        n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r) && r.likes == 1, "and the total stays at one like (%d)", r.likes);
    }
    PeerSimple(&d, SHNET_MSG_BYE);
    printf("\n%s (%d failures)\n", g_fail ? "FAILED" : "PASSED", g_fail);
    return g_fail ? 1 : 0;
}

int main(int argc, char** argv)
{
    int     votesHalf = 0;
    shn_u32 votesMemo = 0;
    /* --adminkey KEY: the running server's admin key (its console's "adminkey
     * new" prints one), to try a removal that should succeed. */
    while (argc > 2 && (!strcmp(argv[1], "--ws") || !strcmp(argv[1], "--adminkey") ||
                        !strcmp(argv[1], "--votes") || !strcmp(argv[1], "--memo")))
    {
        if (!strcmp(argv[1], "--ws"))         g_wsPort = (unsigned short)atoi(argv[2]);
        else if (!strcmp(argv[1], "--votes")) votesHalf = atoi(argv[2]);
        else if (!strcmp(argv[1], "--memo"))  votesMemo = (shn_u32)strtoul(argv[2], NULL, 10);
        else                                  snprintf(g_adminKey, sizeof(g_adminKey), "%s", argv[2]);
        argc -= 2;
        argv += 2;
    }
    const char*    host = (argc > 1) ? argv[1] : "127.0.0.1";
    unsigned short port = (unsigned short)((argc > 2) ? atoi(argv[2]) : SHNET_DEFAULT_PORT);
    Peer           a, b;
    shn_u8         pay[SHNET_MAX_PAYLOAD];
    int            n;

#if defined(_WIN32)
    { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); }
#endif

    if (argc > 3)
    {
        g_password = argv[3];
    }
    if (votesHalf)
    {
        return VotesAcrossRestart(host, port, votesHalf, votesMemo);
    }
    printf("Silent Hill Online protocol self-test against %s:%u%s\n\n", host, (unsigned)port,
           g_wsPort ? " over WebSocket" : "");

    /* --- entry sizes must agree with what both ends serialize --- */
    printf("wire layout\n");
    CHECK(SHNET_HDR_SIZE == 12, "header is 12 bytes");
    CHECK(SHNET_SNAP_ENTRY == 24 && SHNET_SNAP_MAX >= 32,
          "snapshot entry 24B, %d per datagram", SHNET_SNAP_MAX);
    CHECK(SHNET_HDR_SIZE + 8 + SHNET_SNAP_MAX * SHNET_SNAP_ENTRY <= SHNET_MTU,
          "a full snapshot fits the MTU");
    CHECK(SHNET_HDR_SIZE + 8 + SHNET_ROSTER_MAX * SHNET_ROSTER_ENTRY <= SHNET_MTU,
          "a full roster page fits the MTU");
    CHECK(SHNET_HDR_SIZE + 8 + SHNET_MEMO_MAX * SHNET_MEMO_ENTRY <= SHNET_MTU,
          "a full memo page fits the MTU");

    /* --- serialization round-trips --- */
    printf("\nserialization\n");
    {
        shn_u8 buf[64];
        int    o = 0;
        char   s[SHNET_NAME_MAX];
        ShnPutU32(buf, &o, 0xDEADBEEFu);
        ShnPutS32(buf, &o, -123456);
        ShnPutS16(buf, &o, -4321);
        ShnPutStr(buf, &o, "Harry Mason 12345678901234567890", SHNET_NAME_MAX);
        o = 0;
        CHECK(ShnGetU32(buf, &o) == 0xDEADBEEFu, "u32 round-trips");
        CHECK(ShnGetS32(buf, &o) == -123456, "negative s32 round-trips");
        CHECK(ShnGetS16(buf, &o) == -4321, "negative s16 round-trips");
        ShnGetStr(buf, &o, SHNET_NAME_MAX, s, SHNET_NAME_MAX);
        CHECK(strlen(s) == SHNET_NAME_MAX - 1, "an over-long name is truncated, not overflowed");
        CHECK(o == 4 + 4 + 2 + SHNET_NAME_MAX, "the cursor advanced by exactly the field widths");
    }
    {
        shn_u8  buf[SHNET_HDR_SIZE];
        shn_u8  type;
        shn_u16 len;
        shn_u32 sess;
        ShnPutHeader(buf, SHNET_MSG_STATE, 28, 0x12345678u);
        CHECK(ShnParseHeader(buf, SHNET_HDR_SIZE, &type, &len, &sess) == 0,
              "a header claiming more payload than arrived is rejected");
        ShnPutHeader(buf, SHNET_MSG_PING, 0, 0x12345678u);
        CHECK(ShnParseHeader(buf, SHNET_HDR_SIZE, &type, &len, &sess) == 1 &&
              type == SHNET_MSG_PING && sess == 0x12345678u,
              "a valid header parses");
        buf[0] = 'X';
        CHECK(ShnParseHeader(buf, SHNET_HDR_SIZE, &type, &len, &sess) == 0,
              "a datagram with the wrong magic is rejected");
    }

    /* --- live server --- */
    printf("\nhandshake\n");
    PeerOpen(&a, host, port, "TestHarry");
    PeerOpen(&b, host, port, "TestCybil");
    CHECK(PeerHello(&a), "player A got a WELCOME (session %08X, id %u)", a.session, a.playerId);
    CHECK(PeerHello(&b), "player B got a WELCOME (session %08X, id %u)", b.session, b.playerId);
    CHECK(a.session != b.session && a.playerId != b.playerId,
          "the two players got distinct identities");
    if (!a.session || !b.session)
    {
        printf("\nno server on %s:%u - start sh_master first\n", host, (unsigned)port);
        return 1;
    }
    {
        Peer x;
        int  before, after;

        PeerOpen(&x, host, port, "TestOldClient");
        PeerSendHello(&x, 0, 0, 0);
        n = PeerWait(&x, SHNET_MSG_REJECT, 1500, pay, sizeof(pay));
        CHECK(n >= 1 && pay[0] == SHNET_REJ_VERSION,
              "an old-layout HELLO (no cookie) is told to update (REJECT_VERSION)");

        before = RosterTotal(&a);
        PeerOpen(&x, host, port, "TestForger");
        PeerSendHello(&x, 0, 1, 0x12345678u);
        n = PeerWait(&x, SHNET_MSG_CHALLENGE, 1500, pay, sizeof(pay));
        CHECK(n == 4, "a HELLO with a wrong cookie gets a 4-byte CHALLENGE");
        n = PeerWait(&x, SHNET_MSG_WELCOME, 300, pay, sizeof(pay));
        after = RosterTotal(&a);
        CHECK(n < 0 && before >= 2 && after == before,
              "and no WELCOME and no slot (roster %d -> %d)", before, after);
    }

    printf("\nping\n");
    {
        shn_u8 buf[SHNET_HDR_SIZE + 8];
        int    off = SHNET_HDR_SIZE;
        ShnPutU32(buf, &off, 1234u);
        ShnPutHeader(buf, SHNET_MSG_PING, (shn_u16)(off - SHNET_HDR_SIZE), a.session);
        PeerSend(&a, buf, off);
        n = PeerWait(&a, SHNET_MSG_PONG, 1000, pay, sizeof(pay));
        CHECK(n >= 8, "PONG came back");
        if (n >= 8)
        {
            int o = 0;
            CHECK(ShnGetU32(pay, &o) == 1234u, "PONG echoed the client clock");
        }
    }

    printf("\nghosts\n");
    /* Both on map 5, a few metres apart. */
    PeerState(&a, 5, 10 << 12, 0, 20 << 12, 512, SHNET_PF_ALIVE);
    PeerState(&b, 5, 14 << 12, 0, 20 << 12, 1024, SHNET_PF_ALIVE | SHNET_PF_FLASHLIGHT);
    n = PeerWait(&a, SHNET_MSG_SNAPSHOT, 1500, pay, sizeof(pay));
    CHECK(n > 0, "A received a SNAPSHOT");
    if (n > 0)
    {
        int o = 0;
        int count;
        (void)ShnGetU32(pay, &o);
        count = (int)ShnGetU16(pay, &o);
        (void)ShnGetU16(pay, &o);
        CHECK(count == 1, "the snapshot holds exactly the other player (%d)", count);
        if (count == 1)
        {
            shn_u32 id = ShnGetU32(pay, &o);
            int chara  = ShnGetU8(pay, &o);
            int flags  = ShnGetU8(pay, &o);
            int x      = ShnGetS32(pay, &o);
            int y      = ShnGetS32(pay, &o);
            int z      = ShnGetS32(pay, &o);
            (void)chara; (void)y;
            CHECK(id == b.playerId, "it is player B");
            CHECK(x == (14 << 12) && z == (20 << 12), "B's world position survived the round trip");
            CHECK((flags & SHNET_PF_FLASHLIGHT) != 0, "B's flashlight flag survived");
        }
    }

    printf("\nmap isolation\n");
    PeerState(&b, 9, 14 << 12, 0, 20 << 12, 1024, SHNET_PF_ALIVE);
    T_SLEEP(150);
    PeerState(&a, 5, 10 << 12, 0, 20 << 12, 512, SHNET_PF_ALIVE);
    {
        /* B moved to another map, so A's next snapshot should be empty - and
         * the server sends nothing at all rather than an empty datagram. */
        int got = PeerWait(&a, SHNET_MSG_SNAPSHOT, 500, pay, sizeof(pay));
        CHECK(got < 0, "no snapshot once the other player is on a different map");
    }

    printf("\nroster\n");
    PeerSimple(&a, SHNET_MSG_ROSTER_REQ);
    n = PeerWait(&a, SHNET_MSG_ROSTER, 1500, pay, sizeof(pay));
    CHECK(n > 0, "ROSTER came back");
    if (n > 0)
    {
        int o = 0;
        int total = (int)ShnGetU16(pay, &o);
        int count = (int)ShnGetU16(pay, &o);
        int first = (int)ShnGetU16(pay, &o);
        int i;
        int sawA = 0, sawB = 0;
        (void)ShnGetU16(pay, &o);
        CHECK(total >= 2, "the server counts at least our two players (%d)", total);
        CHECK(first == 0, "the first page starts at index 0");
        for (i = 0; i < count; i++)
        {
            char    nm[SHNET_NAME_MAX];
            shn_u32 id = ShnGetU32(pay, &o);
            int     mp = ShnGetU8(pay, &o);
            (void)ShnGetU8(pay, &o);
            (void)ShnGetU8(pay, &o);
            (void)ShnGetU8(pay, &o);
            (void)ShnGetU16(pay, &o);
            (void)ShnGetU16(pay, &o);
            ShnGetStr(pay, &o, SHNET_NAME_MAX, nm, SHNET_NAME_MAX);
            if (id == a.playerId) { sawA = 1; CHECK(strcmp(nm, "TestHarry") == 0 && mp == 5,
                                                    "A listed as \"%s\" on map %d", nm, mp); }
            if (id == b.playerId) { sawB = 1; CHECK(strcmp(nm, "TestCybil") == 0 && mp == 9,
                                                    "B listed as \"%s\" on map %d", nm, mp); }
        }
        CHECK(sawA && sawB, "both players are in the roster");
    }

    printf("\nmarkers\n");
    /* Rejected placements must not start the per-player placement timer, or
     * the valid one right after would be refused too. */
    PeerPlace(&a, SHNET_MARK_MEMO, 5, 11 << 12, 0, 21 << 12, SHNET_MEMO_PHRASE_MAX, 7);
    n = PeerWait(&a, SHNET_MSG_MEMO_ACK, 600, pay, sizeof(pay));
    CHECK(n < 0, "a memo with an out-of-range phrase index is not accepted");
    PeerPlace(&a, SHNET_MARK_MEMO, 5, 11 << 12, 0, 21 << 12, 3, SHNET_MEMO_WORD_MAX);
    n = PeerWait(&a, SHNET_MSG_MEMO_ACK, 600, pay, sizeof(pay));
    CHECK(n < 0, "a memo with an out-of-range word index is not accepted");
    PeerPlace(&a, SHNET_MARK_MEMO, 5, SHNET_COORD_MAX + 1, 0, 21 << 12, 3, 7);
    n = PeerWait(&a, SHNET_MSG_MEMO_ACK, 600, pay, sizeof(pay));
    CHECK(n < 0, "a memo outside the world bounds is not accepted");
    PeerPlace(&a, SHNET_MARK_MEMO, 5, 11 << 12, 0, 21 << 12, 3, 7);
    n = PeerWait(&a, SHNET_MSG_MEMO_ACK, 1500, pay, sizeof(pay));
    CHECK(n >= 8, "the server acknowledged the placement");
    {
        shn_u8 extra[SHNET_MAX_PAYLOAD];
        PeerPlace(&a, SHNET_MARK_MEMO, 5, 12 << 12, 0, 22 << 12, 4, 8);
        CHECK(PeerWait(&a, SHNET_MSG_MEMO_ACK, 600, extra, sizeof(extra)) < 0,
              "a second memo within the placement gap is not accepted");
    }
    {
        shn_u32 placedId = 0;
        int     o = 0;
        if (n >= 8) placedId = ShnGetU32(pay, &o);

        PeerQueryMemos(&b, 5);
        n = PeerWait(&b, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0, "the OTHER player can read the map's markers");
        if (n > 0)
        {
            int o2 = 0;
            int mapIdx = ShnGetU8(pay, &o2);
            int count;
            (void)ShnGetU8(pay, &o2);
            count = (int)ShnGetU16(pay, &o2);
            (void)ShnGetU32(pay, &o2);
            CHECK(mapIdx == 5, "the list is for the map that was asked about");
            CHECK(count >= 1, "at least the marker just placed is in it (%d)", count);
            if (count >= 1)
            {
                shn_u32 id    = ShnGetU32(pay, &o2);
                shn_u32 owner = ShnGetU32(pay, &o2);
                int     kind  = ShnGetU8(pay, &o2);
                int     mp    = ShnGetU8(pay, &o2);
                int     rating = ShnGetS16(pay, &o2);
                int     pa    = ShnGetU16(pay, &o2);
                int     wa    = ShnGetU16(pay, &o2);
                int     x;
                (void)ShnGetU16(pay, &o2);
                (void)ShnGetU16(pay, &o2);
                x = ShnGetS32(pay, &o2);
                (void)mp; (void)rating;
                CHECK(id == placedId, "the id matches the acknowledgement");
                CHECK(owner == a.playerId, "the owner is player A");
                CHECK(kind == SHNET_MARK_MEMO, "the kind survived");
                CHECK(pa == 3 && wa == 7, "the phrase and word indices survived");
                CHECK(x == (11 << 12), "the marker's world X survived");
            }
        }

        printf("\nmap isolation for markers\n");
        PeerQueryMemos(&b, 9);
        n = PeerWait(&b, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0, "an empty map still gets an answer");
        if (n > 0)
        {
            int o2 = 2;
            CHECK(ShnGetU16(pay, &o2) == 0, "and the answer is zero markers");
        }

        printf("\ndeath dedupe\n");
        PeerPlace(&a, SHNET_MARK_DEATH, 5, 30 << 12, 0, 30 << 12, 0xFFFF, 0xFFFF);
        n = PeerWait(&a, SHNET_MSG_MEMO_ACK, 1000, pay, sizeof(pay));
        CHECK(n >= 8, "a death marker is accepted");
        PeerPlace(&a, SHNET_MARK_DEATH, 5, 30 << 12, 0, 30 << 12, 0xFFFF, 0xFFFF);
        n = PeerWait(&a, SHNET_MSG_MEMO_ACK, 600, pay, sizeof(pay));
        CHECK(n < 0, "a second death at the same spot is collapsed into the first");
    }

    /* Three more players on one map: two that read the newer entries and one
     * that plays a game from before them. All share this machine's address,
     * which is what the server counts votes by, so one vote is all the three
     * have between them. */
    printf("\nmessages: typed words, likes, removal\n");
    {
        Peer     c, d, e;
        MemoRead r;
        char     typed[SHNET_MEMO_TEXT_MAX], want[SHNET_MEMO_TEXT_MAX];
        shn_u32  id = 0;
        int      o;

        CHECK(SHNET_HDR_SIZE + 8 + SHNET_MEMO_V2_MAX * SHNET_MEMO_ENTRY_V2 <= SHNET_MTU && SHNET_MEMO_V2_MAX >= 8,
              "a page of the newer entries fits a datagram (%d of %d bytes)", SHNET_MEMO_V2_MAX, SHNET_MEMO_ENTRY_V2);
        CHECK(SHNET_MEMO_V2_MAX <= SHNET_MEMO_MAX, "and holds no more than an older reader accepts");

        PeerOpen(&c, host, port, "TestTyper");
        PeerOpen(&d, host, port, "TestReader");
        PeerOpen(&e, host, port, "TestOldGame");
        c.caps = d.caps = SHNET_CAP_MEMO2;
        CHECK(PeerHello(&c) && PeerHello(&d) && PeerHello(&e), "three more players joined");
        PeerState(&c, 6, 10 << 12, 0, 10 << 12, 0, SHNET_PF_ALIVE);
        PeerState(&d, 6, 11 << 12, 0, 10 << 12, 0, SHNET_PF_ALIVE);
        PeerState(&e, 6, 12 << 12, 0, 10 << 12, 0, SHNET_PF_ALIVE);
        T_SLEEP(150);

        PeerPlaceTyped(&c, 6, 10 << 12, 10 << 12, 3, "     ");
        CHECK(PeerWait(&c, SHNET_MSG_MEMO_ACK, 600, pay, sizeof(pay)) < 0, "a typed word of nothing but spaces is refused");

        /* The first word of the game's own filter, so that no slur is written here. */
        snprintf(typed, sizeof(typed), "  the %s here ", s_shnetBadWords[0].word);
        snprintf(want, sizeof(want), "the %s here", s_shnetBadWords[0].word);
        ShNetChat_Censor(want);
        PeerPlaceTyped(&c, 6, 10 << 12, 10 << 12, 3, typed);
        n = PeerWait(&c, SHNET_MSG_MEMO_ACK, 1500, pay, sizeof(pay));
        CHECK(n >= 8, "a message with a typed word is accepted");
        if (n >= 8)
        {
            o  = 0;
            id = ShnGetU32(pay, &o);
        }

        n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r), "a player standing on the map is shown it at once");
        CHECK(r.entryLen == SHNET_MEMO_ENTRY_V2, "in the newer entry (%d bytes)", r.entryLen);
        CHECK(r.wordA == SHNET_MEMO_NONE, "with no word index");
        CHECK(!strcmp(r.text, want) && strchr(r.text, '*') != NULL,
              "and the word trimmed and slur-masked by the server (\"%s\")", r.text);
        CHECK(r.likes == 0 && r.dislikes == 0 && r.mine == 0, "it starts with no votes");

        CHECK(PeerWait(&e, SHNET_MSG_MEMO_LIST, 500, pay, sizeof(pay)) < 0,
              "a game from before typed words is not sent it");
        PeerQueryMemos(&e, 6);
        n = PeerWait(&e, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && !MemoFind(pay, n, id, &r), "nor finds it when it asks for the map");

        PeerRate(&c, id, 1);
        CHECK(PeerWait(&d, SHNET_MSG_MEMO_LIST, 500, pay, sizeof(pay)) < 0, "its author cannot like it");

        PeerRate(&d, id, 1);
        n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r) && r.likes == 1 && r.dislikes == 0 && r.mine == 1,
              "a like comes back to the voter as the new total and as its own vote (%d for, %d against, own %d)",
              r.likes, r.dislikes, r.mine);
        n = PeerWait(&c, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r) && r.likes == 1, "and reaches the author standing there too");

        PeerRate(&d, id, -1);
        CHECK(PeerWait(&c, SHNET_MSG_MEMO_LIST, 500, pay, sizeof(pay)) < 0, "a second vote from the same address changes nothing");
        PeerQueryMemos(&d, 6);
        n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r) && r.likes == 1 && r.dislikes == 0, "the totals stand at one like");

        PeerAdmin(&d, SHNET_ADMIN_REMOVE, id, 0x1122334455667788ULL);
        CHECK(PeerWaitEventText(&d, "admin key", 1500), "a remove without the admin key is refused, and says so");
        PeerQueryMemos(&d, 6);
        n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
        CHECK(n > 0 && MemoFind(pay, n, id, &r), "and the message is still there");

        if (g_adminKey[0])
        {
            PeerAdmin(&d, SHNET_ADMIN_REMOVE, id, ShnAdminProof(g_adminKey, d.session, d.playerId, SHNET_ADMIN_REMOVE, id));
            n = PeerWait(&c, SHNET_MSG_MEMO_GONE, 1500, pay, sizeof(pay));
            o = 0;
            CHECK(n >= 8 && ShnGetU32(pay, &o) == id && pay[5] == SHNET_GONE_REMOVED,
                  "with the key it is removed, and a player standing there is told it went");
            CHECK(PeerWaitEventText(&d, "removed", 1500), "the admin is told it was done");
            PeerQueryMemos(&d, 6);
            n = PeerWait(&d, SHNET_MSG_MEMO_LIST, 1500, pay, sizeof(pay));
            CHECK(n > 0 && !MemoFind(pay, n, id, &r), "and it is gone from the map");
            PeerAdmin(&c, SHNET_ADMIN_REMOVE, id, ShnAdminProof(g_adminKey, d.session, d.playerId, SHNET_ADMIN_REMOVE, id));
            CHECK(PeerWaitEventText(&c, "admin key", 1500), "one player's proof is no use to another");
        }
        else
        {
            printf("  (no --adminkey given: removal with the key not tried)\n");
        }
        PeerSimple(&c, SHNET_MSG_BYE);
        PeerSimple(&d, SHNET_MSG_BYE);
        PeerSimple(&e, SHNET_MSG_BYE);
    }

    printf("\nchat\n");
    /* From the map-isolation block above, A is on map 5 and B on map 9. */
    PeerState(&a, 5, 10 << 12, 0, 20 << 12, 512, SHNET_PF_ALIVE);
    PeerState(&b, 9, 14 << 12, 0, 20 << 12, 512, SHNET_PF_ALIVE);
    T_SLEEP(120);
    PeerChat(&a, SHNET_CHAT_GLOBAL, "hello everyone");
    n = PeerWait(&b, SHNET_MSG_CHAT_MSG, 1500, pay, sizeof(pay));
    CHECK(n > 0, "global chat reaches a player on another map");
    if (n > 0)
    {
        int  o = 0;
        int  scope = ShnGetU8(pay, &o);
        char nm[SHNET_NAME_MAX], tx[SHNET_CHAT_MAX];
        unsigned int fromId;
        (void)ShnGetU8(pay, &o);
        (void)ShnGetU16(pay, &o);
        fromId = ShnGetU32(pay, &o);
        ShnGetStr(pay, &o, SHNET_NAME_MAX, nm, SHNET_NAME_MAX);
        ShnGetStr(pay, &o, SHNET_CHAT_MAX, tx, SHNET_CHAT_MAX);
        CHECK(scope == SHNET_CHAT_GLOBAL, "the scope survived");
        CHECK(fromId == a.playerId, "the sender id is player A");
        CHECK(strcmp(nm, "TestHarry") == 0, "the sender name survived (%s)", nm);
        CHECK(strcmp(tx, "hello everyone") == 0, "the text survived (%s)", tx);
    }
    /* Game chat from A (map 5) must NOT reach B (map 9), but A hears its own. */
    PeerChat(&a, SHNET_CHAT_GAME, "anyone in this room");
    n = PeerWait(&b, SHNET_MSG_CHAT_MSG, 500, pay, sizeof(pay));
    CHECK(n < 0, "game chat does not cross to another map");
    n = PeerWait(&a, SHNET_MSG_CHAT_MSG, 1000, pay, sizeof(pay));
    CHECK(n > 0, "the sender hears their own game-chat line (echo)");
    PeerChat(&a, SHNET_CHAT_GLOBAL, "    ");
    n = PeerWait(&b, SHNET_MSG_CHAT_MSG, 500, pay, sizeof(pay));
    CHECK(n < 0, "a blank chat line is dropped, not broadcast");

    printf("\nco-op relay\n");
    {
        shn_u8  inner[64];
        int     io;
        shn_u16 code = 0;

        {
            shn_u8 buf[SHNET_HDR_SIZE + 4];
            int    off = SHNET_HDR_SIZE;
            ShnPutU8(buf, &off, 4);
            ShnPutU8(buf, &off, 0);
            ShnPutHeader(buf, SHNET_MSG_ROOM_CREATE, (shn_u16)(off - SHNET_HDR_SIZE), a.session);
            PeerSend(&a, buf, off);
            n = PeerWait(&a, SHNET_MSG_ROOM_JOINED, 1500, pay, sizeof(pay));
            if (n >= 6)
            {
                int o = 4;
                code = ShnGetU16(pay, &o);
            }
        }
        CHECK(code != 0, "A opened a room (code %u)", (unsigned)code);
        {
            shn_u8 buf[SHNET_HDR_SIZE + 4];
            int    off = SHNET_HDR_SIZE;
            ShnPutU16(buf, &off, code);
            ShnPutHeader(buf, SHNET_MSG_ROOM_JOIN, (shn_u16)(off - SHNET_HDR_SIZE), b.session);
            PeerSend(&b, buf, off);
            n = PeerWait(&b, SHNET_MSG_ROOM_JOINED, 1500, pay, sizeof(pay));
        }
        CHECK(n > 0, "B joined it by code");
        {
            Peer   x;
            shn_u8 buf[SHNET_HDR_SIZE + 4];
            int    off = SHNET_HDR_SIZE;
            PeerOpen(&x, host, port, "TestOtherBuild");
            x.build = "selftest-other";
            if (PeerHello(&x))
            {
                ShnPutU16(buf, &off, code);
                ShnPutHeader(buf, SHNET_MSG_ROOM_JOIN, (shn_u16)(off - SHNET_HDR_SIZE), x.session);
                PeerSend(&x, buf, off);
                n = PeerWait(&x, SHNET_MSG_ROOM_REJECT, 1500, pay, sizeof(pay));
                CHECK(n == 1 + SHNET_REJECT_MAX && pay[0] == 5,
                      "a player on another build is refused the room (reason 5, %d bytes)", n);
                PeerSimple(&x, SHNET_MSG_BYE);
            }
            else
            {
                CHECK(0, "the other-build player connects");
            }
        }

        io = SHNET_HDR_SIZE;
        ShnPutU32(inner, &io, 77u);
        ShnPutHeader(inner, SHNET_MSG_S_PING, (shn_u16)(io - SHNET_HDR_SIZE), 0);
        PeerRelay(&a, inner, io);
        n = PeerWait(&b, SHNET_MSG_COOP_RELAY, 1000, pay, sizeof(pay));
        CHECK(n == 4 + io, "a well-formed S_PING is relayed to the room");

        inner[0] = 'X';
        PeerRelay(&a, inner, io);
        n = PeerWait(&b, SHNET_MSG_COOP_RELAY, 400, pay, sizeof(pay));
        CHECK(n < 0, "an inner packet with bad magic is not relayed");

        inner[0] = SHNET_MAGIC0;
        PeerRelay(&a, inner, io + 3);
        n = PeerWait(&b, SHNET_MSG_COOP_RELAY, 400, pay, sizeof(pay));
        CHECK(n < 0, "an inner packet with trailing bytes past its length is not relayed");

        ShnPutHeader(inner, SHNET_MSG_STATE, (shn_u16)(io - SHNET_HDR_SIZE), 0);
        PeerRelay(&a, inner, io);
        n = PeerWait(&b, SHNET_MSG_COOP_RELAY, 400, pay, sizeof(pay));
        CHECK(n < 0, "an inner packet that is not an S_* type is not relayed");

        ShnPutHeader(inner, SHNET_MSG_S_WORLD, (shn_u16)(io - SHNET_HDR_SIZE), 0);
        PeerRelay(&b, inner, io);
        n = PeerWait(&a, SHNET_MSG_COOP_RELAY, 400, pay, sizeof(pay));
        CHECK(n < 0, "S_WORLD from a guest is not relayed");
        PeerRelay(&a, inner, io);
        n = PeerWait(&b, SHNET_MSG_COOP_RELAY, 1000, pay, sizeof(pay));
        CHECK(n == 4 + io, "S_WORLD from the host is relayed");

        PeerSimple(&b, SHNET_MSG_ROOM_LEAVE);
        PeerSimple(&a, SHNET_MSG_ROOM_LEAVE);
    }

    printf("\nhostile input\n");
    {
        shn_u8 junk[64];
        int    o = SHNET_HDR_SIZE;
        /* A STATE that claims a session that is not ours must be ignored. If
         * the server took it, one player could move another player's ghost. */
        ShnPutU32(junk, &o, 1);
        ShnPutU8(junk, &o, 5);
        ShnPutU8(junk, &o, 0);
        ShnPutU8(junk, &o, 0);
        ShnPutU8(junk, &o, 0);
        ShnPutS32(junk, &o, 999 << 12);
        ShnPutS32(junk, &o, 0);
        ShnPutS32(junk, &o, 999 << 12);
        ShnPutS16(junk, &o, 0);
        ShnPutS16(junk, &o, 0);
        ShnPutU16(junk, &o, 0);
        ShnPutU16(junk, &o, 0);
        ShnPutHeader(junk, SHNET_MSG_STATE, (shn_u16)(o - SHNET_HDR_SIZE), b.session);
        PeerSend(&a, junk, o); /* A's socket, B's session */

        PeerState(&b, 5, 14 << 12, 0, 20 << 12, 0, SHNET_PF_ALIVE);
        T_SLEEP(150);
        PeerState(&a, 5, 10 << 12, 0, 20 << 12, 0, SHNET_PF_ALIVE);
        n = PeerWait(&a, SHNET_MSG_SNAPSHOT, 1000, pay, sizeof(pay));
        if (n > 0)
        {
            int o2 = 0;
            int count;
            (void)ShnGetU32(pay, &o2);
            count = (int)ShnGetU16(pay, &o2);
            (void)ShnGetU16(pay, &o2);
            if (count >= 1)
            {
                int x;
                (void)ShnGetU32(pay, &o2);
                (void)ShnGetU8(pay, &o2);
                (void)ShnGetU8(pay, &o2);
                x = ShnGetS32(pay, &o2);
                CHECK(x == (14 << 12),
                      "a STATE sent from the wrong address for another player's session was ignored");
            }
        }
        {
            shn_u8 tiny[SHNET_HDR_SIZE + 2];
            ShnPutHeader(tiny, SHNET_MSG_MEMO_PLACE, 2, a.session);
            PeerSend(&a, tiny, SHNET_HDR_SIZE + 2);
            PeerSend(&a, tiny, 3); /* shorter than a header */
            PeerSimple(&a, 0x7F);  /* a type the server has never heard of */
            T_SLEEP(100);
            PeerSimple(&a, SHNET_MSG_ROSTER_REQ);
            n = PeerWait(&a, SHNET_MSG_ROSTER, 1500, pay, sizeof(pay));
            CHECK(n > 0, "the server is still answering after truncated and unknown datagrams");
        }
    }

    printf("\nreconnect\n");
    {
        /* Same IP, new source port: what a NAT rebinding looks like. A
         * different IP is refused by the server but cannot be produced from
         * one loopback test, so only the allowed case is checked here. */
        Peer a2;
        PeerOpen(&a2, host, port, "TestHarry");
        CHECK(PeerHelloAs(&a2, a.session) && a2.session == a.session && a2.playerId == a.playerId,
              "a HELLO carrying A's session from a new port resumes A's identity");
        a = a2;
    }

    PeerSimple(&a, SHNET_MSG_BYE);
    PeerSimple(&b, SHNET_MSG_BYE);

    /* --- a crowd larger than one snapshot: the nearest peers must win --- */
    printf("\ncrowd\n");
    {
        enum { CROWD = SHNET_SNAP_MAX + 11, CROWD_MAP = 40 };
        static Peer crowd[CROWD];
        Peer        o;
        int         k, ok = 1, tries, best = -1;
        int         seen[CROWD];

        /* Connected FARTHEST first, so slot order is the worst case for a
         * server that fills the datagram in slot order. */
        for (k = CROWD - 1; k >= 0; k--)
        {
            char nm[SHNET_NAME_MAX];
            snprintf(nm, sizeof(nm), "Crowd%02d", k);
            PeerOpen(&crowd[k], host, port, nm);
            if (!PeerHello(&crowd[k])) ok = 0;
        }
        PeerOpen(&o, host, port, "Observer");
        if (!PeerHello(&o)) ok = 0;
        CHECK(ok, "%d crowd players and an observer connected", (int)CROWD);

        memset(seen, 0, sizeof(seen));
        for (tries = 0; tries < 20 && best != SHNET_SNAP_MAX; tries++)
        {
            for (k = 0; k < CROWD; k++)
            {
                PeerState(&crowd[k], CROWD_MAP, (k + 1) * (2 << 12), 0, 0, 0, SHNET_PF_ALIVE);
            }
            PeerState(&o, CROWD_MAP, 0, 0, 0, 0, SHNET_PF_ALIVE);
            n = PeerWait(&o, SHNET_MSG_SNAPSHOT, 300, pay, sizeof(pay));
            if (n >= 8)
            {
                int off = 0, cnt, e;
                (void)ShnGetU32(pay, &off);
                cnt = (int)ShnGetU16(pay, &off);
                (void)ShnGetU16(pay, &off);
                if (cnt > best && 8 + cnt * SHNET_SNAP_ENTRY <= n)
                {
                    best = cnt;
                    memset(seen, 0, sizeof(seen));
                    for (e = 0; e < cnt; e++)
                    {
                        int     eo = 8 + e * SHNET_SNAP_ENTRY;
                        shn_u32 id = ShnGetU32(pay, &eo);
                        for (k = 0; k < CROWD; k++)
                        {
                            if (crowd[k].playerId == id) seen[k] = 1;
                        }
                    }
                }
            }
        }
        CHECK(best == SHNET_SNAP_MAX, "the observer's snapshot is full (%d of %d)", best, (int)SHNET_SNAP_MAX);
        {
            int nearOk = 1, farOk = 1;
            for (k = 0; k < SHNET_SNAP_MAX; k++) if (!seen[k]) nearOk = 0;
            for (k = SHNET_SNAP_MAX; k < CROWD; k++) if (seen[k]) farOk = 0;
            CHECK(nearOk, "every one of the %d nearest players is in it", (int)SHNET_SNAP_MAX);
            CHECK(farOk, "the %d farthest are the ones left out", (int)(CROWD - SHNET_SNAP_MAX));
        }
        for (k = 0; k < CROWD; k++)
        {
            PeerSimple(&crowd[k], SHNET_MSG_BYE);
        }
        PeerSimple(&o, SHNET_MSG_BYE);
    }

    printf("\nsocial\n");
    {
        Peer    s1, s2, s3, s4;
        shn_u32 tok2 = 0;
        int     dup1 = -1, dup3 = -1, esz = -1;
        PeerOpen(&s1, host, port, "SocHarry");
        PeerOpen(&s2, host, port, "SocHarry");
        PeerOpen(&s3, host, port, "SocCybil");
        PeerOpen(&s4, host, port, "SocDahlia");
        s1.caps = s2.caps = s3.caps = s4.caps = SHNET_CAP_SOCIAL;
        CHECK(PeerHello(&s1) && PeerHello(&s2) && PeerHello(&s3) && PeerHello(&s4), "four social players connected");
        CHECK(s1.tag >= SHNET_TAG_MIN && s1.tag <= SHNET_TAG_MAX && s2.tag >= SHNET_TAG_MIN && s3.tag >= SHNET_TAG_MIN,
              "WELCOME carries a 4-digit tag (%u, %u, %u)", (unsigned)s1.tag, (unsigned)s2.tag, (unsigned)s3.tag);
        CHECK(s1.tag != s2.tag && s1.tag != s3.tag && s2.tag != s3.tag && s4.tag != s1.tag, "the tags are all different");

        {
            static const char* const qs[4] = { "socharry", "", "SocCybil", "Nobody Here" };
            char                     q2[SHNET_QUERY_MAX];
            int                      k;
            snprintf(q2, sizeof(q2), "SocHarry#%04u", (unsigned)s2.tag);
            for (k = 0; k < 4; k++)
            {
                shn_u8 buf[SHNET_HDR_SIZE + 4 + SHNET_QUERY_MAX];
                int    off = SHNET_HDR_SIZE, o = 0, st, matches, req;
                shn_u32 id;
                ShnPutU16(buf, &off, (shn_u16)(100 + k));
                ShnPutU16(buf, &off, 0);
                ShnPutStr(buf, &off, k == 1 ? q2 : qs[k], SHNET_QUERY_MAX);
                ShnPutHeader(buf, SHNET_MSG_LOOKUP, (shn_u16)(off - SHNET_HDR_SIZE), s3.session);
                PeerSend(&s3, buf, off);
                n = PeerWait(&s3, SHNET_MSG_LOOKUP, 1500, pay, sizeof(pay));
                if (n < 4 + SHNET_LOOKUP_ENTRY) { CHECK(0, "lookup %d answered", k); continue; }
                req = ShnGetU16(pay, &o);
                st = ShnGetU8(pay, &o);
                matches = ShnGetU8(pay, &o);
                id = ShnGetU32(pay, &o);
                if (k == 0) CHECK(req == 100 && st == SHNET_LOOK_AMBIGUOUS && matches == 2,
                                  "a shared name alone is ambiguous (status %d, %d matches)", st, matches);
                if (k == 1) CHECK(st == SHNET_LOOK_OK && id == s2.playerId, "name#tag finds exactly that player");
                if (k == 2) CHECK(st == SHNET_LOOK_SELF, "looking yourself up says so");
                if (k == 3) CHECK(st == SHNET_LOOK_NOTFOUND, "an unknown name is not found");
            }
        }

        PeerSimple(&s3, SHNET_MSG_ROSTER_REQ);
        n = PeerWait(&s3, SHNET_MSG_ROSTER, 1500, pay, sizeof(pay));
        if (n >= 8)
        {
            int o = 2, cnt, k;
            cnt = ShnGetU16(pay, &o);
            (void)ShnGetU16(pay, &o);
            esz = ShnGetU16(pay, &o);
            for (k = 0; k < cnt && esz == SHNET_ROSTER_ENTRY_SOCIAL && 8 + (k + 1) * esz <= n; k++)
            {
                int     e = 8 + k * esz, eo = e;
                shn_u32 id = ShnGetU32(pay, &eo);
                int     rf;
                eo = e + 36 + 2;
                rf = ShnGetU8(pay, &eo);
                (void)ShnGetU8(pay, &eo);
                if (id == s1.playerId) dup1 = rf & SHNET_RF_DUPNAME;
                if (id == s3.playerId) dup3 = rf & SHNET_RF_DUPNAME;
                if (id == s2.playerId) tok2 = ShnGetU32(pay, &eo);
            }
        }
        CHECK(esz == SHNET_ROSTER_ENTRY_SOCIAL, "a social roster says its entry size (%d)", esz);
        CHECK(dup1 > 0 && dup3 == 0, "a shared name is flagged, a unique one is not");
        CHECK(tok2 != 0, "every entry carries an address token");

        {
            shn_u8 buf[SHNET_HDR_SIZE + 4 + SHNET_CHAT_MAX];
            int    off = SHNET_HDR_SIZE;
            ShnPutU32(buf, &off, s1.playerId);
            ShnPutStr(buf, &off, "psst", SHNET_CHAT_MAX);
            ShnPutHeader(buf, SHNET_MSG_WHISPER, (shn_u16)(off - SHNET_HDR_SIZE), s3.session);
            PeerSend(&s3, buf, off);
            n = PeerWait(&s1, SHNET_MSG_WHISPER, 1500, pay, sizeof(pay));
            if (n >= 12 + SHNET_NAME_MAX + SHNET_CHAT_MAX)
            {
                int     o = 0, dir;
                shn_u32 from = ShnGetU32(pay, &o);
                char    nm[SHNET_NAME_MAX], tx[SHNET_CHAT_MAX];
                (void)ShnGetU16(pay, &o);
                dir = ShnGetU8(pay, &o);
                o = 12;
                ShnGetStr(pay, &o, SHNET_NAME_MAX, nm, sizeof(nm));
                ShnGetStr(pay, &o, SHNET_CHAT_MAX, tx, sizeof(tx));
                CHECK(from == s3.playerId && dir == SHNET_PM_IN && !strcmp(nm, "SocCybil") && !strcmp(tx, "psst"),
                      "a whisper reaches only its player, with the sender on it");
            }
            else
            {
                CHECK(0, "a whisper reaches its player");
            }
            n = PeerWait(&s3, SHNET_MSG_WHISPER, 1500, pay, sizeof(pay));
            CHECK(n > 4 && pay[6] == SHNET_PM_OUT, "the sender is told it was delivered");
            n = PeerWait(&s2, SHNET_MSG_WHISPER, 300, pay, sizeof(pay));
            CHECK(n < 0, "nobody else hears it");
            off = SHNET_HDR_SIZE;
            ShnPutU32(buf, &off, 0x7FFFFFF0u);
            ShnPutStr(buf, &off, "anyone?", SHNET_CHAT_MAX);
            ShnPutHeader(buf, SHNET_MSG_WHISPER, (shn_u16)(off - SHNET_HDR_SIZE), s3.session);
            PeerSend(&s3, buf, off);
            n = PeerWait(&s3, SHNET_MSG_WHISPER, 1500, pay, sizeof(pay));
            CHECK(n > 6 && pay[6] == SHNET_PM_GONE, "a whisper to nobody comes back undelivered");
        }

        {
            shn_u8 buf[SHNET_HDR_SIZE + 4 + SHNET_REPORT_MAX];
            int    off = SHNET_HDR_SIZE, k;
            for (k = 0; k < 2; k++)
            {
                char tx[SHNET_EVENT_MAX];
                int  o = 8;
                off = SHNET_HDR_SIZE;
                ShnPutU32(buf, &off, s3.playerId);
                ShnPutStr(buf, &off, "selftest report", SHNET_REPORT_MAX);
                ShnPutHeader(buf, SHNET_MSG_REPORT, (shn_u16)(off - SHNET_HDR_SIZE), s1.session);
                PeerSend(&s1, buf, off);
                n = PeerWait(&s1, SHNET_MSG_EVENT, 1500, pay, sizeof(pay));
                tx[0] = '\0';
                if (n >= 8 + SHNET_EVENT_MAX) ShnGetStr(pay, &o, SHNET_EVENT_MAX, tx, sizeof(tx));
                if (k == 0) CHECK(strstr(tx, "Report sent") != NULL, "a report is acknowledged (%s)", tx);
                else        CHECK(strstr(tx, "wait") != NULL, "a second report at once is refused (%s)", tx);
            }
        }

        PeerChat(&s3, SHNET_CHAT_GLOBAL, "first");
        n = PeerWait(&s4, SHNET_MSG_CHAT_MSG, 1500, pay, sizeof(pay));
        CHECK(n >= 8 + SHNET_NAME_MAX + SHNET_CHAT_MAX + 8, "global chat carries the sender's tag and token (%d bytes)", n);
        PeerChat(&s3, SHNET_CHAT_GLOBAL, "first, part two");
        n = PeerWait(&s4, SHNET_MSG_CHAT_MSG, 1500, pay, sizeof(pay));
        CHECK(n > 0, "the next piece of the same message gets through");
        T_SLEEP(1700);
        PeerChat(&s3, SHNET_CHAT_GLOBAL, "second, too soon");
        n = PeerWait(&s4, SHNET_MSG_CHAT_MSG, 600, pay, sizeof(pay));
        CHECK(n < 0, "a new global message inside 10 s is dropped");

        printf("\nroom seats and blocks\n");
        {
            shn_u16 code = 0;
            shn_u8  buf[SHNET_HDR_SIZE + 16];
            int     off = SHNET_HDR_SIZE;
            ShnPutU8(buf, &off, 2);
            ShnPutU8(buf, &off, 0);
            ShnPutHeader(buf, SHNET_MSG_ROOM_CREATE, (shn_u16)(off - SHNET_HDR_SIZE), s1.session);
            PeerSend(&s1, buf, off);
            n = PeerWait(&s1, SHNET_MSG_ROOM_JOINED, 1500, pay, sizeof(pay));
            if (n >= 6) { int o = 4; code = ShnGetU16(pay, &o); }
            CHECK(code != 0, "s1 hosts a two-seat room (%u)", (unsigned)code);

            off = SHNET_HDR_SIZE;
            ShnPutU8(buf, &off, 1);
            ShnPutU32(buf, &off, tok2);
            ShnPutHeader(buf, SHNET_MSG_ROOM_BLOCKS, (shn_u16)(off - SHNET_HDR_SIZE), s1.session);
            PeerSend(&s1, buf, off);
            T_SLEEP(100);
            off = SHNET_HDR_SIZE;
            ShnPutU16(buf, &off, code);
            ShnPutHeader(buf, SHNET_MSG_ROOM_JOIN, (shn_u16)(off - SHNET_HDR_SIZE), s2.session);
            PeerSend(&s2, buf, off);
            n = PeerWait(&s2, SHNET_MSG_ROOM_REJECT, 1500, pay, sizeof(pay));
            if (n >= 1 + SHNET_REJECT_MAX)
            {
                char tx[SHNET_REJECT_MAX];
                int  o = 1;
                ShnGetStr(pay, &o, SHNET_REJECT_MAX, tx, sizeof(tx));
                CHECK(!strcmp(tx, "Unable to join this room."), "a blocked address is refused (%s)", tx);
            }
            else
            {
                CHECK(0, "a blocked address is refused");
            }

            /* Every test player shares 127.0.0.1, so that block covered them
             * all (the way one covers a household): lift it. */
            off = SHNET_HDR_SIZE;
            ShnPutU8(buf, &off, 0);
            ShnPutHeader(buf, SHNET_MSG_ROOM_BLOCKS, (shn_u16)(off - SHNET_HDR_SIZE), s1.session);
            PeerSend(&s1, buf, off);
            T_SLEEP(100);

            /* s3 says yes to s1: one seat held; s4 says yes too: full. */
            off = SHNET_HDR_SIZE;
            ShnPutU32(buf, &off, s1.playerId);
            ShnPutU8(buf, &off, SHNET_INV_ACCEPT);
            ShnPutU8(buf, &off, 1);
            ShnPutU16(buf, &off, 0);
            ShnPutHeader(buf, SHNET_MSG_INVITE, (shn_u16)(off - SHNET_HDR_SIZE), s3.session);
            PeerSend(&s3, buf, off);
            n = PeerWait(&s1, SHNET_MSG_INVITE, 1500, pay, sizeof(pay));
            CHECK(n >= 8 && pay[4] == SHNET_INV_ACCEPT, "the first yes reaches the host");
            off = SHNET_HDR_SIZE;
            ShnPutU32(buf, &off, s1.playerId);
            ShnPutU8(buf, &off, SHNET_INV_ACCEPT);
            ShnPutU8(buf, &off, 1);
            ShnPutU16(buf, &off, 0);
            ShnPutHeader(buf, SHNET_MSG_INVITE, (shn_u16)(off - SHNET_HDR_SIZE), s4.session);
            PeerSend(&s4, buf, off);
            n = PeerWait(&s4, SHNET_MSG_INVITE, 1500, pay, sizeof(pay));
            CHECK(n >= 8 && pay[4] == SHNET_INV_FULL, "a second yes for the last seat is told the game is full");
            n = PeerWait(&s1, SHNET_MSG_INVITE, 1500, pay, sizeof(pay));
            CHECK(n >= 8 && pay[4] == SHNET_INV_FULL, "and the host hears it too");

            off = SHNET_HDR_SIZE;
            ShnPutU16(buf, &off, code);
            ShnPutHeader(buf, SHNET_MSG_ROOM_JOIN, (shn_u16)(off - SHNET_HDR_SIZE), s4.session);
            PeerSend(&s4, buf, off);
            n = PeerWait(&s4, SHNET_MSG_ROOM_REJECT, 1500, pay, sizeof(pay));
            CHECK(n > 0 && pay[0] == 3, "a stranger cannot take the held seat (n %d, reason %d)", n, n > 0 ? pay[0] : -1);
            off = SHNET_HDR_SIZE;
            ShnPutU16(buf, &off, code);
            ShnPutHeader(buf, SHNET_MSG_ROOM_JOIN, (shn_u16)(off - SHNET_HDR_SIZE), s3.session);
            PeerSend(&s3, buf, off);
            n = PeerWait(&s3, SHNET_MSG_ROOM_JOINED, 1500, pay, sizeof(pay));
            CHECK(n > 0, "the player it was held for gets in");

            PeerSimple(&s4, SHNET_MSG_ROOM_LIST_REQ);
            n = PeerWait(&s4, SHNET_MSG_ROOM_LIST, 1500, pay, sizeof(pay));
            CHECK(n == 1 + 35 + 2 || (n > 3 && (n - 3) % 35 == 0), "a social room list carries host tag and ping (%d bytes)", n);
        }
        /* The leaderboard: a score the mode can award is placed, one it cannot
         * is not, and the board lists what was placed. */
        {
            shn_u8 buf[SHNET_HDR_SIZE + SHNET_SCORE_SUBMIT_LEN];
            shn_u8 pay[SHNET_MTU];
            int    off, n, k;
            for (k = 0; k < 2; k++)
            {
                off = SHNET_HDR_SIZE;
                ShnPutU16(buf, &off, (shn_u16)(0x100 + k));
                ShnPutU8(buf, &off, SHNET_MODE_RANDOMIZER);
                ShnPutU8(buf, &off, 2);
                ShnPutU32(buf, &off, 12345678u);
                ShnPutS32(buf, &off, k == 0 ? 1450 : 999999); /* 20 kills and 4 pickups are worth 2200 at most */
                ShnPutS32(buf, &off, k == 0 ? 2500 : 999999);
                ShnPutU32(buf, &off, 600);
                ShnPutU16(buf, &off, 20);
                ShnPutU16(buf, &off, 4);
                ShnPutU16(buf, &off, 10);
                ShnPutU16(buf, &off, 0);
                ShnPutU32(buf, &off, 0xABCD1234u);
                CHECK(off - SHNET_HDR_SIZE == SHNET_SCORE_SUBMIT_LEN, "a score is %d bytes", SHNET_SCORE_SUBMIT_LEN);
                ShnPutHeader(buf, SHNET_MSG_SCORE_SUBMIT, (shn_u16)(off - SHNET_HDR_SIZE), s1.session);
                PeerSend(&s1, buf, off);
                n = PeerWait(&s1, SHNET_MSG_SCORE_ACK, 1500, pay, sizeof(pay));
                if (k == 0) CHECK(n >= 12 && pay[0] == 0x00 && pay[1] == 0x01 && pay[2] == 1, "a score is placed (n %d, taken %d)", n, n >= 3 ? pay[2] : -1);
                else        CHECK(n >= 12 && pay[2] == 0, "a score the mode cannot award is not (n %d, taken %d)", n, n >= 3 ? pay[2] : -1);
            }
            off = SHNET_HDR_SIZE;
            ShnPutU16(buf, &off, 0x200);
            ShnPutU8(buf, &off, SHNET_BOARD_WEEK);
            ShnPutU8(buf, &off, 0);
            ShnPutHeader(buf, SHNET_MSG_SCORE_LIST_REQ, (shn_u16)(off - SHNET_HDR_SIZE), s2.session);
            PeerSend(&s2, buf, off);
            n = PeerWait(&s2, SHNET_MSG_SCORE_LIST, 1500, pay, sizeof(pay));
            CHECK(n >= 10 + SHNET_SCORE_ENTRY && pay[5] >= 1 && (n - 10) == pay[5] * SHNET_SCORE_ENTRY,
                  "the board lists it (%d bytes, %d row(s))", n, n >= 6 ? pay[5] : -1);
            if (n >= 10 + SHNET_SCORE_ENTRY)
            {
                int o2 = 10 + SHNET_NAME_MAX;
                CHECK(ShnGetS32(pay, &o2) == 1450, "with the score it was sent with");
            }
        }
        PeerSimple(&s1, SHNET_MSG_BYE);
        PeerSimple(&s2, SHNET_MSG_BYE);
        PeerSimple(&s3, SHNET_MSG_BYE);
        PeerSimple(&s4, SHNET_MSG_BYE);
    }

    printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
