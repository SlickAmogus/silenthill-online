/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_master.c - Silent Hill Online master server.
 *
 * One file, one UDP socket, one thread. It holds the roster of connected
 * players, fans each map's positions out to the players standing in it, and
 * keeps the marker store that outlives everybody's session.
 *
 * WHY IT IS THIS SMALL. The protocol is stateless per datagram and has no
 * ordering requirements (sh_net_proto.h explains why), so the server needs no
 * connection tracking beyond "when did I last hear from this address", no
 * retransmit buffers and no per-client threads. A select() loop over one
 * socket serves a few hundred players on a home connection, and a home
 * connection is the design target: this is meant to be run by one person for
 * their friends, not operated as a service.
 *
 * BUILD
 *   cmake -S online_server -B online_server/build && cmake --build online_server/build
 * or, without cmake:
 *   Windows:  gcc -O2 -I../pc_port/include sh_master.c -o sh_master.exe -lws2_32
 *   Linux:    cc  -O2 -I../pc_port/include sh_master.c -o sh_master
 *
 * RUN
 *   sh_master -n "Fog" -m "Welcome to Silent Hill"
 *   sh_master -p 27888 -w hunter2 --max 64
 *
 * The listening port must be reachable: forward UDP 27888 to this machine, or
 * keep every player on the same LAN.
 *
 * ADMIN
 *   sh_master --console          (on the same machine, while it runs)
 *   sh_master --cmd "kick Bob"
 * players, kick, ban, prune old markers and more; `help` lists them.
 *
 * UPDATES
 *   sh_master --version          (a release build has a number, a clone has none)
 *   sh_master --update           (install the newest release build, after asking)
 * A release build looks for a newer one by itself and says so in its log; it
 * installs nothing until its host says yes. "Version and updates" below.
 *
 * BROWSER PLAYERS
 *   sh_master --ws 27890
 * also takes WebSocket clients on TCP 27890. The browser build needs wss://,
 * so put a TLS reverse proxy in front of it (Caddy:
 * `server.example.com { reverse_proxy 127.0.0.1:27890 }`).
 */

/* rand_s is only declared when this is set before the first stdlib.h, and
 * windows.h pulls stdlib.h in, so it has to precede every include. */
#if defined(_WIN32) && !defined(_CRT_RAND_S)
#define _CRT_RAND_S
#endif

#if defined(_WIN32)
#if !defined(SH_MASTER_EMBED) && !defined(FD_SETSIZE)
/* Winsock's default of 64 is fewer sockets than the WebSocket clients alone. */
#define FD_SETSIZE 1024
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifndef SH_MASTER_EMBED
#include <conio.h> /* _kbhit: Enter ends the console's watch mode */
#include <io.h>    /* _open_osfhandle: the log file opened shareable */
#include <fcntl.h>
#endif
typedef SOCKET    ShSock;
typedef int       ShSockLen;
#define SH_INVALID_SOCK INVALID_SOCKET
#define SH_CLOSESOCK    closesocket
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
/* Android ships the header from API 21 but getrandom() only from API 28; the
 * embedded relay in the app targets 21, so it reads /dev/urandom there. */
#if defined(__linux__) && defined(__has_include) && (!defined(__ANDROID__) || __ANDROID_API__ >= 28)
#if __has_include(<sys/random.h>)
#include <sys/random.h>
#define SH_HAVE_GETRANDOM 1
#endif
#endif
typedef int       ShSock;
typedef socklen_t ShSockLen;
#define SH_INVALID_SOCK (-1)
#define SH_CLOSESOCK    close
#endif

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <sys/stat.h>

#include "sh_net_proto.h"
#include "sh_net_chat_filter.h" /* slurs are masked before a line is relayed or logged */
#ifndef SH_MASTER_EMBED
#include "sh_net_memo_text.h" /* a placed marker in words, for the admin feed */
/* The admin feed: one line to every console in watch mode. Loopback only. */
static void SrvFeed(const char* fmt, ...);
static void SrvFeedMemo(const char* who, int kind, int phrase, int word, int phraseB, int wordB, int map,
                        unsigned int id, const char* typed);
#else
/* The embedded relay has no consoles; its events go to the game's log. */
#define SrvFeed          SrvLog
#define SrvFeedMemo(...) ((void)0)
#endif

#ifdef SH_MASTER_EMBED
#include "sh_master_embed.h"
#include "sh_log.h" /* embedded in the client: relay logs go to SilentHill.log */
#endif

#ifndef SH_MASTER_EMBED
/* Which server this is. The release build writes sh_master_version.h beside
 * this file and into the release zip, so a server compiled on the host from
 * that zip knows its number as well. A clone built by hand has no number, and
 * never looks for updates: it cannot tell whether a release is newer than it. */
#if !defined(SRV_VERSION_NUM) && defined(__has_include)
#if __has_include("sh_master_version.h")
#include "sh_master_version.h"
#endif
#endif
#ifndef SRV_VERSION_NUM
#define SRV_VERSION_NUM 0
#endif
#ifndef SRV_VERSION_COMMIT
#define SRV_VERSION_COMMIT ""
#endif
#ifndef SRV_VERSION_DATE
#define SRV_VERSION_DATE ""
#endif
#if !defined(_WIN32)
#include <sys/wait.h> /* the update check runs curl as a child */
#endif
#endif

/* ------------------------------------------------------------------ */
/* Limits                                                              */
/* ------------------------------------------------------------------ */

#define SRV_MAX_CLIENTS   1024
#define SRV_MAX_MEMOS     20000
#define SRV_MEMOS_PER_MAP 400
#define SRV_MEMOS_PER_USER 40
#define SRV_MEMOS_PER_LEVEL 5      /* messages one player keeps on one map; the oldest goes */
#define SRV_DEATH_TTL_S   86400    /* death markers last a day */
#define SRV_MAP_COUNT     64   /* e_MapIdx tops out at 42; 64 covers it */

#define SRV_TICK_MS       100  /* snapshot rate; matches the client's STATE rate */
#define SRV_TIMEOUT_MS    15000
/* A visit is announced to the others once it has lasted this long: longer
 * than a hello followed by the full timeout. */
#define SRV_ANNOUNCE_MS   25000
#define SRV_SAVE_GAP_MS   30000
/* A client that floods gets its extra datagrams dropped rather than getting
 * disconnected: a burst is far more likely to be a bad network than an
 * attacker, and dropping is free. */
/* Co-op peers stream poses every frame (60/s, one room-wide relay each) on
 * top of STATE, pings, items and hits. */
#define SRV_RATE_PER_SEC  200
/* COOP_RELAY counts apart. A co-op host in a fight sends ~60 poses, 30-90
 * monster datagrams and the rest each second, close to the 200 above, and a
 * relay dropped here is a stutter on every guest's screen. */
#define SRV_RELAY_PER_SEC 400

/* Network notes in the log. A player heard from again after this long silent
 * stalled (lag, packet loss, a frozen game); a ping this high is worth a
 * line. Each is said at most once a minute (ping: five) per player. */
#define SRV_LAG_NOTE_MS   4000u
#define SRV_PING_NOTE_MS  300

/* Two death markers within this distance and this long apart are one death.
 * Q19.12 metres: 1.5m, 30s. */
#define SRV_DEATH_DEDUPE_DIST (((1 << 12) * 3) / 2)
#define SRV_DEATH_DEDUPE_MS   30000

/* A HELLO cookie is valid for its 30 s bucket and the one before, so a client
 * that got its CHALLENGE just before a bucket edge still gets in. */
#define SRV_COOKIE_BUCKET_MS  30000

/* REJECTs go to an address that has not proven it receives there; a global
 * cap keeps the server useless as a reflector however many sources are forged. */
#define SRV_REJECTS_PER_SEC   50

/* Online password guessing: a few typos per minute, then silence. */
#define SRV_PASS_FAILS_PER_MIN 5
#define SRV_PASS_TABLE        64

#define SRV_WELCOME_GAP_MS    500
#define SRV_MAX_PER_IP_DEFAULT 8

/* Datagrams handled per select() pass: enough for a full server's normal
 * traffic, few enough that a junk flood cannot starve the timers below it. */
#define SRV_RX_PER_PASS       256

#define SRV_MEMO_GAP_MS       5000
#define SRV_RATING_CLAMP      1000
/* A like is worth a day of a message's life now, so a vote has to be
 * remembered for about as long as messages last: 32768 of them. */
#define SRV_VOTE_BUCKETS      8192
#define SRV_VOTE_WAYS         4
#define SRV_VOTES_MAX         60000
/* The marker store's first line since messages have lifetimes. A store
 * without it is the older layout and is taken in once (SrvLoadDb). */
#define SRV_DB_HEAD_V2        "# sh_master marker store v2"

#define SRV_JOIN_FAILS_MAX    10
#define SRV_JOIN_BLOCK_MS     60000

#define SRV_CHARA_MAX         64

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct
{
    int                used;
    shn_u32            playerId;
    shn_u32            uid;      /* the client's persistent id; 0 from an older client */
    shn_u32            session;
    struct sockaddr_in addr;

    char               name[SHNET_NAME_MAX];
    int                mapIdx;
    int                charaId;
    int                flags;
    shn_s32            x, y, z;
    shn_s16            rotY;
    shn_s16            health;
    shn_u16            anim, frame;

    unsigned int       lastRxMs;
    unsigned int       joinMs;
    unsigned char      announced; /* "entered the fog" has gone out for this visit */
    unsigned int       lastSnapMs;
    int                pingMs;

    /* Rate limiter: a packet budget refilled once a second. */
    unsigned int       rateWindowMs;
    int                rateCount;
    int                relayCount;
    int                rateDropped;  /* since the last "over the limit" note */
    unsigned int       rateLogMs, lagLogMs, pingLogMs;

    unsigned int       lastDeathMs;
    shn_s32            lastDeathX, lastDeathZ;
    int                memoCount;
    int                loggedSnap;

    unsigned int       lastWelcomeMs;
    unsigned int       lastMemoMs;
    int                memoPlaced;   /* lastMemoMs is meaningful */
    int                joinFails;
    unsigned int       joinBlockUntilMs;

    /* Room host: addresses it removed, refused if they try to come back. */
    struct in_addr     kickedIp[8];
    int                kickedN;
    int                joinBlocked;

    /* Co-op room. room == 0 means not in one. The host is the client that
     * created it (roomHost); roomMax is the player cap, kept on every member. */
    shn_u16            room;
    int                roomHost;
    int                roomMax;
    int                roomHidden; /* host chose not to list it; join by code only */

    /* The client's build id from HELLO. Co-op peers must run the same build:
     * one push can change what a packet means without touching the protocol
     * version, so a room only admits its host's build. */
    char               build[SHNET_BUILD_MAX];

    /* Social (SHNET_CAP_SOCIAL). The tag is this session's 4-digit number,
     * unique among everyone connected; the token stands for the address in
     * blocks without telling anyone what the address is. */
    shn_u32            caps;
    shn_u16            tag;
    shn_u32            addrTok;
    unsigned int       scoreMs;  /* its last score taken (one a minute) */
    int                dupName;      /* another player online has this name (g_namesDirty) */
    unsigned int       chatGlobalMs; /* the last global line that started a message */
    unsigned int       chatPieceMs;
    int                chatPieces;
    unsigned int       pmMs;
    int                pmBurst;
    unsigned int       reportMs;
    int                reported;     /* reportMs is meaningful */

    /* Room host: address tokens it refuses (its players' /block list), and
     * seats held for invited players on their way in. A hold matches the
     * player by id, and a split-screen Player 2 by the address of the player
     * who held two seats. */
    shn_u32            blockTok[64];
    int                blockN;
    struct { shn_u32 playerId; shn_u32 ip; int seats; unsigned int untilMs; } resv[8];
} Client;

typedef struct
{
    shn_u32 memoId;
    shn_u32 ownerId;
    char    ownerName[SHNET_NAME_MAX];
    int     kind;
    int     mapIdx;
    shn_s32 x, y, z;
    shn_s16 rotY;
    shn_u16 likes, dislikes;
    shn_u16 phraseA, wordA, phraseB, wordB;
    /* The typed word of a message whose wordA is SHNET_MEMO_NONE. */
    char    text[SHNET_MEMO_TEXT_MAX];
    long    placedUnix;
    /* When its days began to count: placedUnix, or for a marker older than
     * lifetimes themselves, the first start of a server that had them. */
    long    lifeUnix;
    /* Placer's IPv4 (network order), memory only: the quota is per address
     * because a playerId is fresh on every HELLO. Never sent, never saved, so
     * markers loaded from disk carry 0 and count against nobody. */
    shn_u32 ownerIp;
} Memo;

static Client        g_clients[SRV_MAX_CLIENTS];
/* One past the highest slot in use. Slots are taken lowest first, so every
 * walk of the table stops here instead of at SRV_MAX_CLIENTS; it only grows
 * between SrvExpire passes, which pull it back down. */
static int           g_clientHigh;

/* Session id -> slot, open addressing. Entries are never deleted: a lookup
 * checks the slot still holds that session, and SrvExpire rebuilds the table
 * once a second, so freed players' entries cannot pile up. */
#define SRV_SESS_HASH 4096 /* power of two, 4x the slots */
static short         g_sessHash[SRV_SESS_HASH];
static Memo*         g_memos;
static int           g_memoCount;
static shn_u32       g_nextMemoId = 1;
static shn_u32       g_nextPlayerId = 1;
/* Who a client IS across visits: its persistent id, or for an older client
 * the session's player id (which is what every memo was attributed to
 * before, and why a newcomer could be handed someone else's). */
#define SRV_IDENT(c) ((c)->uid ? (c)->uid : (c)->playerId)
static shn_u8        g_cookieKey[16];
static shn_u8        g_tokKey[16];     /* address tokens (SrvTokKeyInit) */
static int           g_namesDirty = 1; /* SrvDupRefresh must look again */

static ShSock        g_sock = SH_INVALID_SOCK;
static unsigned short g_port = SHNET_DEFAULT_PORT;
static char          g_serverName[SHNET_SERVER_MAX] = "Silent Hill";
static char          g_motd[SHNET_MOTD_MAX]         = "";
static char          g_password[256];
static int           g_maxClients = 512;
static int           g_maxPerIp   = SRV_MAX_PER_IP_DEFAULT;

static unsigned int  g_rejectWindowMs;
static int           g_rejectCount;

typedef struct
{
    shn_u32      ip;
    unsigned int windowMs;
    int          fails;
} PassFail;
static PassFail      g_passFails[SRV_PASS_TABLE];

typedef struct
{
    shn_u32     who;  /* SrvAddrToken of the voter's address */
    shn_u32     memoId;
    signed char dir;  /* +1 liked, -1 disliked */
} Vote;
static Vote          g_votes[SRV_VOTE_BUCKETS][SRV_VOTE_WAYS];
static unsigned char g_voteNext[SRV_VOTE_BUCKETS];
static int           g_votesDirty;
static shn_u32 SrvAddrToken(shn_u32 ipNet);
static int           g_featureFlags = SHNET_SF_GHOSTS | SHNET_SF_MEMOS |
                                      SHNET_SF_DEATHS | SHNET_SF_EVENTS | SHNET_SF_MEMO2;
static char          g_dbPath[512] = "memos.db";
static int           g_dbDirty;
static unsigned int  g_lastSaveMs;
static volatile int  g_running = 1;
static int           g_verbose;
static long          g_startUnix; /* when this run began, for the console's uptime */

/* Build allow-list (-b ID, --builds FILE). Empty = any build may connect
 * (the default). Entries are the short id the client sends in HELLO (the first
 * SHNET_BUILD_MAX-1 hex chars of its executable's SHA-256); a full 64-char
 * hash pasted by the admin is truncated to match. */
#define SRV_BUILDS_MAX 32
static char g_allowedBuilds[SRV_BUILDS_MAX][SHNET_BUILD_MAX];
static int  g_allowedBuildCount;

#ifndef SH_MASTER_EMBED /* the allow-list is set from the command line only */
static void SrvAllowBuild(const char* id)
{
    char tmp[SHNET_BUILD_MAX];
    int  n = 0;
    while (*id == ' ' || *id == '\t') id++;
    while (*id && *id != ' ' && *id != '\t' && *id != '\r' && *id != '\n' && n < SHNET_BUILD_MAX - 1)
    {
        tmp[n++] = *id++;
    }
    tmp[n] = '\0';
    if (n == 0 || tmp[0] == '#' || g_allowedBuildCount >= SRV_BUILDS_MAX) return;
    memcpy(g_allowedBuilds[g_allowedBuildCount++], tmp, sizeof(tmp));
}

/* One id per line; blank lines and '#' comments ignored. */
static void SrvLoadBuildsFile(const char* path)
{
    FILE* f = fopen(path, "r");
    char  line[256];
    if (!f)
    {
        fprintf(stderr, "could not read build allow-list %s\n", path);
        return;
    }
    while (fgets(line, sizeof(line), f))
    {
        SrvAllowBuild(line);
    }
    fclose(f);
}
#endif

/* ------------------------------------------------------------------ */
/* Platform odds and ends                                              */
/* ------------------------------------------------------------------ */

static unsigned int SrvMillis(void)
{
#if defined(_WIN32)
    return (unsigned int)GetTickCount();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned int)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
#endif
}

#ifndef SH_MASTER_EMBED
static void SrvOnSignal(int sig)
{
    (void)sig;
    g_running = 0;
}
#endif

#ifndef SH_MASTER_EMBED
/* The server's own log (--log FILE; sh_master.log beside the marker store by
 * default): every line the journal gets, dated, so a console opened later can
 * replay what happened before it connected. It is opened shareable, so a
 * console or an editor can read it while it is written and it can still be
 * rotated under them. Rotated by size; the last SRV_LOG_KEEP stay as FILE.1
 * (newest) to FILE.N. */
#define SRV_LOG_KEEP 5
static const char   SRV_LOG_START[] = "=== sh_master started";
static char         g_logPath[600];
static char         g_logAbs[1024];   /* what the console is told */
static int          g_logOff;
static long         g_logMaxBytes = 16L * 1024 * 1024;
static FILE*        g_logFile;
static long         g_logSize;
static unsigned int g_logRetryMs;

/* Windows refuses a rename, and a second open, of a file another handle has
 * open without the matching share flags; the CRT's fopen gives no
 * FILE_SHARE_DELETE. Both the server and the console open it this way. */
static FILE* SrvShareOpen(const char* path, int append)
{
#if defined(_WIN32)
    HANDLE h = CreateFileA(path, append ? GENERIC_WRITE : GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           append ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    int   fd;
    FILE* f;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    fd = _open_osfhandle((intptr_t)h, append ? (_O_APPEND | _O_WRONLY | _O_BINARY) : (_O_RDONLY | _O_BINARY));
    if (fd < 0)
    {
        CloseHandle(h);
        return NULL;
    }
    f = _fdopen(fd, append ? "ab" : "rb");
    if (!f) _close(fd);
    return f;
#else
    return fopen(path, append ? "ab" : "rb");
#endif
}

static void SrvLogOpen(void)
{
    static int s_said;
    if (g_logOff || !g_logPath[0]) return;
    g_logFile = SrvShareOpen(g_logPath, 1);
    if (!g_logFile)
    {
        if (!s_said) printf("could not open the log file %s; logging to the console only\n", g_logPath);
        s_said = 1;
        fflush(stdout);
        return;
    }
    fseek(g_logFile, 0, SEEK_END);
    g_logSize = ftell(g_logFile);
#if defined(_WIN32)
    if (!_fullpath(g_logAbs, g_logPath, sizeof(g_logAbs)))
        snprintf(g_logAbs, sizeof(g_logAbs), "%s", g_logPath);
#else
    {
        /* The allocating form: a caller's buffer must be PATH_MAX, and a
         * fortified build aborts on a smaller one. */
        char* abs = realpath(g_logPath, NULL);
        snprintf(g_logAbs, sizeof(g_logAbs), "%s", abs ? abs : g_logPath);
        free(abs);
    }
#endif
}

/* A rename refused (an editor holding the file without sharing) leaves the
 * same file growing; the next try is another g_logMaxBytes later. */
static void SrvLogRotate(void)
{
    char from[640], to[640];
    int  i;
    fclose(g_logFile);
    g_logFile = NULL;
    for (i = SRV_LOG_KEEP; i >= 1; i--)
    {
        if (i == 1) snprintf(from, sizeof(from), "%s", g_logPath);
        else        snprintf(from, sizeof(from), "%s.%d", g_logPath, i - 1);
        snprintf(to, sizeof(to), "%s.%d", g_logPath, i);
        remove(to);
        rename(from, to);
    }
    SrvLogOpen();
    g_logSize = 0;
}

static void SrvLogFile(const char* text)
{
    time_t     t  = time(NULL);
    struct tm* lt = localtime(&t);
    char       stamp[32];
    int        n;
    if (!g_logFile)
    {
        unsigned int now = SrvMillis();
        if (g_logOff || !g_logPath[0] || now - g_logRetryMs < 60000u) return;
        g_logRetryMs = now;
        SrvLogOpen();
        if (!g_logFile) return;
    }
    if (!lt || !strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", lt)) stamp[0] = '\0';
    n = fprintf(g_logFile, "%s  %s\n", stamp, text);
    fflush(g_logFile);
    if (n > 0) g_logSize += n;
    if (g_logSize >= g_logMaxBytes) SrvLogRotate();
}
#endif

static void SrvLog(const char* fmt, ...)
{
    va_list ap;
    char    line[768];
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
#ifdef SH_MASTER_EMBED
    SH_DBG("[coop-relay] %s", line);
#else
    {
        time_t     t  = time(NULL);
        struct tm* lt = localtime(&t);
        char       stamp[32];
        if (!lt || !strftime(stamp, sizeof(stamp), "%H:%M:%S", lt)) stamp[0] = '\0';
        printf("[%s] %s\n", stamp, line);
        fflush(stdout);
    }
    SrvLogFile(line);
#endif
}

static void SrvIpStr(shn_u32 netIp, char* out, int cap)
{
    unsigned int ip = ntohl(netIp);
    snprintf(out, (size_t)cap, "%u.%u.%u.%u", (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF);
}

/* One note per address and reason a minute; the repeats are counted into the
 * next. Keeps a flood from writing the log full. */
enum { SRV_WARN_BANNED = 1, SRV_WARN_FULL, SRV_WARN_WS_HANDSHAKE, SRV_WARN_WS_FRAME,
       SRV_WARN_WS_OVERFLOW, SRV_WARN_WS_SLOTS, SRV_WARN_ADMIN };
#define SRV_WARN_SLOTS 64
static struct { shn_u32 ip; int reason; unsigned int lastMs; int skipped; } g_warnIp[SRV_WARN_SLOTS];

static void SrvWarnIp(shn_u32 ip, int reason, const char* fmt, ...)
{
    unsigned int now = SrvMillis();
    int          i, slot = -1, oldest = 0;
    char         line[512];
    va_list      ap;
    for (i = 0; i < SRV_WARN_SLOTS; i++)
    {
        if (g_warnIp[i].lastMs && g_warnIp[i].ip == ip && g_warnIp[i].reason == reason)
        {
            slot = i;
            break;
        }
        if (now - g_warnIp[i].lastMs > now - g_warnIp[oldest].lastMs) oldest = i;
    }
    if (slot >= 0 && now - g_warnIp[slot].lastMs < 60000u)
    {
        g_warnIp[slot].skipped++;
        return;
    }
    if (slot < 0)
    {
        slot = oldest;
        g_warnIp[slot].skipped = 0;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (g_warnIp[slot].skipped)
        SrvLog("%s (and %d more like it in the last minute)", line, g_warnIp[slot].skipped);
    else
        SrvLog("%s", line);
    g_warnIp[slot].ip      = ip;
    g_warnIp[slot].reason  = reason;
    g_warnIp[slot].lastMs  = now ? now : 1u;
    g_warnIp[slot].skipped = 0;
}

/* Traffic the server cannot use, per source address over a minute: stray is
 * well formed but for no live session at that address (a game still on a
 * session from before a restart, a NAT that moved it, or a probe), junk does
 * not even parse. A source past the threshold is named once a minute. */
#define SRV_NOISE_SLOTS 64
#define SRV_STRAY_WARN  600
#define SRV_JUNK_WARN   100
static struct { shn_u32 ip; int stray, junk; } g_noise[SRV_NOISE_SLOTS];
static int           g_noiseOther;
static unsigned long g_statIn, g_statStray, g_statJunk, g_statRateDrop;

static void SrvNoise(const struct sockaddr_in* from, int junk)
{
    shn_u32 ip = from->sin_addr.s_addr;
    int     i, freeSlot = -1;
    if (junk) g_statJunk++;
    else      g_statStray++;
    for (i = 0; i < SRV_NOISE_SLOTS; i++)
    {
        const int live = g_noise[i].stray || g_noise[i].junk;
        if (live && g_noise[i].ip == ip)
        {
            if (junk) g_noise[i].junk++;
            else      g_noise[i].stray++;
            return;
        }
        if (!live && freeSlot < 0) freeSlot = i;
    }
    if (freeSlot < 0)
    {
        g_noiseOther++;
        return;
    }
    g_noise[freeSlot].ip    = ip;
    g_noise[freeSlot].stray = !junk;
    g_noise[freeSlot].junk  = junk ? 1 : 0;
}

static void SrvNoiseTick(void)
{
    int i;
    for (i = 0; i < SRV_NOISE_SLOTS; i++)
    {
        if (g_noise[i].stray >= SRV_STRAY_WARN || g_noise[i].junk >= SRV_JUNK_WARN)
        {
            char a[24];
            SrvIpStr(g_noise[i].ip, a, (int)sizeof(a));
            SrvLog("! %s sent %d datagrams for no live session and %d unreadable ones in the last minute "
                   "(a UDP source address can be forged)", a, g_noise[i].stray, g_noise[i].junk);
        }
    }
    if (g_noiseOther >= SRV_STRAY_WARN)
        SrvLog("! %d more stray datagrams from other addresses in the last minute", g_noiseOther);
    memset(g_noise, 0, sizeof(g_noise));
    g_noiseOther = 0;
}

/* How long a player was on, for the leave lines. */
static void SrvStayStr(const Client* c, char* out, int cap)
{
    const unsigned int sec = (SrvMillis() - c->joinMs) / 1000u;
    char               on[24];
    if (sec < 60u) snprintf(on, sizeof(on), "%u s", sec);
    else           snprintf(on, sizeof(on), "%u min", sec / 60u);
    if (c->pingMs > 0) snprintf(out, (size_t)cap, "on %s, ping %d ms", on, c->pingMs);
    else               snprintf(out, (size_t)cap, "on %s", on);
}

static int SrvOsRandom(shn_u8* buf, int n)
{
#if defined(_WIN32)
    int i = 0;
    while (i < n)
    {
        unsigned int v;
        int          k;
        if (rand_s(&v) != 0)
        {
            return 0;
        }
        for (k = 0; k < 4 && i < n; k++, i++)
        {
            buf[i] = (shn_u8)(v >> (8 * k));
        }
    }
    return 1;
#else
    int   got = 0;
    FILE* f;
#ifdef SH_HAVE_GETRANDOM
    while (got < n)
    {
        ssize_t r = getrandom(buf + got, (size_t)(n - got), 0);
        if (r <= 0)
        {
            break;
        }
        got += (int)r;
    }
    if (got == n)
    {
        return 1;
    }
    got = 0;
#endif
    f = fopen("/dev/urandom", "rb");
    if (!f)
    {
        return 0;
    }
    got = (int)fread(buf, 1, (size_t)n, f);
    fclose(f);
    return got == n;
#endif
}

/* Session ids, room codes and the cookie key must not be predictable from
 * anything a client can observe, which rules out any PRNG whose output is its
 * state. The xorshift fallback only exists so a box with no usable OS source
 * still runs; it is said loudly because it reopens session guessing. */
static void SrvRandomBytes(void* out, int n)
{
    static int     warned;
    static shn_u32 fb;
    shn_u8*        buf = (shn_u8*)out;
    int            i;

    if (SrvOsRandom(buf, n))
    {
        return;
    }
    if (!warned)
    {
        warned = 1;
        SrvLog("WARNING: no OS random source; session ids and cookies are guessable");
    }
    if (fb == 0)
    {
#if defined(_WIN32)
        fb = (shn_u32)time(NULL) ^ ((shn_u32)GetCurrentProcessId() << 16) ^ SrvMillis();
#else
        fb = (shn_u32)time(NULL) ^ ((shn_u32)getpid() << 16) ^ SrvMillis();
#endif
        fb ^= (shn_u32)(size_t)&warned * 2654435761u;
        if (fb == 0) fb = 0x9E3779B9u;
    }
    for (i = 0; i < n; i++)
    {
        fb ^= fb << 13;
        fb ^= fb >> 17;
        fb ^= fb << 5;
        buf[i] = (shn_u8)(fb >> 24);
    }
}

/* ------------------------------------------------------------------ */
/* Client table                                                        */
/* ------------------------------------------------------------------ */

/* The first three bytes of sin_zero mark a WebSocket client and its slot
 * (see the WebSocket section); a UDP address has them zeroed. */
static int SrvAddrEqual(const struct sockaddr_in* a, const struct sockaddr_in* b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port &&
           memcmp(a->sin_zero, b->sin_zero, 3) == 0;
}

static void SrvAddrStr(const struct sockaddr_in* a, char* out, int cap)
{
    unsigned int ip = ntohl(a->sin_addr.s_addr);
    if (a->sin_zero[0])
    {
        snprintf(out, (size_t)cap, "%u.%u.%u.%u (web %u)",
                 (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF,
                 (unsigned)(a->sin_zero[1] | (a->sin_zero[2] << 8)));
        return;
    }
    snprintf(out, (size_t)cap, "%u.%u.%u.%u:%u",
             (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF,
             (unsigned)ntohs(a->sin_port));
}

static Client* SrvFindByAddr(const struct sockaddr_in* a)
{
    int i;
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && SrvAddrEqual(&g_clients[i].addr, a))
        {
            return &g_clients[i];
        }
    }
    return NULL;
}

static unsigned int SrvSessHashAt(shn_u32 session)
{
    return (session * 2654435761u) >> 20 & (SRV_SESS_HASH - 1);
}

static void SrvSessHashAdd(int slot)
{
    unsigned int h = SrvSessHashAt(g_clients[slot].session);
    while (g_sessHash[h] != 0)
    {
        h = (h + 1) & (SRV_SESS_HASH - 1);
    }
    g_sessHash[h] = (short)(slot + 1);
}

static void SrvSessHashRebuild(void)
{
    int i;
    memset(g_sessHash, 0, sizeof(g_sessHash));
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used)
        {
            SrvSessHashAdd(i);
        }
    }
}

/* Every datagram after HELLO comes through here. */
static Client* SrvFindBySession(shn_u32 session)
{
    unsigned int h;
    if (session == 0)
    {
        return NULL;
    }
    for (h = SrvSessHashAt(session); g_sessHash[h] != 0; h = (h + 1) & (SRV_SESS_HASH - 1))
    {
        Client* c = &g_clients[g_sessHash[h] - 1];
        if (c->used && c->session == session)
        {
            return c;
        }
    }
    return NULL;
}

/* Session ids authorise the reconnect path, which rebinds a live session to a
 * new address, so one player's id must say nothing about anyone else's. */
static shn_u32 SrvNewSession(void)
{
    shn_u32 v;
    do
    {
        SrvRandomBytes(&v, (int)sizeof(v));
    } while (v == 0 || SrvFindBySession(v) != NULL);
    return v;
}

static int SrvClientsFromIp(shn_u32 ip)
{
    int i, n = 0;
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && g_clients[i].addr.sin_addr.s_addr == ip) n++;
    }
    return n;
}

static shn_u32 SrvCookie(const struct sockaddr_in* a, unsigned int bucket)
{
    shn_u8  d[10];
    shn_u32 ip = a->sin_addr.s_addr;
    shn_u16 pt = a->sin_port;
    shn_u32 v;

    memcpy(d, &ip, 4);
    memcpy(d + 4, &pt, 2);
    d[6] = (shn_u8)bucket;
    d[7] = (shn_u8)(bucket >> 8);
    d[8] = (shn_u8)(bucket >> 16);
    d[9] = (shn_u8)(bucket >> 24);
    v = (shn_u32)ShnSipHash(g_cookieKey, d, (int)sizeof(d));
    return v ? v : 1u; /* 0 is what a client sends when it has no cookie yet */
}

static int SrvCookieValid(const struct sockaddr_in* a, shn_u32 cookie)
{
    unsigned int bucket = SrvMillis() / SRV_COOKIE_BUCKET_MS;
    if (cookie == 0)
    {
        return 0;
    }
    return cookie == SrvCookie(a, bucket) || cookie == SrvCookie(a, bucket - 1u);
}

/* Returns 1 while this address may still try a password. */
static int SrvPassAllowed(shn_u32 ip, unsigned int now)
{
    int i;
    for (i = 0; i < SRV_PASS_TABLE; i++)
    {
        PassFail* f = &g_passFails[i];
        if (f->fails && f->ip == ip && (now - f->windowMs) < 60000u)
        {
            return f->fails < SRV_PASS_FAILS_PER_MIN;
        }
    }
    return 1;
}

static void SrvPassFailed(shn_u32 ip, unsigned int now)
{
    int i, oldest = -1;
    for (i = 0; i < SRV_PASS_TABLE; i++)
    {
        PassFail* f = &g_passFails[i];
        if (f->fails && f->ip == ip)
        {
            if ((now - f->windowMs) >= 60000u)
            {
                f->windowMs = now;
                f->fails    = 0;
            }
            f->fails++;
            return;
        }
    }
    for (i = 0; i < SRV_PASS_TABLE; i++)
    {
        if (!g_passFails[i].fails)
        {
            oldest = i;
            break;
        }
        if (oldest < 0 || (now - g_passFails[i].windowMs) > (now - g_passFails[oldest].windowMs))
        {
            oldest = i;
        }
    }
    g_passFails[oldest].ip       = ip;
    g_passFails[oldest].windowMs = now;
    g_passFails[oldest].fails    = 1;
}

static int SrvClientCount(void)
{
    int i, n = 0;
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used) n++;
    }
    return n;
}

static void SrvSanitize(char* s, int cap)
{
    int i;
    int keep = 0;
    for (i = 0; i < cap - 1 && s[i]; i++)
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
    s[cap - 1] = '\0';
    if (!keep)
    {
        snprintf(s, (size_t)cap, "Wanderer");
    }
    /* Names (players, marker owners, the server's own) get the chat's slur
     * mask too: a name is shown to everyone, in the roster, over a ghost and
     * in the room list. */
    ShNetChat_Censor(s);
}

/* Chat must not share SrvSanitize's default: a blank line has to stay blank so
 * the caller drops it, instead of broadcasting the word "Wanderer". */
static void SrvSanitizeChat(char* s, int cap)
{
    int i;
    int keep = 0;
    for (i = 0; i < cap - 1 && s[i]; i++)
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
    s[cap - 1] = '\0';
    if (!keep)
    {
        s[0] = '\0';
    }
}

static shn_s32 SrvClampCoord(shn_s32 v)
{
    if (v > SHNET_COORD_MAX)  return SHNET_COORD_MAX;
    if (v < -SHNET_COORD_MAX) return -SHNET_COORD_MAX;
    return v;
}

static int SrvCoordOk(shn_s32 v)
{
    return v >= -SHNET_COORD_MAX && v <= SHNET_COORD_MAX;
}

/* ------------------------------------------------------------------ */
/* Send helpers                                                        */
/* ------------------------------------------------------------------ */

#ifndef SH_MASTER_EMBED
static void WsSend(const struct sockaddr_in* to, const shn_u8* buf, int len);
#endif

static void SrvSend(const struct sockaddr_in* to, const shn_u8* buf, int len)
{
#ifndef SH_MASTER_EMBED
    if (to->sin_zero[0])
    {
        WsSend(to, buf, len);
        return;
    }
#endif
    sendto(g_sock, (const char*)buf, (size_t)len, 0,
           (const struct sockaddr*)to, (ShSockLen)sizeof(*to));
}

static void SrvSendTo(Client* c, shn_u8* buf, int payloadLen, int type)
{
    ShnPutHeader(buf, (shn_u8)type, (shn_u16)payloadLen, c->session);
    SrvSend(&c->addr, buf, SHNET_HDR_SIZE + payloadLen);
}

static void SrvSendEvent(Client* c, int kind, shn_u32 who, const char* text)
{
    shn_u8 buf[SHNET_HDR_SIZE + 8 + SHNET_EVENT_MAX];
    int    off = SHNET_HDR_SIZE;

    if (!(g_featureFlags & SHNET_SF_EVENTS))
    {
        return;
    }
    ShnPutU8(buf, &off, (shn_u8)kind);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutU32(buf, &off, who);
    ShnPutStr(buf, &off, text, SHNET_EVENT_MAX);
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_EVENT);
}

static void SrvBroadcastEvent(int kind, shn_u32 who, const char* text, Client* except)
{
    int i;
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && &g_clients[i] != except)
        {
            SrvSendEvent(&g_clients[i], kind, who, text);
        }
    }
}

static shn_u8 SrvRf(const Client* c);
static Client* SrvRoomHost(shn_u16 room);

static void SrvSendChat(Client* c, int scope, shn_u32 fromId, const char* name, const char* text, const Client* from)
{
    shn_u8 buf[SHNET_HDR_SIZE + 16 + SHNET_NAME_MAX + SHNET_CHAT_MAX];
    int    off = SHNET_HDR_SIZE;

    ShnPutU8(buf, &off, (shn_u8)scope);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutU32(buf, &off, fromId);
    ShnPutStr(buf, &off, name, SHNET_NAME_MAX);
    ShnPutStr(buf, &off, text, SHNET_CHAT_MAX);
    /* Appended for social clients (an older one stops reading at the text):
     * the sender's tag, flags and address token, so a line can be named
     * exactly and dropped by anyone who blocked them. */
    ShnPutU16(buf, &off, from ? from->tag : 0);
    ShnPutU8(buf, &off, from ? SrvRf(from) : 0);
    ShnPutU8(buf, &off, 0);
    ShnPutU32(buf, &off, from ? from->addrTok : 0);
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_CHAT_MSG);
}

static void SrvHandleChatSay(Client* c, const shn_u8* p, int len)
{
    int  off = 0;
    int  scope;
    char text[SHNET_CHAT_MAX];
    int  i;

    if (len < 4 + SHNET_CHAT_MAX)
    {
        return;
    }
    scope = (int)ShnGetU8(p, &off);
    (void)ShnGetU8(p, &off);
    (void)ShnGetU16(p, &off);
    ShnGetStr(p, &off, SHNET_CHAT_MAX, text, sizeof(text));
    SrvSanitizeChat(text, SHNET_CHAT_MAX);
    if (text[0] == '\0')
    {
        return;
    }
    /* Co-op talk travels inside the room, not here; anything else unknown is
     * dropped rather than shouted to the whole server. */
    if (scope != SHNET_CHAT_GLOBAL && scope != SHNET_CHAT_GAME)
    {
        return;
    }
    /* Global chat: one message per SHNET_CHAT_GLOBAL_GAP_MS. The game sends a
     * long message as up to SHNET_CHAT_BURST lines in one go; those are the
     * same message. The game says "wait" itself; this is for one that does not. */
    if (scope == SHNET_CHAT_GLOBAL)
    {
        const unsigned int now = SrvMillis();
        if (c->chatGlobalMs && now - c->chatGlobalMs < SHNET_CHAT_GLOBAL_GAP_MS)
        {
            if (now - c->chatPieceMs > SHNET_CHAT_BURST_MS || ++c->chatPieces > SHNET_CHAT_BURST)
            {
                return;
            }
            c->chatPieceMs = now;
        }
        else
        {
            c->chatGlobalMs = now ? now : 1u;
            c->chatPieceMs  = c->chatGlobalMs;
            c->chatPieces   = 1;
        }
    }
    ShNetChat_Censor(text);

    /* Talk inside a co-op room (map scope from a room member) is the players'
     * own; the public living world is what gets logged and watched. */
    if (!(scope == SHNET_CHAT_GAME && c->room != 0))
    {
        SrvFeed("chat[%s] %s: %s", scope == SHNET_CHAT_GAME ? "level" : "global", c->name, text);
    }

    for (i = 0; i < g_clientHigh; i++)
    {
        Client* o = &g_clients[i];
        if (!o->used)
        {
            continue;
        }
        /* Game chat only reaches players standing in the same map. A client
         * with no map yet (still on a menu) is not in anyone's game. */
        if (scope == SHNET_CHAT_GAME && (o->mapIdx < 0 || o->mapIdx != c->mapIdx))
        {
            continue;
        }
        SrvSendChat(o, scope, c->playerId, c->name, text, c);
    }
}

static void SrvSendReject(const struct sockaddr_in* to, int reason, const char* text)
{
    shn_u8       buf[SHNET_HDR_SIZE + 4 + SHNET_REJECT_MAX];
    int          off = SHNET_HDR_SIZE;
    unsigned int now = SrvMillis();

    if (now - g_rejectWindowMs >= 1000u)
    {
        g_rejectWindowMs = now;
        g_rejectCount    = 0;
    }
    if (++g_rejectCount > SRV_REJECTS_PER_SEC)
    {
        return;
    }
    ShnPutU8(buf, &off, (shn_u8)reason);
    ShnPutU8(buf, &off, 0);
    ShnPutU16(buf, &off, 0);
    ShnPutStr(buf, &off, text, SHNET_REJECT_MAX);
    ShnPutHeader(buf, SHNET_MSG_REJECT, (shn_u16)(off - SHNET_HDR_SIZE), 0);
    SrvSend(to, buf, off);
}

static void SrvSendChallenge(const struct sockaddr_in* to)
{
    shn_u8 buf[SHNET_HDR_SIZE + 4];
    int    off = SHNET_HDR_SIZE;

    ShnPutU32(buf, &off, SrvCookie(to, SrvMillis() / SRV_COOKIE_BUCKET_MS));
    ShnPutHeader(buf, SHNET_MSG_CHALLENGE, 4, 0);
    SrvSend(to, buf, off);
}

static void SrvSendWelcome(Client* c)
{
    shn_u8 buf[SHNET_HDR_SIZE + 20 + SHNET_SERVER_MAX + SHNET_MOTD_MAX];
    int    off = SHNET_HDR_SIZE;

    ShnPutU32(buf, &off, c->session);
    ShnPutU32(buf, &off, c->playerId);
    ShnPutU16(buf, &off, SHNET_PROTO_VER);
    ShnPutU16(buf, &off, SRV_TICK_MS);
    ShnPutU16(buf, &off, SHNET_SNAP_MAX);
    ShnPutU16(buf, &off, (shn_u16)g_featureFlags);
    ShnPutStr(buf, &off, g_serverName, SHNET_SERVER_MAX);
    ShnPutStr(buf, &off, g_motd, SHNET_MOTD_MAX);
    ShnPutU16(buf, &off, c->tag);
    ShnPutU16(buf, &off, 0);
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_WELCOME);
}

/* ------------------------------------------------------------------ */
/* Marker store                                                        */
/* ------------------------------------------------------------------ */

static int SrvMemosOnMap(int mapIdx)
{
    int i, n = 0;
    for (i = 0; i < g_memoCount; i++)
    {
        if (g_memos[i].mapIdx == mapIdx) n++;
    }
    return n;
}

static int SrvMemoRating(const Memo* m)
{
    return (int)m->likes - (int)m->dislikes;
}

/* A message stays seven days, and a day longer for every like it has. */
static long SrvMemoExpiry(const Memo* m)
{
    return m->lifeUnix + SHNET_MEMO_LIFE_S + (long)m->likes * SHNET_MEMO_LIKE_S;
}

/* Every way a marker leaves goes through here, so the players standing on its
 * map see it go instead of reading it until they next walk in. */
static void SrvMemoRemoveAt(int at, int why)
{
    const Memo* m = &g_memos[at];
    int         i;
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* o = &g_clients[i];
        shn_u8  buf[SHNET_HDR_SIZE + 8];
        int     bo = SHNET_HDR_SIZE;
        if (!o->used || o->mapIdx != m->mapIdx || !(o->caps & SHNET_CAP_MEMO2))
        {
            continue;
        }
        ShnPutU32(buf, &bo, m->memoId);
        ShnPutU8(buf, &bo, (shn_u8)m->mapIdx);
        ShnPutU8(buf, &bo, (shn_u8)why);
        ShnPutU16(buf, &bo, 0);
        SrvSendTo(o, buf, bo - SHNET_HDR_SIZE, SHNET_MSG_MEMO_GONE);
    }
    g_memos[at] = g_memos[--g_memoCount];
    g_dbDirty   = 1;
}

/* Drop the lowest-rated, oldest marker on a full map so a busy area keeps
 * turning over instead of freezing at whatever was placed first. */
static void SrvEvictOnMap(int mapIdx)
{
    int i, worst = -1;
    for (i = 0; i < g_memoCount; i++)
    {
        if (g_memos[i].mapIdx != mapIdx)
        {
            continue;
        }
        if (worst < 0 ||
            SrvMemoRating(&g_memos[i]) < SrvMemoRating(&g_memos[worst]) ||
            (SrvMemoRating(&g_memos[i]) == SrvMemoRating(&g_memos[worst]) &&
             g_memos[i].placedUnix < g_memos[worst].placedUnix))
        {
            worst = i;
        }
    }
    if (worst >= 0)
    {
        SrvMemoRemoveAt(worst, SHNET_GONE_RETIRED);
    }
}

/* Death markers older than a day go (one from before markers were dated
 * counts as old), and so do messages whose days have run out. Run at load
 * and once a minute. */
static void SrvPurgeExpired(void)
{
    const long now    = (long)time(NULL);
    const long cutoff = now - SRV_DEATH_TTL_S;
    int        i, deaths = 0, memos = 0;
    for (i = 0; i < g_memoCount; i++)
    {
        const Memo* m    = &g_memos[i];
        const int   kind = m->kind & 0x0F;
        if (kind == SHNET_MARK_DEATH && m->placedUnix < cutoff)
        {
            deaths++;
        }
        else if (kind == SHNET_MARK_MEMO && now >= SrvMemoExpiry(m))
        {
            memos++;
        }
        else
        {
            continue;
        }
        SrvMemoRemoveAt(i--, SHNET_GONE_EXPIRED);
    }
    if (deaths)
    {
        SrvLog("purged %d death marker(s) older than a day", deaths);
    }
    if (memos)
    {
        SrvLog("%d message(s) came to the end of their days (7, and 1 more per like) and were removed", memos);
    }
}

/* One vote per (voter, memo). A voter is an address, held as the server's own
 * token for it (SrvAddrToken) so that no address is ever written down. A
 * set-associative table rather than an exact record: it forgets the oldest
 * votes once a set fills, which bounds memory and still turns a vote flood
 * into one vote per memo per address. */
static Vote* SrvVoteSet(shn_u32 who, shn_u32 memoId, int* bucket)
{
    shn_u8 key[8];
    memcpy(key, &who, 4);
    memcpy(key + 4, &memoId, 4);
    *bucket = (int)(ShnSipHash(g_cookieKey, key, 8) % SRV_VOTE_BUCKETS);
    return g_votes[*bucket];
}

/* +1 or -1 when this voter voted on that memo and the table still knows. */
static int SrvVoteOf(shn_u32 who, shn_u32 memoId)
{
    int         b, w;
    const Vote* set = SrvVoteSet(who, memoId, &b);
    for (w = 0; w < SRV_VOTE_WAYS; w++)
    {
        if (set[w].dir && set[w].memoId == memoId && set[w].who == who)
        {
            return set[w].dir;
        }
    }
    return 0;
}

static int SrvVoteOnce(shn_u32 who, shn_u32 memoId, int dir)
{
    int   b, w;
    Vote* set;

    if (SrvVoteOf(who, memoId))
    {
        return 0;
    }
    set = SrvVoteSet(who, memoId, &b);
    w   = g_voteNext[b];
    g_voteNext[b] = (unsigned char)((w + 1) % SRV_VOTE_WAYS);
    set[w].who    = who;
    set[w].memoId = memoId;
    set[w].dir    = (signed char)dir;
    g_votesDirty  = 1;
    return 1;
}

static void SrvSaveScores(void);

/* Who has voted on what is kept beside the marker store (<store>.votes). A
 * like is a day of a message's life, so a restart must not hand every player
 * their vote back. Only votes on markers that still exist are written, or the
 * file would carry every message there ever was. */
static void SrvSaveVotes(void)
{
    char           path[560];
    const shn_u32  top = g_nextMemoId;
    unsigned char* live;
    FILE*          f;
    int            i, b, w;

    if (!g_dbPath[0] || !g_votesDirty)
    {
        return;
    }
    live = (unsigned char*)calloc((size_t)(top / 8u) + 1u, 1);
    if (!live)
    {
        return;
    }
    for (i = 0; i < g_memoCount; i++)
    {
        const shn_u32 id = g_memos[i].memoId;
        if (id < top) live[id >> 3] |= (unsigned char)(1u << (id & 7u));
    }
    snprintf(path, sizeof(path), "%s.votes", g_dbPath);
    f = fopen(path, "w");
    if (!f)
    {
        free(live);
        SrvLog("could not write %s", path);
        return;
    }
    fprintf(f, "# sh_master votes v1\n");
    fprintf(f, "# voter marker vote   (voter: this server's token for an address, never the address itself)\n");
    for (b = 0; b < SRV_VOTE_BUCKETS; b++)
    {
        for (w = 0; w < SRV_VOTE_WAYS; w++)
        {
            const Vote* v = &g_votes[b][w];
            if (!v->dir || v->memoId >= top || !(live[v->memoId >> 3] & (1u << (v->memoId & 7u))))
            {
                continue;
            }
            fprintf(f, "%08x %u %d\n", (unsigned)v->who, (unsigned)v->memoId, (int)v->dir);
        }
    }
    fclose(f);
    free(live);
    g_votesDirty = 0;
}

/* After the marker store, and after g_cookieKey is set: the table is laid out
 * by this run's key, so each vote is put back in through the front door. */
static void SrvLoadVotes(void)
{
    char  path[560];
    char  line[96];
    FILE* f;
    int   n = 0;

    if (!g_dbPath[0])
    {
        return;
    }
    snprintf(path, sizeof(path), "%s.votes", g_dbPath);
    f = fopen(path, "r");
    if (!f)
    {
        return;
    }
    while (fgets(line, sizeof(line), f))
    {
        unsigned int who, id;
        int          dir;
        if (line[0] == '#' || sscanf(line, "%x %u %d", &who, &id, &dir) != 3 || (dir != 1 && dir != -1))
        {
            continue;
        }
        n += SrvVoteOnce((shn_u32)who, (shn_u32)id, dir);
    }
    fclose(f);
    g_votesDirty = 0;
    if (n)
    {
        SrvLog("loaded %d vote(s) from %s: nobody votes twice on a message for a restart", n, path);
    }
}

static void SrvSaveDb(void)
{
    FILE* f;
    int   i;

    if (!g_dbPath[0])
    {
        return;
    }
    f = fopen(g_dbPath, "w");
    if (!f)
    {
        SrvLog("could not write %s", g_dbPath);
        return;
    }
    /* Plain text on purpose: an admin has to be able to delete one bad marker
     * with a text editor without a tool for it. A tab ends the name, because
     * a name may hold spaces and the typed word comes after it. */
    fprintf(f, "%s\n", SRV_DB_HEAD_V2);
    fprintf(f, "# id owner kind map x y z rot likes dislikes phraseA wordA phraseB wordB placed life name<TAB>typed word\n");
    for (i = 0; i < g_memoCount; i++)
    {
        const Memo* m = &g_memos[i];
        fprintf(f, "%u %u %d %d %d %d %d %d %u %u %u %u %u %u %ld %ld %s\t%s\n",
                m->memoId, m->ownerId, m->kind, m->mapIdx,
                (int)m->x, (int)m->y, (int)m->z, (int)m->rotY,
                (unsigned)m->likes, (unsigned)m->dislikes,
                (unsigned)m->phraseA, (unsigned)m->wordA,
                (unsigned)m->phraseB, (unsigned)m->wordB,
                m->placedUnix, m->lifeUnix, m->ownerName, m->text);
    }
    fclose(f);
    g_dbDirty = 0;
    SrvSaveVotes();
    SrvSaveScores();
}

/* The store as it was before lifetimes, kept once beside the new one: a
 * server from before them cannot read what this one writes. */
static void SrvBackupDbV1(void)
{
    char   to[560];
    char   block[4096];
    size_t n;
    FILE*  in;
    FILE*  out;

    snprintf(to, sizeof(to), "%s.v1", g_dbPath);
    out = fopen(to, "rb");
    if (out)
    {
        fclose(out);
        return;
    }
    in = fopen(g_dbPath, "rb");
    if (!in)
    {
        return;
    }
    out = fopen(to, "wb");
    if (out)
    {
        while ((n = fread(block, 1, sizeof(block), in)) > 0)
        {
            fwrite(block, 1, n, out);
        }
        fclose(out);
        SrvLog("the marker store as it was is kept as %s", to);
    }
    fclose(in);
}

/* A typed word as the server keeps it: printable ASCII with the ends trimmed
 * and the chat's slur mask over it. May come out empty. */
static void SrvCleanMemoText(char* s)
{
    int i, n = 0, start = 0;
    for (i = 0; i < SHNET_MEMO_TEXT_MAX - 1 && s[i]; i++)
    {
        const unsigned char c = (unsigned char)s[i];
        s[i] = (c < 32 || c > 126) ? ' ' : (char)c;
    }
    s[i] = '\0';
    while (s[start] == ' ') start++;
    for (i = start; s[i]; i++) s[n++] = s[i];
    while (n && s[n - 1] == ' ') n--;
    s[n] = '\0';
    ShNetChat_Censor(s);
}

static void SrvLoadDb(void)
{
    FILE*      f   = fopen(g_dbPath, "r");
    char       line[512];
    const long now = (long)time(NULL);
    int        v2  = 0;
    int        old = 0;

    if (!f)
    {
        SrvLog("no marker store at %s (starting empty)", g_dbPath);
        return;
    }
    while (fgets(line, sizeof(line), f))
    {
        Memo m;
        unsigned int id, owner, pa, wa, pb, wb, likes = 0, dislikes = 0;
        int kind, map, x, y, z, rot, rating = 0;
        long unixT, lifeT = 0;
        char nm[64];
        char text[SHNET_MEMO_TEXT_MAX];

        if (line[0] == '#')
        {
            if (!strncmp(line, SRV_DB_HEAD_V2, strlen(SRV_DB_HEAD_V2))) v2 = 1;
            continue;
        }
        if (line[0] == '\n' || line[0] == '\r')
        {
            continue;
        }
        nm[0]   = '\0';
        text[0] = '\0';
        if (v2)
        {
            int         at = 0;
            const char* rest;
            const char* tab;
            size_t      n;
            if (sscanf(line, "%u %u %d %d %d %d %d %d %u %u %u %u %u %u %ld %ld %n",
                       &id, &owner, &kind, &map, &x, &y, &z, &rot, &likes, &dislikes,
                       &pa, &wa, &pb, &wb, &unixT, &lifeT, &at) < 16 || at <= 0)
            {
                continue;
            }
            rest = line + at;
            tab  = strchr(rest, '\t');
            n    = tab ? (size_t)(tab - rest) : strcspn(rest, "\r\n");
            if (n > sizeof(nm) - 1) n = sizeof(nm) - 1;
            memcpy(nm, rest, n);
            nm[n] = '\0';
            if (tab)
            {
                n = strcspn(tab + 1, "\r\n");
                if (n > sizeof(text) - 1) n = sizeof(text) - 1;
                memcpy(text, tab + 1, n);
                text[n] = '\0';
            }
        }
        else if (sscanf(line, "%u %u %d %d %d %d %d %d %d %u %u %u %u %ld %63[^\n]",
                        &id, &owner, &kind, &map, &x, &y, &z, &rot, &rating,
                        &pa, &wa, &pb, &wb, &unixT, nm) < 14)
        {
            continue;
        }
        if (g_memoCount >= SRV_MAX_MEMOS)
        {
            break;
        }
        SrvCleanMemoText(text);
        /* A store written before the server checked template indices may
         * still hold bad ones; they must not be served again. */
        if (map < 0 || map >= SRV_MAP_COUNT ||
            !SrvCoordOk(x) || !SrvCoordOk(y) || !SrvCoordOk(z) ||
            ((kind & 0x0F) == SHNET_MARK_MEMO &&
             (pa >= SHNET_MEMO_PHRASE_MAX ||
              (wa == SHNET_MEMO_NONE ? !text[0] : wa >= SHNET_MEMO_WORD_MAX) ||
              (pb != SHNET_MEMO_NONE && pb >= SHNET_MEMO_PHRASE_MAX) ||
              (wb != SHNET_MEMO_NONE && wb >= SHNET_MEMO_WORD_MAX))))
        {
            continue;
        }
        if (!v2)
        {
            /* One number then, for and against together. */
            if (rating > SRV_RATING_CLAMP)  rating = SRV_RATING_CLAMP;
            if (rating < -SRV_RATING_CLAMP) rating = -SRV_RATING_CLAMP;
            likes    = rating > 0 ? (unsigned int)rating : 0;
            dislikes = rating < 0 ? (unsigned int)-rating : 0;
            /* And no lifetime: every marker's days begin now, as if it had
             * been left today. */
            lifeT = now;
            old++;
        }
        if (likes > SRV_VOTES_MAX)    likes = SRV_VOTES_MAX;
        if (dislikes > SRV_VOTES_MAX) dislikes = SRV_VOTES_MAX;
        memset(&m, 0, sizeof(m));
        m.memoId   = id;
        m.ownerId  = owner;
        m.kind     = kind;
        m.mapIdx   = map;
        m.x        = x;
        m.y        = y;
        m.z        = z;
        m.rotY     = (shn_s16)rot;
        m.likes    = (shn_u16)likes;
        m.dislikes = (shn_u16)dislikes;
        m.phraseA  = (shn_u16)pa;
        m.wordA    = (shn_u16)wa;
        m.phraseB  = (shn_u16)pb;
        m.wordB    = (shn_u16)wb;
        m.placedUnix = unixT;
        m.lifeUnix   = lifeT > 0 ? lifeT : now;
        if ((kind & 0x0F) == SHNET_MARK_MEMO && wa == SHNET_MEMO_NONE)
        {
            snprintf(m.text, sizeof(m.text), "%s", text);
        }
        snprintf(m.ownerName, sizeof(m.ownerName), "%s", nm[0] ? nm : "?");
        SrvSanitize(m.ownerName, SHNET_NAME_MAX);

        g_memos[g_memoCount++] = m;
        if (id >= g_nextMemoId)
        {
            g_nextMemoId = id + 1;
        }
    }
    fclose(f);
    SrvLog("loaded %d markers from %s (next id %u)", g_memoCount, g_dbPath, g_nextMemoId);
    if (old)
    {
        SrvLog("the store is from before messages had lifetimes: the 7 days of all %d markers in it start now", old);
        SrvBackupDbV1();
        g_dbDirty = 1;
    }
}

/* ------------------------------------------------------------------ */
/* Message handlers                                                    */
/* ------------------------------------------------------------------ */

static shn_u32 SrvAddrToken(shn_u32 ipNet);
static shn_u16 SrvNewTag(void);
static int     SrvIsSplitP2(const Client* c);
static void    SrvDupRefresh(void);
#ifndef SH_MASTER_EMBED
static int AdmIsBanned(shn_u32 ipNet, shn_u32 uid);
#endif

static void SrvHandleHello(const struct sockaddr_in* from, const shn_u8* p, int len)
{
    int      off = 0;
    shn_u16  ver;
    int      charaId;
    shn_u32  reconnect;
    char     name[SHNET_NAME_MAX];
    char     build[SHNET_BUILD_MAX];
    shn_u32  proof;
    shn_u32  cookie;
    shn_u32  uid;
    shn_u32  caps;
    Client*  c;
    char     addr[64];
    char     text[SHNET_EVENT_MAX];
    unsigned int now = SrvMillis();
    int      fresh = 0;

    /* Shorter than even the old layout is not a HELLO; answering it at all
     * would turn a 12-byte datagram into a 112-byte one. */
    if (len < SHNET_HELLO_LEN_OLD)
    {
        return;
    }
    if (len < SHNET_HELLO_LEN)
    {
        SrvSendReject(from, SHNET_REJ_VERSION, "Update your game to play online");
        return;
    }
    ver       = ShnGetU16(p, &off);
    (void)ShnGetU8(p, &off);
    charaId   = (int)ShnGetU8(p, &off);
    reconnect = ShnGetU32(p, &off);
    ShnGetStr(p, &off, SHNET_NAME_MAX, name, SHNET_NAME_MAX);
    ShnGetStr(p, &off, SHNET_BUILD_MAX, build, SHNET_BUILD_MAX);
    proof  = ShnGetU32(p, &off);
    cookie = ShnGetU32(p, &off);
    uid    = (len >= SHNET_HELLO_LEN_UID) ? ShnGetU32(p, &off) : 0;
    caps   = (len >= SHNET_HELLO_LEN_CAPS) ? ShnGetU32(p, &off) : 0;

    if (ver != SHNET_PROTO_VER)
    {
        SrvSendReject(from, SHNET_REJ_VERSION, "Wrong protocol version");
        return;
    }
    /* Nothing below runs, logs or allocates for a sender that has not shown it
     * receives at its source address; forged sources stop here. */
    if (!SrvCookieValid(from, cookie))
    {
        SrvSendChallenge(from);
        return;
    }

    SrvAddrStr(from, addr, (int)sizeof(addr));

#ifndef SH_MASTER_EMBED
    if (AdmIsBanned(from->sin_addr.s_addr, uid))
    {
        SrvSendReject(from, SHNET_REJ_BANNED, "You are banned from this server");
        SrvWarnIp(from->sin_addr.s_addr, SRV_WARN_BANNED, "rejected %s: banned", addr);
        return;
    }
#endif

    if (g_password[0] && proof != ShnPasswordProof(g_password, cookie))
    {
        if (!SrvPassAllowed(from->sin_addr.s_addr, now))
        {
            return;
        }
        SrvPassFailed(from->sin_addr.s_addr, now);
        SrvSendReject(from, SHNET_REJ_PASSWORD, "Password required or incorrect");
        SrvLog("rejected %s: bad password", addr);
        return;
    }
    if (charaId >= SRV_CHARA_MAX)
    {
        charaId = 0;
    }
    /* Build allow-list: a deterrent against casually modified clients (the id
     * is the client exe's hash). Off unless the admin listed at least one id. */
    if (g_allowedBuildCount > 0)
    {
        int ok = 0, k;
        for (k = 0; k < g_allowedBuildCount; k++)
        {
            if (strncmp(build, g_allowedBuilds[k], SHNET_BUILD_MAX - 1) == 0) { ok = 1; break; }
        }
        if (!ok)
        {
            SrvSendReject(from, SHNET_REJ_BUILD, "This game build is not approved on this server");
            SrvLog("rejected %s: build %s is not on the allow-list", addr, build);
            return;
        }
    }

    SrvSanitize(name, SHNET_NAME_MAX);
    /* '#' starts a tag in every command ("Harry#2048"); a name that held one
     * could pose as someone else's tagged name. */
    {
        char* h;
        for (h = name; *h; h++) if (*h == '#') *h = '-';
    }

    /* An identical HELLO from an address already in the table is a retry the
     * WELCOME did not reach: answer again with the SAME session, or the client
     * would get a new identity every second of packet loss. */
    c = SrvFindByAddr(from);
    if (!c && reconnect)
    {
        /* A NAT rebinding changes the port, not the address. Requiring the
         * same IP means a leaked session id is useless from anywhere else. */
        c = SrvFindBySession(reconnect);
        if (c && c->addr.sin_addr.s_addr != from->sin_addr.s_addr)
        {
            c = NULL;
        }
    }

    if (!c)
    {
        int i;
        if (SrvClientCount() >= g_maxClients)
        {
            SrvSendReject(from, SHNET_REJ_FULL, "Server is full");
            SrvWarnIp(from->sin_addr.s_addr, SRV_WARN_FULL, "rejected %s: the server is full (%d players)",
                      addr, g_maxClients);
            return;
        }
        if (SrvClientsFromIp(from->sin_addr.s_addr) >= g_maxPerIp)
        {
            SrvSendReject(from, SHNET_REJ_FULL, "Too many players from your address");
            SrvLog("rejected %s: %d players already on that address", addr, g_maxPerIp);
            return;
        }
        for (i = 0; i < SRV_MAX_CLIENTS; i++)
        {
            if (!g_clients[i].used)
            {
                c = &g_clients[i];
                break;
            }
        }
        if (!c)
        {
            SrvSendReject(from, SHNET_REJ_FULL, "Server is full");
            return;
        }
        memset(c, 0, sizeof(*c));
        c->used     = 1;
        c->playerId = g_nextPlayerId++;
        c->session  = SrvNewSession();
        c->joinMs   = SrvMillis();
        if (i + 1 > g_clientHigh)
        {
            g_clientHigh = i + 1;
        }
        SrvSessHashAdd(i);
        c->mapIdx   = -1;
        c->tag      = SrvNewTag();
        c->addrTok  = SrvAddrToken(from->sin_addr.s_addr);

        fresh       = 1;

        /* A split-screen Player 2 is part of Player 1's game, not a visitor
         * of its own. */
        /* The arrival is announced once the visitor has stayed a while
         * (SrvAnnounceArrivals), not here. */
        SrvFeed("+ %s#%04u joined from %s (id %u, build %s%s)", name, (unsigned)c->tag, addr, c->playerId, build,
                (caps & SHNET_CAP_SPLIT_P2) ? ", split-screen Player 2" : "");
    }

    c->addr    = *from;
    c->charaId = charaId;
    c->lastRxMs = now;
    if (strncmp(c->name, name, SHNET_NAME_MAX) != 0) g_namesDirty = 1;
    memcpy(c->name, name, SHNET_NAME_MAX);
    memcpy(c->build, build, SHNET_BUILD_MAX);
    c->uid  = uid;
    c->caps = caps;

    /* A client retries HELLO until it hears WELCOME; one answer per gap is
     * enough to get through loss and keeps a HELLO loop from being a pump. */
    if (!fresh && (now - c->lastWelcomeMs) < SRV_WELCOME_GAP_MS)
    {
        return;
    }
    c->lastWelcomeMs = now;
    SrvSendWelcome(c);
    if (fresh && g_motd[0])
    {
        SrvSendEvent(c, SHNET_EV_SERVER, 0, g_motd);
    }
}

static void SrvHandleState(Client* c, const shn_u8* p, int len)
{
    int off = 0;
    if (len < 28)
    {
        return;
    }
    (void)ShnGetU32(p, &off); /* sequence; ordering does not matter for ghosts */
    c->mapIdx  = (int)ShnGetU8(p, &off);
    c->charaId = (int)ShnGetU8(p, &off);
    c->flags   = (int)ShnGetU8(p, &off);
    (void)ShnGetU8(p, &off);
    c->x      = ShnGetS32(p, &off);
    c->y      = ShnGetS32(p, &off);
    c->z      = ShnGetS32(p, &off);
    c->rotY   = ShnGetS16(p, &off);
    c->health = ShnGetS16(p, &off);
    c->anim   = ShnGetU16(p, &off);
    c->frame  = ShnGetU16(p, &off);

    if (c->mapIdx < 0 || c->mapIdx >= SRV_MAP_COUNT)
    {
        c->mapIdx = -1;
    }
    if (c->charaId >= SRV_CHARA_MAX)
    {
        c->charaId = 0;
    }
    c->x = SrvClampCoord(c->x);
    c->y = SrvClampCoord(c->y);
    c->z = SrvClampCoord(c->z);
}

static void SrvHandlePing(Client* c, const shn_u8* p, int len)
{
    shn_u8 buf[SHNET_HDR_SIZE + 8];
    int    off = SHNET_HDR_SIZE;
    int    ro  = 0;
    shn_u32 clientMs;

    if (len < 4)
    {
        return;
    }
    clientMs = ShnGetU32(p, &ro);
    /* Newer games add the round trip they measured on the last PONG. */
    if (len >= 8)
    {
        const shn_u32      rtt = ShnGetU32(p, &ro);
        const unsigned int now = SrvMillis();
        c->pingMs = rtt > 9999u ? 9999 : (int)rtt;
        if (c->pingMs >= SRV_PING_NOTE_MS && now - c->pingLogMs >= 300000u)
        {
            SrvLog("~ %s (id %u) has a %d ms ping", c->name, c->playerId, c->pingMs);
            c->pingLogMs = now ? now : 1u;
        }
    }
    ShnPutU32(buf, &off, clientMs);
    ShnPutU32(buf, &off, SrvMillis());
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_PONG);
}

static void SrvHandleRosterReq(Client* c)
{
    shn_u8 buf[SHNET_MTU];
    int    i;
    int    sent  = 0;
    int    total = 0;
    unsigned int now = SrvMillis();
    /* A social client gets the tag, flags and address token on every entry;
     * the header's last field says how long an entry is. */
    const int social = (c->caps & SHNET_CAP_SOCIAL) != 0;
    const int entry  = social ? SHNET_ROSTER_ENTRY_SOCIAL : SHNET_ROSTER_ENTRY;
    const int perDg  = (SHNET_MAX_PAYLOAD - 8) / entry;

    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && !SrvIsSplitP2(&g_clients[i])) total++;
    }
    SrvDupRefresh();

    i = 0;
    while (sent < total)
    {
        int off   = SHNET_HDR_SIZE;
        int count = 0;
        int hdrAt;

        hdrAt = off;
        ShnPutU16(buf, &off, (shn_u16)total);
        ShnPutU16(buf, &off, 0); /* count, back-patched */
        ShnPutU16(buf, &off, (shn_u16)sent);
        ShnPutU16(buf, &off, (shn_u16)(social ? entry : 0));

        for (; i < g_clientHigh && count < perDg; i++)
        {
            Client* o = &g_clients[i];
            if (!o->used || SrvIsSplitP2(o))
            {
                continue;
            }
            ShnPutU32(buf, &off, o->playerId);
            ShnPutU8(buf, &off, (shn_u8)(o->mapIdx < 0 ? 0xFF : o->mapIdx));
            ShnPutU8(buf, &off, (shn_u8)o->charaId);
            ShnPutU8(buf, &off, (shn_u8)o->flags);
            ShnPutU8(buf, &off, 0);
            ShnPutU16(buf, &off, (shn_u16)(o->pingMs > 65535 ? 65535 : o->pingMs));
            ShnPutU16(buf, &off, (shn_u16)((now - o->joinMs) / 60000u));
            ShnPutStr(buf, &off, o->name, SHNET_NAME_MAX);
            if (social)
            {
                ShnPutU16(buf, &off, o->tag);
                ShnPutU8(buf, &off, SrvRf(o));
                ShnPutU8(buf, &off, 0);
                ShnPutU32(buf, &off, o->addrTok);
            }
            count++;
        }

        {
            int patch = hdrAt + 2;
            ShnPutU16(buf, &patch, (shn_u16)count);
        }
        SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_ROSTER);

        sent += count;
        if (count == 0)
        {
            break;
        }
    }
}

/* A message with a typed word has no word index for a client from before
 * them to look up; it would show an empty box, so it is not sent one. */
static int SrvMemoReadableBy(const Memo* m, const Client* c)
{
    return (c->caps & SHNET_CAP_MEMO2) || (m->kind & 0x0F) != SHNET_MARK_MEMO || m->wordA != SHNET_MEMO_NONE;
}

/* One marker as this client reads it: the entry every client knows, with for
 * and against as the single number it used to be, and for a client that asked
 * (SHNET_CAP_MEMO2) the two counts, its own vote and the typed word after. */
static void SrvPutMemo(shn_u8* buf, int* o, const Memo* m, const Client* to)
{
    int rating = SrvMemoRating(m);
    if (rating > SRV_RATING_CLAMP)  rating = SRV_RATING_CLAMP;
    if (rating < -SRV_RATING_CLAMP) rating = -SRV_RATING_CLAMP;
    ShnPutU32(buf, o, m->memoId);
    ShnPutU32(buf, o, m->ownerId);
    ShnPutU8(buf, o, (shn_u8)m->kind);
    ShnPutU8(buf, o, (shn_u8)m->mapIdx);
    ShnPutS16(buf, o, (shn_s16)rating);
    ShnPutU16(buf, o, m->phraseA);
    ShnPutU16(buf, o, m->wordA);
    ShnPutU16(buf, o, m->phraseB);
    ShnPutU16(buf, o, m->wordB);
    ShnPutS32(buf, o, m->x);
    ShnPutS32(buf, o, m->y);
    ShnPutS32(buf, o, m->z);
    ShnPutS16(buf, o, m->rotY);
    ShnPutStr(buf, o, m->ownerName, SHNET_NAME_MAX);
    if (to->caps & SHNET_CAP_MEMO2)
    {
        ShnPutU16(buf, o, m->likes);
        ShnPutU16(buf, o, m->dislikes);
        ShnPutU8(buf, o, (shn_u8)(signed char)SrvVoteOf(SrvAddrToken(to->addr.sin_addr.s_addr), m->memoId));
        ShnPutU8(buf, o, 0);
        ShnPutStr(buf, o, m->text, SHNET_MEMO_TEXT_MAX);
    }
}

static void SrvHandleMemoQuery(Client* c, const shn_u8* p, int len)
{
    shn_u8    buf[SHNET_MTU];
    int       off = 0;
    int       mapIdx;
    int       kinds;
    int       i;
    int       emitted = 0;
    const int perPage = (c->caps & SHNET_CAP_MEMO2) ? SHNET_MEMO_V2_MAX : SHNET_MEMO_MAX;

    if (!(g_featureFlags & SHNET_SF_MEMOS))
    {
        return;
    }
    if (len < 8)
    {
        return;
    }
    mapIdx = (int)ShnGetU8(p, &off);
    kinds  = (int)ShnGetU8(p, &off);

    if (mapIdx < 0 || mapIdx >= SRV_MAP_COUNT)
    {
        return;
    }

    i = 0;
    do
    {
        int o     = SHNET_HDR_SIZE;
        int count = 0;
        int hdrAt = o;

        ShnPutU8(buf, &o, (shn_u8)mapIdx);
        ShnPutU8(buf, &o, 0);
        ShnPutU16(buf, &o, 0); /* count, back-patched */
        ShnPutU32(buf, &o, 0);

        for (; i < g_memoCount && count < perPage; i++)
        {
            const Memo* m = &g_memos[i];
            if (m->mapIdx != mapIdx)
            {
                continue;
            }
            if (!(kinds & (1 << (m->kind & 0x0F))) && kinds != 0xFF) /* mask the emote nibble */
            {
                continue;
            }
            if (!SrvMemoReadableBy(m, c))
            {
                continue;
            }
            SrvPutMemo(buf, &o, m, c);
            count++;
        }

        {
            int patch = hdrAt + 2;
            ShnPutU16(buf, &patch, (shn_u16)count);
        }
        SrvSendTo(c, buf, o - SHNET_HDR_SIZE, SHNET_MSG_MEMO_LIST);
        emitted += count;

        /* An empty list still goes out once: the client is retrying until it
         * hears something, and "this map has no markers" is an answer. */
        if (count == 0)
        {
            break;
        }
    } while (i < g_memoCount);

    if (g_verbose)
    {
        SrvLog("  %s queried map %d -> %d markers", c->name, mapIdx, emitted);
    }
}

/* Live markers: push one memo to the players on its map now, so a new one
 * appears, and a vote shows in its totals, without waiting for their next
 * map-entry query. Reuses the MEMO_LIST wire (one entry); the client merges by
 * memoId. A new memo skips its owner, who is answered with an ACK. */
static void SrvPushMemo(const Memo* m, int toOwner)
{
    int i;
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* o = &g_clients[i];
        shn_u8  buf[SHNET_HDR_SIZE + 8 + SHNET_MEMO_ENTRY_V2];
        int     bo = SHNET_HDR_SIZE;
        if (!o->used || o->mapIdx != m->mapIdx || (!toOwner && SRV_IDENT(o) == m->ownerId) ||
            !SrvMemoReadableBy(m, o))
        {
            continue;
        }
        ShnPutU8(buf, &bo, (shn_u8)m->mapIdx);
        ShnPutU8(buf, &bo, 0);
        ShnPutU16(buf, &bo, 1); /* one entry */
        ShnPutU32(buf, &bo, 0);
        SrvPutMemo(buf, &bo, m, o);
        SrvSendTo(o, buf, bo - SHNET_HDR_SIZE, SHNET_MSG_MEMO_LIST);
    }
}

static void SrvHandleMemoPlace(Client* c, const shn_u8* p, int len)
{
    int     off = 0;
    Memo    m;
    shn_u8  ack[SHNET_HDR_SIZE + 8];
    int     ao = SHNET_HDR_SIZE;
    int     mine = 0;
    int     i;
    shn_u32 ip;

    if (!(g_featureFlags & SHNET_SF_MEMOS))
    {
        return;
    }
    if (len < 28)
    {
        return;
    }

    memset(&m, 0, sizeof(m));
    m.kind    = (int)ShnGetU8(p, &off);
    m.mapIdx  = (int)ShnGetU8(p, &off);
    m.phraseA = ShnGetU16(p, &off);
    m.wordA   = ShnGetU16(p, &off);
    m.phraseB = ShnGetU16(p, &off);
    m.wordB   = ShnGetU16(p, &off);
    (void)ShnGetU16(p, &off);
    m.x       = ShnGetS32(p, &off);
    m.y       = ShnGetS32(p, &off);
    m.z       = ShnGetS32(p, &off);
    m.rotY    = ShnGetS16(p, &off);
    (void)ShnGetU16(p, &off);
    if (len >= SHNET_MEMO_PLACE_LEN_TEXT)
    {
        ShnGetStr(p, &off, SHNET_MEMO_TEXT_MAX, m.text, SHNET_MEMO_TEXT_MAX);
    }

    if (m.mapIdx < 0 || m.mapIdx >= SRV_MAP_COUNT)
    {
        return;
    }
    /* kind byte: low nibble = marker kind, high nibble = emote (memos only). */
    if ((m.kind & 0x0F) > SHNET_MARK_SAVE)
    {
        return;
    }
    if ((m.kind & 0x0F) != SHNET_MARK_MEMO && (m.kind & 0xF0) != 0)
    {
        return;
    }
    if ((m.kind & 0x0F) == SHNET_MARK_DEATH && !(g_featureFlags & SHNET_SF_DEATHS))
    {
        return;
    }
    if (!SrvCoordOk(m.x) || !SrvCoordOk(m.y) || !SrvCoordOk(m.z))
    {
        return;
    }
    /* Template indices are persisted and replayed to every later visitor, so
     * an out-of-table one would be a stored attack on clients that index with
     * it. Only memos use them; the other kinds carry none. */
    if ((m.kind & 0x0F) == SHNET_MARK_MEMO)
    {
        /* No word index means the word was typed. It is stored and shown to
         * everyone who passes, so it is cleaned and slur-masked here whatever
         * the client did, and a word that cleans away to nothing is refused. */
        if (m.wordA == SHNET_MEMO_NONE)
        {
            SrvCleanMemoText(m.text);
            if (!m.text[0])
            {
                return;
            }
        }
        else
        {
            m.text[0] = '\0';
        }
        if (m.phraseA >= SHNET_MEMO_PHRASE_MAX || (m.wordA != SHNET_MEMO_NONE && m.wordA >= SHNET_MEMO_WORD_MAX))
        {
            return;
        }
        if (m.phraseB != SHNET_MEMO_NONE && m.phraseB >= SHNET_MEMO_PHRASE_MAX)
        {
            return;
        }
        if (m.wordB != SHNET_MEMO_NONE && m.wordB >= SHNET_MEMO_WORD_MAX)
        {
            return;
        }
    }
    else
    {
        m.phraseA = m.wordA = m.phraseB = m.wordB = SHNET_MEMO_NONE;
        m.text[0] = '\0';
    }
    /* Deaths are exempt: they are already one per death by the dedupe below,
     * and dying twice in five seconds is a real thing that happens. */
    if ((m.kind & 0x0F) != SHNET_MARK_DEATH)
    {
        unsigned int now = SrvMillis();
        if (c->memoPlaced && (now - c->lastMemoMs) < SRV_MEMO_GAP_MS)
        {
            return;
        }
    }

    /* The client latches its death report, but a reconnect or a replayed
     * datagram can still produce a second one; collapse those here so a single
     * death never leaves a cluster of markers. */
    if ((m.kind & 0x0F) == SHNET_MARK_DEATH)
    {
        unsigned int now = SrvMillis();
        shn_s32      dx  = m.x - c->lastDeathX;
        shn_s32      dz  = m.z - c->lastDeathZ;
        if (dx < 0) dx = -dx;
        if (dz < 0) dz = -dz;
        if (c->lastDeathMs && (now - c->lastDeathMs) < SRV_DEATH_DEDUPE_MS &&
            dx < (SRV_DEATH_DEDUPE_DIST) && dz < (SRV_DEATH_DEDUPE_DIST))
        {
            return;
        }
        c->lastDeathMs = now;
        c->lastDeathX  = m.x;
        c->lastDeathZ  = m.z;
    }

    /* Keyed on the address, not the playerId: a playerId is new on every
     * HELLO, so a per-id cap was reset by simply reconnecting. */
    ip = c->addr.sin_addr.s_addr;

    /* A player keeps SRV_MEMOS_PER_LEVEL messages on a map: one more retires
     * their oldest there (as many as it takes). Owned by the persistent uid when the client has one
     * (two players behind one router keep their own), else by the address. */
    while ((m.kind & 0x0F) != SHNET_MARK_DEATH)
    {
        int here = 0, oldest = -1;
        for (i = 0; i < g_memoCount; i++)
        {
            const Memo* o = &g_memos[i];
            if (o->mapIdx != m.mapIdx || (o->kind & 0x0F) == SHNET_MARK_DEATH ||
                !(c->uid ? o->ownerId == c->uid : o->ownerIp == ip))
            {
                continue;
            }
            here++;
            if (oldest < 0 || o->placedUnix < g_memos[oldest].placedUnix)
            {
                oldest = i;
            }
        }
        if (here >= SRV_MEMOS_PER_LEVEL && oldest >= 0)
        {
            SrvLog("  %s has %d messages on map %d; retiring the oldest (id %u)", c->name, here, m.mapIdx,
                   g_memos[oldest].memoId);
            SrvMemoRemoveAt(oldest, SHNET_GONE_RETIRED);
            continue; /* a store from before this limit can hold more: down to it */
        }
        break;
    }
    for (i = 0; i < g_memoCount; i++)
    {
        if (g_memos[i].ownerIp == ip) mine++;
    }
    if (mine >= SRV_MEMOS_PER_USER)
    {
        /* Retire this address's oldest rather than refusing: a player who hit
         * the cap should still be able to leave a message. */
        int oldest = -1;
        for (i = 0; i < g_memoCount; i++)
        {
            if (g_memos[i].ownerIp != ip)
            {
                continue;
            }
            if (oldest < 0 || g_memos[i].placedUnix < g_memos[oldest].placedUnix)
            {
                oldest = i;
            }
        }
        if (oldest >= 0)
        {
            SrvMemoRemoveAt(oldest, SHNET_GONE_RETIRED);
        }
    }

    while (SrvMemosOnMap(m.mapIdx) >= SRV_MEMOS_PER_MAP)
    {
        SrvEvictOnMap(m.mapIdx);
    }
    if (g_memoCount >= SRV_MAX_MEMOS)
    {
        SrvEvictOnMap(m.mapIdx);
    }
    if (g_memoCount >= SRV_MAX_MEMOS)
    {
        return;
    }

    m.memoId     = g_nextMemoId++;
    m.ownerId    = SRV_IDENT(c);
    m.ownerIp    = ip;
    m.likes      = 0;
    m.dislikes   = 0;
    m.placedUnix = (long)time(NULL);
    m.lifeUnix   = m.placedUnix;
    memcpy(m.ownerName, c->name, SHNET_NAME_MAX);

    g_memos[g_memoCount++] = m;
    g_dbDirty = 1;
    if ((m.kind & 0x0F) != SHNET_MARK_DEATH)
    {
        c->lastMemoMs = SrvMillis();
        c->memoPlaced = 1;
    }

    ShnPutU32(ack, &ao, m.memoId);
    ShnPutU32(ack, &ao, (shn_u32)m.mapIdx);
    SrvSendTo(c, ack, ao - SHNET_HDR_SIZE, SHNET_MSG_MEMO_ACK);

    SrvPushMemo(&m, 0); /* live: everyone else on this map sees it now */

    SrvFeedMemo(c->name, (int)m.kind, (int)m.phraseA, (int)m.wordA, (int)m.phraseB, (int)m.wordB, (int)m.mapIdx,
                m.memoId, m.text);

    if ((m.kind & 0x0F) == SHNET_MARK_DEATH)
    {
        char text[SHNET_EVENT_MAX];
        snprintf(text, sizeof(text), "%s died", c->name);
        SrvBroadcastEvent(SHNET_EV_DEATH, c->playerId, text, c);
    }
}

/* A like or a dislike on a message. Each like is a day more of its life
 * (SrvMemoExpiry); a dislike is counted and shown and takes nothing away, or
 * two players could delete a third's message between them. */
static void SrvHandleMemoRate(Client* c, const shn_u8* p, int len)
{
    int     off = 0;
    shn_u32 id;
    int     delta;
    int     i;

    if (len < 8)
    {
        return;
    }
    id    = ShnGetU32(p, &off);
    delta = (int)(signed char)ShnGetU8(p, &off);

    for (i = 0; i < g_memoCount; i++)
    {
        Memo* m = &g_memos[i];
        if (m->memoId != id)
        {
            continue;
        }
        if ((m->kind & 0x0F) != SHNET_MARK_MEMO || m->ownerId == SRV_IDENT(c))
        {
            return; /* messages only, and never one's own */
        }
        /* You rate what you are reading, which means standing on its map;
         * this also stops one client sweeping ratings across the whole store. */
        if (c->mapIdx != m->mapIdx)
        {
            return;
        }
        if (!SrvVoteOnce(SrvAddrToken(c->addr.sin_addr.s_addr), id, delta >= 0 ? 1 : -1))
        {
            return;
        }
        if (delta >= 0)
        {
            if (m->likes < SRV_VOTES_MAX) m->likes++;
        }
        else if (m->dislikes < SRV_VOTES_MAX)
        {
            m->dislikes++;
        }
        g_dbDirty = 1;
        /* Everyone standing on the map sees the new totals, the voter and
         * the author included. */
        SrvPushMemo(m, 1);
        if (g_verbose)
        {
            SrvLog("  %s %s marker %u (now %u for, %u against)", c->name, delta >= 0 ? "liked" : "disliked",
                   (unsigned)id, (unsigned)m->likes, (unsigned)m->dislikes);
        }
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Snapshots                                                           */
/* ------------------------------------------------------------------ */

/* Position fan-out is filtered by MAP on the server rather than by distance:
 * the server has no collision or geometry, so it cannot know what is visible,
 * and the client's own online_ghost_range already handles the near case. Map
 * filtering is what actually matters — it keeps a 60-player server's traffic
 * proportional to the people you could plausibly meet.
 *
 * One datagram holds SHNET_SNAP_MAX peers. When a map has more than that, the
 * NEAREST ones go out: in slot order a player standing next to you could be
 * the one left off, while the whole-town view makes far players visible too,
 * so the cut has to fall on the far end. */
typedef struct
{
    int                idx;
    unsigned long long d2;
} SnapPick;

static int SrvSnapPickCmp(const void* a, const void* b)
{
    const SnapPick* pa = (const SnapPick*)a;
    const SnapPick* pb = (const SnapPick*)b;
    return (pa->d2 > pb->d2) - (pa->d2 < pb->d2);
}

static void SrvSendSnapshots(unsigned int now)
{
    static SnapPick picks[SRV_MAX_CLIENTS];
    int i;
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* c = &g_clients[i];
        shn_u8  buf[SHNET_MTU];
        int     off   = SHNET_HDR_SIZE;
        int     count = 0;
        int     hdrAt;
        int     j;

        if (!c->used || c->mapIdx < 0)
        {
            continue;
        }
        if (now - c->lastSnapMs < SRV_TICK_MS)
        {
            continue;
        }
        c->lastSnapMs = now;

        if (!(g_featureFlags & SHNET_SF_GHOSTS))
        {
            continue;
        }

        hdrAt = off;
        ShnPutU32(buf, &off, now);
        ShnPutU16(buf, &off, 0); /* count, back-patched */
        ShnPutU16(buf, &off, 0);

        {
            int n = 0;
            for (j = 0; j < g_clientHigh; j++)
            {
                Client* o = &g_clients[j];
                long long dx, dz;
                unsigned long long ux, uz;
                if (!o->used || o == c || o->mapIdx != c->mapIdx)
                {
                    continue;
                }
                /* Coordinates are clamped on receipt, so |d| < 2^25 and the
                 * squares cannot overflow; squaring unsigned keeps it defined
                 * even if that clamp is ever loosened. */
                dx = (long long)o->x - c->x;
                dz = (long long)o->z - c->z;
                ux = (unsigned long long)(dx < 0 ? -dx : dx);
                uz = (unsigned long long)(dz < 0 ? -dz : dz);
                picks[n].idx = j;
                picks[n].d2  = ux * ux + uz * uz;
                n++;
            }
            if (n > SHNET_SNAP_MAX)
            {
                qsort(picks, (size_t)n, sizeof(picks[0]), SrvSnapPickCmp);
                n = SHNET_SNAP_MAX;
            }
            picks[n].idx = -1;
        }

        for (j = 0; picks[j].idx >= 0; j++)
        {
            Client* o = &g_clients[picks[j].idx];
            ShnPutU32(buf, &off, o->playerId);
            ShnPutU8(buf, &off, (shn_u8)o->charaId);
            ShnPutU8(buf, &off, (shn_u8)o->flags);
            ShnPutS32(buf, &off, o->x);
            ShnPutS32(buf, &off, o->y);
            ShnPutS32(buf, &off, o->z);
            ShnPutS16(buf, &off, o->rotY);
            ShnPutU16(buf, &off, o->anim);
            ShnPutU16(buf, &off, o->frame);
            count++;
        }

        /* Nothing to say: skip the datagram entirely. The client's stale
         * timer removes ghosts on its own, so silence is a valid message and
         * an empty map costs zero bandwidth. */
        if (count == 0)
        {
            continue;
        }

        {
            int patch = hdrAt + 4;
            ShnPutU16(buf, &patch, (shn_u16)count);
        }
        if (g_verbose && !c->loggedSnap)
        {
            c->loggedSnap = 1;
            SrvLog("  -> first snapshot to %s: %d peer(s) on map %d, %d bytes",
                   c->name, count, c->mapIdx, SHNET_HDR_SIZE + off - SHNET_HDR_SIZE);
        }
        SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_SNAPSHOT);
    }
}

static void SrvRoomLeave(Client* c, int notify); /* defined with the co-op rooms below */

static void SrvExpire(unsigned int now)
{
    int i;
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* c = &g_clients[i];
        char    text[SHNET_EVENT_MAX];

        /* A machine asleep with the game open wakes for a few seconds now
         * and then, says hello and goes quiet again: everyone was told that
         * player entered and faded away, over and over. An arrival is told
         * once it has outlasted that, and a visit never told of ends untold. */
        if (c->used && !c->announced && (now - c->joinMs) >= SRV_ANNOUNCE_MS &&
            (now - c->lastRxMs) < SRV_TIMEOUT_MS)
        {
            c->announced = 1;
            if (!SrvIsSplitP2(c))
            {
                snprintf(text, sizeof(text), "%s entered the fog", c->name);
                SrvBroadcastEvent(SHNET_EV_JOIN, c->playerId, text, c);
            }
        }
        if (!c->used || (now - c->lastRxMs) < SRV_TIMEOUT_MS)
        {
            continue;
        }
        snprintf(text, sizeof(text), "%s faded away", c->name);
        {
            char stay[48];
            SrvStayStr(c, stay, (int)sizeof(stay));
            SrvFeed("- %s timed out (id %u, %s, nothing heard for %u s)", c->name, c->playerId, stay,
                    (now - c->lastRxMs) / 1000u);
        }
        SrvRoomLeave(c, 1); /* notify the room before the slot is freed */
        c->used = 0;
        g_namesDirty = 1;
        if (!SrvIsSplitP2(c) && c->announced) SrvBroadcastEvent(SHNET_EV_LEAVE, c->playerId, text, NULL);
    }
    while (g_clientHigh > 0 && !g_clients[g_clientHigh - 1].used)
    {
        g_clientHigh--;
    }
    SrvSessHashRebuild();
}

/* ------------------------------------------------------------------ */
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Co-op rooms (relay)                                                 */
/* ------------------------------------------------------------------ */

#define SRV_ROOM_MAX_PLAYERS 8

static Client* SrvRoomHost(shn_u16 room)
{
    int i;
    if (!room) return NULL;
    for (i = 0; i < g_clientHigh; i++)
        if (g_clients[i].used && g_clients[i].room == room && g_clients[i].roomHost)
            return &g_clients[i];
    return NULL;
}

static int SrvRoomCount(shn_u16 room)
{
    int i, n = 0;
    if (!room) return 0;
    for (i = 0; i < g_clientHigh; i++)
        if (g_clients[i].used && g_clients[i].room == room) n++;
    return n;
}

/* Seats held for invited players on their way in (see Client.resv). */
#define SRV_HOLD_ACCEPT_MS 90000u
#define SRV_HOLD_SAVING_MS 330000u
#define SRV_HOLD_SLOTS     ((int)(sizeof(((Client*)0)->resv) / sizeof(((Client*)0)->resv[0])))

static int SrvHoldIsFor(const Client* host, int k, const Client* who)
{
    if (host->resv[k].playerId != 0 && host->resv[k].playerId == who->playerId) return 1;
    /* The seat a split-screen pair held for Player 2: the same address. */
    return SrvIsSplitP2(who) && host->resv[k].ip == who->addr.sin_addr.s_addr;
}

/* Seats held for anyone but `except`. Holds that ran out are let go here. */
static int SrvRoomHeld(Client* host, unsigned int now, const Client* except)
{
    int k, n = 0;
    for (k = 0; k < SRV_HOLD_SLOTS; k++)
    {
        if (host->resv[k].seats <= 0) continue;
        if ((int)(host->resv[k].untilMs - now) <= 0) { host->resv[k].seats = 0; continue; }
        if (except && SrvHoldIsFor(host, k, except)) continue;
        n += host->resv[k].seats;
    }
    return n;
}

static void SrvRoomHold(Client* host, const Client* guest, int seats, unsigned int ms)
{
    int                k, slot = -1;
    const unsigned int now = SrvMillis();
    for (k = 0; k < SRV_HOLD_SLOTS; k++)
    {
        if (host->resv[k].seats > 0 && host->resv[k].playerId == guest->playerId) { slot = k; break; }
    }
    for (k = 0; slot < 0 && k < SRV_HOLD_SLOTS; k++)
    {
        if (host->resv[k].seats <= 0 || (int)(host->resv[k].untilMs - now) <= 0) slot = k;
    }
    if (slot < 0) return;
    host->resv[slot].playerId = guest->playerId;
    host->resv[slot].ip       = guest->addr.sin_addr.s_addr;
    host->resv[slot].seats    = seats;
    host->resv[slot].untilMs  = now + ms;
}

static void SrvRoomUnhold(Client* host, shn_u32 playerId)
{
    int k;
    for (k = 0; k < SRV_HOLD_SLOTS; k++)
    {
        if (host->resv[k].seats > 0 && host->resv[k].playerId == playerId) host->resv[k].seats = 0;
    }
}

static int SrvRoomHasHold(Client* host, const Client* who)
{
    int                k;
    const unsigned int now = SrvMillis();
    for (k = 0; k < SRV_HOLD_SLOTS; k++)
    {
        if (host->resv[k].seats > 0 && (int)(host->resv[k].untilMs - now) > 0 && SrvHoldIsFor(host, k, who)) return 1;
    }
    return 0;
}

/* The guest is in: one seat of their hold is used. A pair's second seat
 * stays, now for Player 2 by address alone. */
static void SrvRoomUseHold(Client* host, const Client* who)
{
    int k;
    for (k = 0; k < SRV_HOLD_SLOTS; k++)
    {
        if (host->resv[k].seats > 0 && SrvHoldIsFor(host, k, who))
        {
            host->resv[k].seats--;
            if (host->resv[k].playerId == who->playerId) host->resv[k].playerId = 0;
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Social: tags, address tokens, lookup, whispers, reports             */
/* ------------------------------------------------------------------ */

/* The address-token key. Kept beside the marker store so a token a player
 * saved in a /block list still means the same address after a restart; a
 * This-PC relay is one evening's room and keeps it in memory only. */
static void SrvTokKeyInit(void)
{
#ifndef SH_MASTER_EMBED
    char        path[600];
    const char* slash = strrchr(g_dbPath, '/');
    FILE*       f;
#if defined(_WIN32)
    const char* bs = strrchr(g_dbPath, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (slash && g_dbPath[0])
        snprintf(path, sizeof(path), "%.*saddrkey.bin", (int)(slash - g_dbPath + 1), g_dbPath);
    else
        snprintf(path, sizeof(path), "addrkey.bin");
    f = fopen(path, "rb");
    if (f)
    {
        size_t got = fread(g_tokKey, 1, sizeof(g_tokKey), f);
        fclose(f);
        if (got == sizeof(g_tokKey)) return;
    }
    SrvRandomBytes(g_tokKey, (int)sizeof(g_tokKey));
    f = fopen(path, "wb");
    if (f)
    {
        fwrite(g_tokKey, 1, sizeof(g_tokKey), f);
        fclose(f);
    }
    else
    {
        SrvLog("could not write %s: block lists will not survive a restart", path);
    }
#else
    SrvRandomBytes(g_tokKey, (int)sizeof(g_tokKey));
#endif
}

static shn_u32 SrvAddrToken(shn_u32 ipNet)
{
    shn_u8  d[4];
    shn_u32 t;
    memcpy(d, &ipNet, 4);
    t = (shn_u32)ShnSipHash(g_tokKey, d, 4);
    return t ? t : 1u;
}

static int SrvIsSplitP2(const Client* c)
{
    return (c->caps & SHNET_CAP_SPLIT_P2) != 0;
}

static shn_u16 SrvNewTag(void)
{
    int tries;
    for (tries = 0; tries < 20000; tries++)
    {
        shn_u32 r;
        shn_u16 t;
        int     i, taken = 0;
        SrvRandomBytes(&r, (int)sizeof(r));
        t = (shn_u16)(SHNET_TAG_MIN + (r % (SHNET_TAG_MAX - SHNET_TAG_MIN + 1)));
        for (i = 0; i < g_clientHigh; i++)
        {
            if (g_clients[i].used && g_clients[i].tag == t) { taken = 1; break; }
        }
        if (!taken) return t;
    }
    return 0; /* 9000 tags and at most SRV_MAX_CLIENTS players: unreachable */
}

static int SrvNameEq(const char* a, const char* b)
{
    for (;; a++, b++)
    {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
}

/* Who shares a name with whom, worked out again only when someone arrived,
 * left or renamed: a busy server asks it for every roster and chat line. */
static void SrvDupRefresh(void)
{
    int i, k;
    if (!g_namesDirty) return;
    g_namesDirty = 0;
    for (i = 0; i < g_clientHigh; i++) g_clients[i].dupName = 0;
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* a = &g_clients[i];
        if (!a->used || a->dupName || SrvIsSplitP2(a)) continue;
        for (k = i + 1; k < g_clientHigh; k++)
        {
            Client* b = &g_clients[k];
            if (b->used && !SrvIsSplitP2(b) && SrvNameEq(a->name, b->name))
            {
                a->dupName = 1;
                b->dupName = 1;
            }
        }
    }
}

static int SrvSplitFor(const Client* c); /* a split-screen Player 2 shares this player's address and name */

static shn_u8 SrvRf(const Client* c)
{
    shn_u8 f = 0;
    SrvDupRefresh();
    if (c->dupName)  f |= SHNET_RF_DUPNAME;
    if (c->room)     f |= SHNET_RF_INROOM;
    if (c->roomHost) f |= SHNET_RF_ROOMHOST;
    if (SrvSplitFor(c)) f |= SHNET_RF_SPLIT;
    return f;
}

static int SrvSplitFor(const Client* c)
{
    int  i;
    char want[SHNET_NAME_MAX + 8];
    if (SrvIsSplitP2(c)) return 0;
    snprintf(want, sizeof(want), "%s (1)", c->name);
    for (i = 0; i < g_clientHigh; i++)
    {
        const Client* o = &g_clients[i];
        if (o->used && SrvIsSplitP2(o) && o->addr.sin_addr.s_addr == c->addr.sin_addr.s_addr &&
            SrvNameEq(o->name, want))
            return 1;
    }
    return 0;
}

/* "name" or "name#1234", case-insensitive; split-screen Player 2 windows are
 * never anyone's answer. */
static int SrvLookup(const char* query, Client** out)
{
    char    name[SHNET_QUERY_MAX];
    int     tag = 0, n = 0, i;
    char*   hash;
    Client* hit = NULL;

    snprintf(name, sizeof(name), "%s", query);
    hash = strrchr(name, '#');
    if (hash && strlen(hash + 1) == 4 && isdigit((unsigned char)hash[1]) && isdigit((unsigned char)hash[2]) &&
        isdigit((unsigned char)hash[3]) && isdigit((unsigned char)hash[4]))
    {
        tag   = atoi(hash + 1);
        *hash = '\0';
    }
    {
        size_t len = strlen(name);
        while (len && name[len - 1] == ' ') name[--len] = '\0';
    }
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* o = &g_clients[i];
        if (!o->used || SrvIsSplitP2(o)) continue;
        if (tag && o->tag != tag) continue;
        if (name[0] && !SrvNameEq(o->name, name)) continue;
        if (!name[0] && !tag) continue;
        hit = o;
        n++;
    }
    *out = (n == 1) ? hit : NULL;
    return n;
}

static void SrvHandleLookup(Client* c, const shn_u8* p, int len)
{
    shn_u8  buf[SHNET_HDR_SIZE + 8 + SHNET_LOOKUP_ENTRY];
    int     off = 0, o = SHNET_HDR_SIZE, n, status;
    shn_u16 req;
    char    query[SHNET_QUERY_MAX];
    Client* t = NULL;

    if (len < 4 + SHNET_QUERY_MAX) return;
    req = ShnGetU16(p, &off);
    (void)ShnGetU16(p, &off);
    ShnGetStr(p, &off, SHNET_QUERY_MAX, query, sizeof(query));
    ShnSanitizeText(query);
    n = SrvLookup(query, &t);
    status = (n == 0) ? SHNET_LOOK_NOTFOUND : (n > 1) ? SHNET_LOOK_AMBIGUOUS : (t == c) ? SHNET_LOOK_SELF : SHNET_LOOK_OK;
    ShnPutU16(buf, &o, req);
    ShnPutU8(buf, &o, (shn_u8)status);
    ShnPutU8(buf, &o, (shn_u8)(n > 255 ? 255 : n));
    {
        Client* h = (t && t->room) ? SrvRoomHost(t->room) : NULL;
        ShnPutU32(buf, &o, t ? t->playerId : 0);
        ShnPutU16(buf, &o, t ? t->tag : 0);
        ShnPutU8(buf, &o, t ? SrvRf(t) : 0);
        ShnPutU8(buf, &o, (shn_u8)((t && t->mapIdx >= 0) ? t->mapIdx : 0xFF));
        ShnPutU32(buf, &o, t ? t->addrTok : 0);
        ShnPutStr(buf, &o, t ? t->name : "", SHNET_NAME_MAX);
        /* A room's code is only handed out when the room is listed: a hidden
         * room is joined by the code its host chose to share. */
        ShnPutU16(buf, &o, (t && t->room && h && !h->roomHidden) ? t->room : 0);
        ShnPutU8(buf, &o, (shn_u8)(t && t->room ? SrvRoomCount(t->room) : 0));
        ShnPutU8(buf, &o, (shn_u8)(h ? h->roomMax : 0));
    }
    SrvSendTo(c, buf, o - SHNET_HDR_SIZE, SHNET_MSG_LOOKUP);
}

/* Private messages: delivered, never logged. The last few between any two
 * players are kept in memory only, and written out only when one of them
 * reports the other. */
#define SRV_PM_RING   2048
#define SRV_PM_GAP_MS 600
#define SRV_REPORT_GAP_MS 60000u
typedef struct
{
    shn_u32 fromId, toId;
    shn_u32 fromIp, toIp;
    char    fromName[SHNET_NAME_MAX], toName[SHNET_NAME_MAX];
    shn_u16 fromTag, toTag;
    long    unixTime;
    char    text[SHNET_CHAT_MAX];
} PmRec;
static PmRec* g_pm;
static int    g_pmHead, g_pmCount;

static void SrvPmKeep(const Client* a, const Client* b, const char* text)
{
    PmRec* r;
    if (!g_pm)
    {
        g_pm = (PmRec*)calloc(SRV_PM_RING, sizeof(PmRec));
        if (!g_pm) return;
    }
    r = &g_pm[g_pmHead];
    g_pmHead = (g_pmHead + 1) % SRV_PM_RING;
    if (g_pmCount < SRV_PM_RING) g_pmCount++;
    r->fromId = a->playerId; r->toId = b->playerId;
    r->fromIp = a->addr.sin_addr.s_addr; r->toIp = b->addr.sin_addr.s_addr;
    memcpy(r->fromName, a->name, SHNET_NAME_MAX);
    memcpy(r->toName, b->name, SHNET_NAME_MAX);
    r->fromTag = a->tag; r->toTag = b->tag;
    r->unixTime = (long)time(NULL);
    snprintf(r->text, sizeof(r->text), "%s", text);
}

static void SrvSendWhisper(Client* to, const Client* other, int dir, const char* text)
{
    shn_u8 buf[SHNET_HDR_SIZE + 12 + SHNET_NAME_MAX + SHNET_CHAT_MAX];
    int    o = SHNET_HDR_SIZE;
    ShnPutU32(buf, &o, other ? other->playerId : 0);
    ShnPutU16(buf, &o, other ? other->tag : 0);
    ShnPutU8(buf, &o, (shn_u8)dir);
    ShnPutU8(buf, &o, other ? SrvRf(other) : 0);
    ShnPutU32(buf, &o, other ? other->addrTok : 0);
    ShnPutStr(buf, &o, other ? other->name : "", SHNET_NAME_MAX);
    ShnPutStr(buf, &o, text, SHNET_CHAT_MAX);
    SrvSendTo(to, buf, o - SHNET_HDR_SIZE, SHNET_MSG_WHISPER);
}

static void SrvHandleWhisper(Client* c, const shn_u8* p, int len)
{
    int          off = 0, i;
    shn_u32      to;
    char         text[SHNET_CHAT_MAX];
    Client*      t = NULL;
    unsigned int now = SrvMillis();

    if (len < 4 + SHNET_CHAT_MAX) return;
    to = ShnGetU32(p, &off);
    ShnGetStr(p, &off, SHNET_CHAT_MAX, text, sizeof(text));
    SrvSanitizeChat(text, SHNET_CHAT_MAX);
    if (!text[0] || to == c->playerId) return;
    /* A long message arrives as up to three pieces at once; past that, one
     * line per SRV_PM_GAP_MS. */
    if (now - c->pmMs < SRV_PM_GAP_MS)
    {
        if (++c->pmBurst > SHNET_CHAT_BURST) return;
    }
    else
    {
        c->pmBurst = 1;
    }
    c->pmMs = now;
    ShNetChat_Censor(text);
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && g_clients[i].playerId == to) { t = &g_clients[i]; break; }
    }
    if (!t || SrvIsSplitP2(t))
    {
        SrvSendWhisper(c, NULL, SHNET_PM_GONE, text);
        return;
    }
    SrvPmKeep(c, t, text);
    SrvSendWhisper(t, c, SHNET_PM_IN, text);
    SrvSendWhisper(c, t, SHNET_PM_OUT, text);
}

static void SrvHandleReport(Client* c, const shn_u8* p, int len)
{
    int          off = 0, i, n = 0;
    shn_u32      who;
    char         reason[SHNET_REPORT_MAX];
    Client*      t = NULL;
    char         ca[64], ta[64];
    unsigned int now = SrvMillis();

    if (len < 4 + SHNET_REPORT_MAX) return;
    who = ShnGetU32(p, &off);
    ShnGetStr(p, &off, SHNET_REPORT_MAX, reason, sizeof(reason));
    SrvSanitizeChat(reason, SHNET_REPORT_MAX);
    if (c->reported && now - c->reportMs < SRV_REPORT_GAP_MS)
    {
        SrvSendEvent(c, SHNET_EV_SERVER, 0, "You sent a report a moment ago; wait a minute before the next");
        return;
    }
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && g_clients[i].playerId == who) { t = &g_clients[i]; break; }
    }
    if (!t || t == c)
    {
        SrvSendEvent(c, SHNET_EV_SERVER, 0, "That player is no longer here");
        return;
    }
    c->reportMs = now;
    c->reported = 1;
    SrvAddrStr(&c->addr, ca, (int)sizeof(ca));
    SrvAddrStr(&t->addr, ta, (int)sizeof(ta));
    SrvLog("[USER REPORT] %s#%04u (id %u, %s) reported %s#%04u (id %u, %s): %s", c->name, (unsigned)c->tag,
           c->playerId, ca, t->name, (unsigned)t->tag, t->playerId, ta, reason[0] ? reason : "(no reason given)");
    for (i = 0; g_pm && i < g_pmCount; i++)
    {
        const PmRec* r = &g_pm[(g_pmHead - g_pmCount + i + SRV_PM_RING) % SRV_PM_RING];
        char         when[32];
        time_t       tt = (time_t)r->unixTime;
        struct tm*   tm;
        if (!((r->fromId == c->playerId && r->toId == t->playerId) ||
              (r->fromId == t->playerId && r->toId == c->playerId)))
            continue;
        tm = localtime(&tt);
        if (tm) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", tm);
        else    snprintf(when, sizeof(when), "%ld", r->unixTime);
        SrvLog("[USER REPORT]   %s %s#%04u -> %s#%04u: %s", when, r->fromName, (unsigned)r->fromTag, r->toName,
               (unsigned)r->toTag, r->text);
        n++;
    }
    SrvLog("[USER REPORT]   (%d private message%s between them)", n, n == 1 ? "" : "s");
    SrvSendEvent(c, SHNET_EV_SERVER, 0, "Report sent to the server admin. Thank you");
}

/* The room host's /block list, so the server refuses those addresses at the
 * door with the same words any other refusal gets. */
static void SrvHandleRoomBlocks(Client* c, const shn_u8* p, int len)
{
    int off = 0, n, i;
    if (len < 1) return;
    n = (int)ShnGetU8(p, &off);
    if (n > (int)(sizeof(c->blockTok) / sizeof(c->blockTok[0]))) n = (int)(sizeof(c->blockTok) / sizeof(c->blockTok[0]));
    if (1 + n * 4 > len) n = (len - 1) / 4;
    for (i = 0; i < n; i++) c->blockTok[i] = ShnGetU32(p, &off);
    c->blockN = n;
}

/* ROOM_JOINED (to the one who just joined, yourId prefixed) or ROOM_ROSTER
 * (to the rest). hostId 0 means the room has ended. */
static void SrvSendRoomRoster(Client* c, int joined)
{
    shn_u8  buf[SHNET_MTU];
    int     off = SHNET_HDR_SIZE, cntOff, i, n = 0;
    Client* host   = SrvRoomHost(c->room);
    shn_u32 hostId = host ? host->playerId : 0;

    if (joined) ShnPutU32(buf, &off, c->playerId);
    ShnPutU16(buf, &off, c->room);
    ShnPutU32(buf, &off, hostId);
    cntOff = off; ShnPutU8(buf, &off, 0);
    /* room 0 is "not in a room", which every un-roomed player shares; listing
     * it would hand a kicked member the names of strangers server-wide. */
    for (i = 0; c->room && i < g_clientHigh; i++)
    {
        Client* m = &g_clients[i];
        if (!m->used || m->room != c->room) continue;
        if (off + 4 + SHNET_NAME_MAX + 1 + 8 > (int)sizeof(buf)) break;
        ShnPutU32(buf, &off, m->playerId);
        ShnPutStr(buf, &off, m->name, SHNET_NAME_MAX);
        ShnPutU8(buf, &off, (shn_u8)(m->roomHost ? 1 : 0));
        /* A social client reads each member's tag and address token (the
         * entry size tells it). */
        if (c->caps & SHNET_CAP_SOCIAL)
        {
            ShnPutU16(buf, &off, m->tag);
            ShnPutU16(buf, &off, 0);
            ShnPutU32(buf, &off, m->addrTok);
        }
        n++;
    }
    buf[cntOff] = (shn_u8)n;
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE,
              joined ? SHNET_MSG_ROOM_JOINED : SHNET_MSG_ROOM_ROSTER);
}

static void SrvBroadcastRoomRoster(shn_u16 room, Client* except)
{
    int i;
    for (i = 0; i < g_clientHigh; i++)
        if (g_clients[i].used && g_clients[i].room == room && &g_clients[i] != except)
            SrvSendRoomRoster(&g_clients[i], 0);
}

static void SrvSendRoomReject(Client* c, int reason, const char* text)
{
    shn_u8 buf[SHNET_HDR_SIZE + 1 + SHNET_REJECT_MAX];
    int    off = SHNET_HDR_SIZE;
    ShnPutU8(buf, &off, (shn_u8)reason);
    ShnPutStr(buf, &off, text ? text : "", SHNET_REJECT_MAX);
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_ROOM_REJECT);
}

static shn_u16 SrvNewRoomCode(void)
{
    int tries;
    for (tries = 0; tries < 10000; tries++)
    {
        shn_u32 r;
        shn_u16 code;
        SrvRandomBytes(&r, (int)sizeof(r));
        code = (shn_u16)(1000 + (r % 9000)); /* shareable 4-digit */
        if (SrvRoomCount(code) == 0) return code;
    }
    return 0;
}

/* Leave the current room. On the host leaving, the room ends: every member is
 * cleared and told (roster with host 0). */
static void SrvRoomLeave(Client* c, int notify)
{
    shn_u16 room    = c->room;
    int     wasHost = c->roomHost;
    if (!room) return;
    c->room = 0; c->roomHost = 0; c->roomMax = 0; c->roomHidden = 0;
    if (wasHost) memset(c->resv, 0, sizeof(c->resv));
    if (!notify) return;
    if (wasHost)
    {
        int i;
        for (i = 0; i < g_clientHigh; i++)
        {
            Client* m = &g_clients[i];
            if (m->used && m->room == room)
            {
                m->room = 0; m->roomHost = 0; m->roomMax = 0; m->roomHidden = 0;
                SrvSendRoomRoster(m, 0);
            }
        }
        SrvFeed("- room %u closed", room);
    }
    else
    {
        SrvBroadcastRoomRoster(room, NULL);
    }
}

static void SrvHandleRoomCreate(Client* c, const shn_u8* p, int len)
{
    int     off    = 0;
    int     maxP   = (len >= 1) ? (int)ShnGetU8(p, &off) : 4;
    int     hidden = (len >= 2) ? (int)ShnGetU8(p, &off) : 0;
    shn_u16 code;
    if (maxP < 2) maxP = 2;
    if (maxP > SRV_ROOM_MAX_PLAYERS) maxP = SRV_ROOM_MAX_PLAYERS;
    SrvRoomLeave(c, 1);
    code = SrvNewRoomCode();
    if (!code) { SrvSendRoomReject(c, 1, "server is out of room codes"); return; }
    c->room = code; c->roomHost = 1; c->roomMax = maxP; c->roomHidden = hidden ? 1 : 0;
    SrvFeed("+ room %u opened by %s (id %u, max %d%s)", code, c->name, c->playerId, maxP,
           c->roomHidden ? ", hidden" : "");
    SrvSendRoomRoster(c, 1);
}

static void SrvRoomJoinFailed(Client* c, unsigned int now)
{
    if (++c->joinFails >= SRV_JOIN_FAILS_MAX)
    {
        c->joinBlocked      = 1;
        c->joinBlockUntilMs = now + SRV_JOIN_BLOCK_MS;
        SrvLog("  %s (id %u) missed %d room joins; ignoring joins for %d s",
               c->name, c->playerId, c->joinFails, SRV_JOIN_BLOCK_MS / 1000);
    }
}

static int SrvSameBuild(const Client* a, const Client* b)
{
    return strncmp(a->build, b->build, SHNET_BUILD_MAX) == 0;
}

static void SrvHandleRoomJoin(Client* c, const shn_u8* p, int len)
{
    int     off  = 0;
    shn_u16 code = (len >= 2) ? (shn_u16)ShnGetU16(p, &off) : 0;
    Client* host;
    unsigned int now = SrvMillis();

    /* 9000 codes fall to a patient guesser; past a run of misses this client
     * goes quiet for a minute, which puts a sweep at hours, not seconds. */
    if (c->joinBlocked)
    {
        if ((int)(now - c->joinBlockUntilMs) < 0)
        {
            return;
        }
        c->joinBlocked = 0;
        c->joinFails   = 0;
    }
    /* Code 0 means "whatever room is open here" -- the Join-by-IP path, which
     * reaches a host directly and need not know a code. Take the first open
     * one the host chose to list; a hidden room is joined by its code only. */
    if (code == 0)
    {
        int i, otherBuild = 0;
        for (i = 0; i < g_clientHigh; i++)
        {
            Client* h = &g_clients[i];
            if (h->used && h->roomHost && !h->roomHidden && SrvRoomCount(h->room) < h->roomMax)
            {
                if (!SrvSameBuild(h, c)) { otherBuild = 1; continue; }
                code = h->room;
                break;
            }
        }
        if (code == 0 && otherBuild)
        {
            SrvSendRoomReject(c, 5, "The host is on a different game build. Update both games to the newest build.");
            return;
        }
        if (code == 0) { SrvRoomJoinFailed(c, now); SrvSendRoomReject(c, 2, "no open room here"); return; }
    }
    host = SrvRoomHost(code);
    if (!host)                               { SrvRoomJoinFailed(c, now); SrvSendRoomReject(c, 2, "no such room"); return; }
    {
        int k;
        for (k = 0; k < host->kickedN; k++)
        {
            if (host->kickedIp[k].s_addr == c->addr.sin_addr.s_addr)
            {
                SrvSendRoomReject(c, 4, "removed by the host");
                return;
            }
        }
    }
    {
        int k;
        for (k = 0; k < host->blockN; k++)
        {
            if (host->blockTok[k] == c->addrTok)
            {
                SrvSendRoomReject(c, 4, "Unable to join this room.");
                return;
            }
        }
    }
    /* Seats held for invited players count as taken, except for the player
     * they are held for. */
    if (SrvRoomCount(code) >= host->roomMax ||
        (!SrvRoomHasHold(host, c) && SrvRoomCount(code) + SrvRoomHeld(host, now, c) >= host->roomMax))
    {
        SrvRoomJoinFailed(c, now);
        SrvSendRoomReject(c, 3, "room is full");
        return;
    }
    if (!SrvSameBuild(host, c))
    {
        SrvLog("  %s (id %u, build %s) refused room %u: host is on build %s",
               c->name, c->playerId, c->build, code, host->build);
        SrvSendRoomReject(c, 5, "The host is on a different game build. Update both games to the newest build.");
        return;
    }
    SrvRoomLeave(c, 1);
    SrvRoomUseHold(host, c);
    c->room = code; c->roomHost = 0; c->roomMax = host->roomMax;
    SrvFeed("  %s (id %u) joined room %u", c->name, c->playerId, code);
    SrvSendRoomRoster(c, 1);
    SrvBroadcastRoomRoster(code, c);
}

/* The room host removes a member: out of the room on the server's word, so a
 * modified client cannot stay by ignoring the host's S_KICK, and its address
 * is refused on this room until the host closes it. */
static void SrvHandleRoomKick(Client* c, const shn_u8* p, int len)
{
    int     off = 0, i;
    shn_u32 who;
    if (!c->room || !c->roomHost || len < 4) return;
    who = ShnGetU32(p, &off);
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* m = &g_clients[i];
        if (!m->used || m == c || m->room != c->room || m->playerId != who) continue;
        if (c->kickedN < (int)(sizeof(c->kickedIp) / sizeof(c->kickedIp[0])))
        {
            c->kickedIp[c->kickedN++] = m->addr.sin_addr;
        }
        SrvLog("  %s removed %s (id %u) from room %u", c->name, m->name, m->playerId, c->room);
        SrvRoomLeave(m, 1);
        SrvSendRoomReject(m, 4, "removed by the host");
        break;
    }
}

/* One page of SRV_ROOMS_PER_PAGE listed rooms. The request may carry a page
 * number (u8; older clients send none, which is page 0); after the entries the
 * reply says which page this was and whether another follows, so a client can
 * walk the whole list in as many datagrams as it takes. */
#define SRV_ROOMS_PER_PAGE 40
static void SrvHandleRoomList(Client* c, const shn_u8* p, int len)
{
    shn_u8 buf[SHNET_MTU];
    int    off = SHNET_HDR_SIZE, cntOff, i, n = 0, skip, more = 0;
    int    page = (len >= 1) ? (int)p[0] : 0;
    skip   = page * SRV_ROOMS_PER_PAGE;
    cntOff = off; ShnPutU8(buf, &off, 0);
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* h = &g_clients[i];
        if (!h->used || !h->roomHost || h->roomHidden) continue;
        if (skip > 0) { skip--; continue; }
        if (n >= SRV_ROOMS_PER_PAGE || off + 2 + 1 + 1 + SHNET_NAME_MAX + 1 + 6 + 2 > (int)sizeof(buf))
        {
            more = 1;
            break;
        }
        ShnPutU16(buf, &off, h->room);
        ShnPutU8(buf, &off, (shn_u8)SrvRoomCount(h->room));
        ShnPutU8(buf, &off, (shn_u8)h->roomMax);
        ShnPutStr(buf, &off, h->name, SHNET_NAME_MAX);
        /* The host's map (from its living-world state), so the browser can say
         * where the game is; 0xFF when the host has not reported one. */
        ShnPutU8(buf, &off, (shn_u8)((h->mapIdx < 0) ? 0xFF : h->mapIdx));
        /* Social clients: the host's tag and ping, and the seats held for
         * invited players. A reader works the entry size out from the
         * datagram, so an older one is simply not given these. */
        if (c->caps & SHNET_CAP_SOCIAL)
        {
            ShnPutU16(buf, &off, h->tag);
            ShnPutU16(buf, &off, (shn_u16)(h->pingMs > 9999 ? 9999 : h->pingMs));
            ShnPutU8(buf, &off, (shn_u8)SrvRoomHeld(h, SrvMillis(), NULL));
            ShnPutU8(buf, &off, 0);
        }
        n++;
    }
    buf[cntOff] = (shn_u8)n;
    ShnPutU8(buf, &off, (shn_u8)page);
    ShnPutU8(buf, &off, (shn_u8)more);
    SrvSendTo(c, buf, off - SHNET_HDR_SIZE, SHNET_MSG_ROOM_LIST);
}

/* ------------------------------------------------------------------ */
/* The game modes' leaderboard                                          */
/* ------------------------------------------------------------------ */

/* Kept beside the marker store (<store>.scores), best first. Every field of a
 * score is the sender's word: the server refuses what the mode cannot award,
 * takes one score a minute from a client and one copy of a run from an
 * address, and names the entry by the name it knows the sender by. The file
 * is plain text so whoever runs the server can prune it by hand. */
#define SRV_SCORES_MAX     4000
#define SRV_SCORE_GAP_MS   60000u
#define SRV_SCORE_WEEK_SEC (7 * 24 * 3600)

typedef struct
{
    char    name[SHNET_NAME_MAX];
    shn_s32 score, team;
    shn_u32 seed, seconds, cfg, unixTime, tok;
    shn_u16 kills, items, areas, flags;
    shn_u8  mode, players;
} Score;

static Score g_scores[SRV_SCORES_MAX];
static int   g_scoreCount;
static int   g_scoresDirty;

static void SrvSaveScores(void)
{
    char  path[560], tmp[568];
    FILE* f;
    int   i;

    if (!g_dbPath[0] || !g_scoresDirty)
    {
        return;
    }
    snprintf(path, sizeof(path), "%s.scores", g_dbPath);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
    {
        SrvLog("could not write %s", tmp);
        return;
    }
    fprintf(f, "# sh_master scores v1\n");
    fprintf(f, "# mode score team seed seconds kills items areas players flags settings time voter name\n");
    for (i = 0; i < g_scoreCount; i++)
    {
        const Score* s = &g_scores[i];
        fprintf(f, "%u %d %d %u %u %u %u %u %u %u %08x %u %08x %s\n", (unsigned)s->mode, (int)s->score, (int)s->team,
                (unsigned)s->seed, (unsigned)s->seconds, (unsigned)s->kills, (unsigned)s->items, (unsigned)s->areas,
                (unsigned)s->players, (unsigned)s->flags, (unsigned)s->cfg, (unsigned)s->unixTime, (unsigned)s->tok,
                s->name);
    }
    fclose(f);
    remove(path);
    if (rename(tmp, path) != 0)
    {
        SrvLog("could not replace %s", path);
        return;
    }
    g_scoresDirty = 0;
}

/* Put a score in its place, best first (an equal score goes after the ones
 * already there). Returns its index, or -1 when the board is full of better. */
static int SrvScoreInsert(const Score* s)
{
    int at = g_scoreCount, i;
    while (at > 0 && g_scores[at - 1].score < s->score) at--;
    if (at >= SRV_SCORES_MAX)
    {
        return -1;
    }
    if (g_scoreCount < SRV_SCORES_MAX) g_scoreCount++;
    for (i = g_scoreCount - 1; i > at; i--) g_scores[i] = g_scores[i - 1];
    g_scores[at] = *s;
    return at;
}

static int SrvScoreSane(const Score* s)
{
    const long most = (long)s->kills * SHNET_SCORE_PER_KILL + (long)s->items * SHNET_SCORE_PER_ITEM;
    return s->mode == SHNET_MODE_RANDOMIZER && s->players >= 1 && s->players <= 8 && s->score >= 0 &&
           (long)s->score <= most && s->team >= s->score && s->seed != 0 && s->seconds >= 30 &&
           s->seconds < 24u * 3600u && s->kills <= 5000 && s->items <= 5000;
}

static void SrvLoadScores(void)
{
    char  path[560];
    char  line[256];
    FILE* f;

    g_scoreCount = 0;
    if (!g_dbPath[0])
    {
        return;
    }
    snprintf(path, sizeof(path), "%s.scores", g_dbPath);
    f = fopen(path, "r");
    if (!f)
    {
        return;
    }
    while (fgets(line, sizeof(line), f))
    {
        Score        s;
        unsigned int mode, seed, seconds, kills, items, areas, players, flags, cfg, t, tok;
        int          score, team, used = 0;
        if (line[0] == '#' ||
            sscanf(line, "%u %d %d %u %u %u %u %u %u %u %x %u %x %n", &mode, &score, &team, &seed, &seconds, &kills,
                   &items, &areas, &players, &flags, &cfg, &t, &tok, &used) < 13 || used <= 0)
        {
            continue;
        }
        memset(&s, 0, sizeof(s));
        s.mode = (shn_u8)mode; s.score = score; s.team = team; s.seed = seed; s.seconds = seconds;
        s.kills = (shn_u16)kills; s.items = (shn_u16)items; s.areas = (shn_u16)areas; s.players = (shn_u8)players;
        s.flags = (shn_u16)flags; s.cfg = cfg; s.unixTime = t; s.tok = tok;
        snprintf(s.name, sizeof(s.name), "%s", line + used);
        s.name[strcspn(s.name, "\r\n")] = '\0';
        SrvSanitize(s.name, (int)sizeof(s.name));
        if (!s.name[0] || !SrvScoreSane(&s))
        {
            continue;
        }
        SrvScoreInsert(&s);
    }
    fclose(f);
    if (g_scoreCount > 0) SrvLog("%d score(s) loaded from %s", g_scoreCount, path);
}

static void SrvHandleScoreSubmit(Client* c, const shn_u8* p, int len)
{
    shn_u8   buf[SHNET_HDR_SIZE + 16];
    int      off = 0, o = SHNET_HDR_SIZE, at = -1, i;
    Score    s;
    shn_u16  req;
    const unsigned int now = SrvMillis();

    if (len < SHNET_SCORE_SUBMIT_LEN)
    {
        return;
    }
    memset(&s, 0, sizeof(s));
    req       = ShnGetU16(p, &off);
    s.mode    = ShnGetU8(p, &off);
    s.players = ShnGetU8(p, &off);
    s.seed    = ShnGetU32(p, &off);
    s.score   = ShnGetS32(p, &off);
    s.team    = ShnGetS32(p, &off);
    s.seconds = ShnGetU32(p, &off);
    s.kills   = ShnGetU16(p, &off);
    s.items   = ShnGetU16(p, &off);
    s.areas   = ShnGetU16(p, &off);
    s.flags   = ShnGetU16(p, &off);
    s.cfg     = ShnGetU32(p, &off);
    s.unixTime = (shn_u32)time(NULL);
    s.tok     = c->addrTok;
    snprintf(s.name, sizeof(s.name), "%s", c->name);

    if (SrvScoreSane(&s) && (c->scoreMs == 0 || now - c->scoreMs >= SRV_SCORE_GAP_MS))
    {
        /* One copy of a run from an address: a resend is answered with the
         * place the first one took. */
        for (i = 0; i < g_scoreCount; i++)
        {
            if (g_scores[i].tok == s.tok && g_scores[i].seed == s.seed && g_scores[i].score == s.score &&
                g_scores[i].seconds == s.seconds)
            {
                at = i;
                break;
            }
        }
        if (at < 0)
        {
            at = SrvScoreInsert(&s);
            if (at >= 0)
            {
                c->scoreMs    = now ? now : 1u;
                g_scoresDirty = 1;
                g_dbDirty     = 1; /* the save tick looks at this one */
                SrvFeed("* %s scored %d in the randomizer (seed %u, %u player(s), %u:%02u): place %d of %d", s.name,
                        (int)s.score, (unsigned)s.seed, (unsigned)s.players, (unsigned)(s.seconds / 60u),
                        (unsigned)(s.seconds % 60u), at + 1, g_scoreCount);
            }
        }
    }
    ShnPutU16(buf, &o, req);
    ShnPutU8(buf, &o, (shn_u8)(at >= 0));
    ShnPutU8(buf, &o, 0);
    ShnPutU32(buf, &o, (shn_u32)(at >= 0 ? at + 1 : 0));
    ShnPutU32(buf, &o, (shn_u32)g_scoreCount);
    SrvSendTo(c, buf, o - SHNET_HDR_SIZE, SHNET_MSG_SCORE_ACK);
}

static void SrvHandleScoreList(Client* c, const shn_u8* p, int len)
{
    shn_u8        buf[SHNET_MTU];
    int           off = 0, o = SHNET_HDR_SIZE, i, n = 0, skip, more = 0, cntOff, moreOff, totOff, total = 0;
    shn_u16       req;
    int           board, page;
    const shn_u32 since = (shn_u32)time(NULL) - (shn_u32)SRV_SCORE_WEEK_SEC;

    if (len < 4)
    {
        return;
    }
    req   = ShnGetU16(p, &off);
    board = ShnGetU8(p, &off);
    page  = ShnGetU8(p, &off);
    skip  = page * SHNET_SCORES_PER_PAGE;
    ShnPutU16(buf, &o, req);
    ShnPutU8(buf, &o, (shn_u8)board);
    ShnPutU8(buf, &o, (shn_u8)page);
    moreOff = o; ShnPutU8(buf, &o, 0);
    cntOff  = o; ShnPutU8(buf, &o, 0);
    totOff  = o; ShnPutU32(buf, &o, 0);
    for (i = 0; i < g_scoreCount; i++)
    {
        const Score* s = &g_scores[i];
        if (board == SHNET_BOARD_WEEK && s->unixTime < since) continue;
        total++;
        if (skip > 0) { skip--; continue; }
        if (n >= SHNET_SCORES_PER_PAGE)
        {
            more = 1;
            continue; /* the total still counts the rest */
        }
        ShnPutStr(buf, &o, s->name, SHNET_NAME_MAX);
        ShnPutS32(buf, &o, s->score);
        ShnPutS32(buf, &o, s->team);
        ShnPutU32(buf, &o, s->seed);
        ShnPutU32(buf, &o, s->seconds);
        ShnPutU8(buf, &o, s->players);
        ShnPutU8(buf, &o, 0);
        ShnPutU16(buf, &o, 0);
        ShnPutU32(buf, &o, s->unixTime);
        n++;
    }
    buf[moreOff] = (shn_u8)more;
    buf[cntOff]  = (shn_u8)n;
    ShnPutU32(buf, &totOff, (shn_u32)total);
    SrvSendTo(c, buf, o - SHNET_HDR_SIZE, SHNET_MSG_SCORE_LIST);
}

/* A living-world invite: forwarded to the named player with the sender's id
 * and name on it. The clients hold the conversation (expiry, cooldowns); the
 * server only needs the target to exist, and tells the sender when it does
 * not. Rate limited like everything else through the per-client budget. */
static void SrvHandleInvite(Client* c, const shn_u8* p, int len)
{
    shn_u8  buf[SHNET_HDR_SIZE + 8 + SHNET_NAME_MAX];
    int     off = 0, o = SHNET_HDR_SIZE, i;
    shn_u32 to;
    int     action, seatsWanted;
    shn_u16 code;
    Client* t = NULL;

    if (len < 8) return;
    to     = ShnGetU32(p, &off);
    action = (int)ShnGetU8(p, &off);
    seatsWanted = (int)ShnGetU8(p, &off);
    code   = ShnGetU16(p, &off);
    if (action < SHNET_INV_INVITE || action > SHNET_INV_SAVING || action == SHNET_INV_GONE || to == c->playerId ||
        SrvIsSplitP2(c))
        return;
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && g_clients[i].playerId == to) { t = &g_clients[i]; break; }
    }
    if (t == NULL || SrvIsSplitP2(t))
    {
        ShnPutU32(buf, &o, to);
        ShnPutU8(buf, &o, SHNET_INV_GONE);
        ShnPutU8(buf, &o, 0);
        ShnPutU16(buf, &o, 0);
        ShnPutStr(buf, &o, "", SHNET_NAME_MAX);
        SrvSendTo(c, buf, o - SHNET_HDR_SIZE, SHNET_MSG_INVITE);
        return;
    }
    /* A yes holds the seats it needs in the inviter's room, so two players
     * saying yes to the last seat cannot both get in: the one who is too late
     * hears so at once, and so does the inviter. */
    if (action == SHNET_INV_ACCEPT || action == SHNET_INV_SAVING || action == SHNET_INV_JOIN)
    {
        Client*            host  = (action == SHNET_INV_JOIN) ? c : t;
        Client*            guest = (action == SHNET_INV_JOIN) ? t : c;
        const unsigned int now   = SrvMillis();
        if (host->roomHost && host->room && guest->room != host->room)
        {
            int seats = (seatsWanted == 2) ? 2 : 1;
            int k;
            if (action == SHNET_INV_JOIN)
            {
                /* After a yes: keep the hold the yes made, or make one. */
                seats = 1;
                for (k = 0; k < SRV_HOLD_SLOTS; k++)
                {
                    if (host->resv[k].seats > 0 && host->resv[k].playerId == guest->playerId) seats = host->resv[k].seats;
                }
            }
            if (SrvRoomCount(host->room) + SrvRoomHeld(host, now, guest) + seats > host->roomMax)
            {
                int side;
                SrvRoomUnhold(host, guest->playerId);
                for (side = 0; side < 2; side++)
                {
                    Client* to2   = side ? host : guest;
                    Client* from2 = side ? guest : host;
                    o = SHNET_HDR_SIZE;
                    ShnPutU32(buf, &o, from2->playerId);
                    ShnPutU8(buf, &o, SHNET_INV_FULL);
                    ShnPutU8(buf, &o, (shn_u8)seats);
                    ShnPutU16(buf, &o, 0);
                    ShnPutStr(buf, &o, from2->name, SHNET_NAME_MAX);
                    SrvSendTo(to2, buf, o - SHNET_HDR_SIZE, SHNET_MSG_INVITE);
                }
                SrvFeed("  invite %s -> %s: room %u is full", host->name, guest->name, host->room);
                return;
            }
            SrvRoomHold(host, guest, seats, action == SHNET_INV_SAVING ? SRV_HOLD_SAVING_MS : SRV_HOLD_ACCEPT_MS);
        }
    }
    else if (action == SHNET_INV_CANCEL || action == SHNET_INV_DECLINE)
    {
        if (c->roomHost) SrvRoomUnhold(c, t->playerId);
        if (t->roomHost) SrvRoomUnhold(t, c->playerId);
    }
    o = SHNET_HDR_SIZE;
    ShnPutU32(buf, &o, c->playerId);
    ShnPutU8(buf, &o, (shn_u8)action);
    ShnPutU8(buf, &o, (shn_u8)seatsWanted); /* seats on a yes; where the host is on a JOIN */
    ShnPutU16(buf, &o, code);
    ShnPutStr(buf, &o, c->name, SHNET_NAME_MAX);
    SrvSendTo(t, buf, o - SHNET_HDR_SIZE, SHNET_MSG_INVITE);
    if (g_verbose || action == SHNET_INV_INVITE || action == SHNET_INV_JOIN)
    {
        SrvFeed("  invite %s -> %s: action %d%s", c->name, t->name, action,
               action == SHNET_INV_JOIN ? " (room code sent)" : "");
    }
}

/* Forward a member's co-op packet to the rest of its room (target 0) or to one
 * member (target == their id). The payload is an S_* message relayed byte for
 * byte; the server checks only its framing and who may send it, so that what
 * arrives at a peer is at least a well-formed co-op packet. */
static void SrvHandleCoopRelay(Client* c, const shn_u8* p, int len)
{
    int           off = 0, innerLen, i;
    shn_u32       target;
    const shn_u8* inner;
    shn_u8        iType;
    shn_u16       iPay;
    shn_u32       iSess;
    if (!c->room || len < 4) return;
    target   = ShnGetU32(p, &off);
    inner    = p + off;
    innerLen = len - off;
    if (innerLen <= 0 || innerLen > SHNET_MTU - SHNET_HDR_SIZE - 4) return;
    if (!ShnParseHeader(inner, innerLen, &iType, &iPay, &iSess)) return;
    if (iType < SHNET_MSG_S_FIRST || iType > SHNET_MSG_S_LAST) return;
    if (SHNET_HDR_SIZE + (int)iPay != innerLen) return;
    /* S_WORLD boots every guest into a map, S_KICK removes one; only the host
     * may say either. */
    if (SHNET_S_HOST_ONLY(iType) && !c->roomHost) return;
    for (i = 0; i < g_clientHigh; i++)
    {
        Client* m = &g_clients[i];
        shn_u8  buf[SHNET_MTU];
        int     o = SHNET_HDR_SIZE;
        if (!m->used || m->room != c->room || m == c) continue;
        if (target != 0 && m->playerId != target) continue;
        ShnPutU32(buf, &o, c->playerId);
        memcpy(buf + o, inner, (size_t)innerLen); o += innerLen;
        SrvSendTo(m, buf, o - SHNET_HDR_SIZE, SHNET_MSG_COOP_RELAY);
    }
}

#ifndef SH_MASTER_EMBED
static void SrvHandleAdmin(Client* c, const shn_u8* p, int len);
#endif

static void SrvDispatch(const struct sockaddr_in* from, const shn_u8* buf, int n)
{
    shn_u8       type;
    shn_u16      payLen;
    shn_u32      session;
    const shn_u8* pay;
    Client*      c;
    unsigned int now = SrvMillis();

    g_statIn++;
    if (!ShnParseHeader(buf, n, &type, &payLen, &session))
    {
        SrvNoise(from, 1);
        return;
    }
    pay = buf + SHNET_HDR_SIZE;

    if (type == SHNET_MSG_HELLO)
    {
        SrvHandleHello(from, pay, (int)payLen);
        return;
    }

    /* Every other message needs a live session, and it has to have come from
     * the address that session was established on: a session id alone would
     * let anyone who saw one impersonate that player. */
    c = SrvFindBySession(session);
    if (!c || !SrvAddrEqual(&c->addr, from))
    {
        SrvNoise(from, 0);
        return;
    }

    if (now - c->rateWindowMs >= 1000u)
    {
        c->rateWindowMs = now;
        c->rateCount    = 0;
        c->relayCount   = 0;
    }
    if (type == SHNET_MSG_COOP_RELAY ? ++c->relayCount > SRV_RELAY_PER_SEC : ++c->rateCount > SRV_RATE_PER_SEC)
    {
        g_statRateDrop++;
        c->rateDropped++;
        if (now - c->rateLogMs >= 60000u)
        {
            char a[64];
            SrvAddrStr(&c->addr, a, (int)sizeof(a));
            SrvLog("! %s (id %u, %s) is sending faster than the limit (%d a second, co-op relay %d): "
                   "%d dropped since the last note", c->name, c->playerId, a, SRV_RATE_PER_SEC,
                   SRV_RELAY_PER_SEC, c->rateDropped);
            c->rateLogMs   = now ? now : 1u;
            c->rateDropped = 0;
        }
        return;
    }

    if (now - c->lastRxMs >= SRV_LAG_NOTE_MS && now - c->lagLogMs >= 60000u)
    {
        SrvLog("~ nothing from %s (id %u) for %.1f s: lag, packet loss or a stalled game", c->name,
               c->playerId, (double)(now - c->lastRxMs) / 1000.0);
        c->lagLogMs = now ? now : 1u;
    }
    c->lastRxMs = now;

#ifdef SH_MASTER_EMBED
    /* A This-PC co-op host is a relay for one room of friends, not a living
     * world: chat and the marker store have no business on it. */
    if (type == SHNET_MSG_CHAT_SAY || type == SHNET_MSG_MEMO_PLACE ||
        type == SHNET_MSG_MEMO_QUERY || type == SHNET_MSG_MEMO_RATE ||
        type == SHNET_MSG_WHISPER || type == SHNET_MSG_REPORT ||
        type == SHNET_MSG_SCORE_SUBMIT || type == SHNET_MSG_SCORE_LIST_REQ)
    {
        return;
    }
#endif

    switch (type)
    {
    case SHNET_MSG_STATE:      SrvHandleState(c, pay, (int)payLen);      break;
    case SHNET_MSG_PING:       SrvHandlePing(c, pay, (int)payLen);       break;
    case SHNET_MSG_ROSTER_REQ: SrvHandleRosterReq(c);                    break;
    case SHNET_MSG_MEMO_QUERY: SrvHandleMemoQuery(c, pay, (int)payLen);  break;
    case SHNET_MSG_MEMO_PLACE: SrvHandleMemoPlace(c, pay, (int)payLen);  break;
    case SHNET_MSG_MEMO_RATE:  SrvHandleMemoRate(c, pay, (int)payLen);   break;
#ifndef SH_MASTER_EMBED
    case SHNET_MSG_ADMIN:      SrvHandleAdmin(c, pay, (int)payLen);      break;
#endif
    case SHNET_MSG_CHAT_SAY:   SrvHandleChatSay(c, pay, (int)payLen);    break;
    case SHNET_MSG_ROOM_CREATE:   SrvHandleRoomCreate(c, pay, (int)payLen); break;
    case SHNET_MSG_ROOM_JOIN:     SrvHandleRoomJoin(c, pay, (int)payLen);   break;
    case SHNET_MSG_ROOM_LEAVE:    SrvRoomLeave(c, 1);                       break;
    case SHNET_MSG_ROOM_LIST_REQ: SrvHandleRoomList(c, pay, (int)payLen);   break;
    case SHNET_MSG_COOP_RELAY:    SrvHandleCoopRelay(c, pay, (int)payLen);  break;
    case SHNET_MSG_ROOM_KICK:     SrvHandleRoomKick(c, pay, (int)payLen);   break;
    case SHNET_MSG_INVITE:        SrvHandleInvite(c, pay, (int)payLen);     break;
    case SHNET_MSG_LOOKUP:        SrvHandleLookup(c, pay, (int)payLen);     break;
    case SHNET_MSG_WHISPER:       SrvHandleWhisper(c, pay, (int)payLen);    break;
    case SHNET_MSG_REPORT:        SrvHandleReport(c, pay, (int)payLen);     break;
    case SHNET_MSG_ROOM_BLOCKS:   SrvHandleRoomBlocks(c, pay, (int)payLen); break;
    case SHNET_MSG_SCORE_SUBMIT:   SrvHandleScoreSubmit(c, pay, (int)payLen); break;
    case SHNET_MSG_SCORE_LIST_REQ: SrvHandleScoreList(c, pay, (int)payLen);   break;
    case SHNET_MSG_BYE:
    {
        char text[SHNET_EVENT_MAX];
        snprintf(text, sizeof(text), "%s left", c->name);
        {
            char stay[48];
            SrvStayStr(c, stay, (int)sizeof(stay));
            SrvFeed("- %s left (id %u, %s)", c->name, c->playerId, stay);
        }
        SrvRoomLeave(c, 1); /* notify the room before the slot is freed */
        c->used = 0;
        g_namesDirty = 1;
        if (!SrvIsSplitP2(c) && c->announced) SrvBroadcastEvent(SHNET_EV_LEAVE, c->playerId, text, NULL);
        break;
    }
    default: break;
    }
}

#ifndef SH_MASTER_EMBED
/* ------------------------------------------------------------------ */
/* WebSocket clients (the browser build)                               */
/* ------------------------------------------------------------------ */

/* A browser cannot send UDP, so the web build sends the same datagrams as
 * WebSocket binary messages, one datagram per message, and everything above
 * this section never knows the difference. Each connection is given a
 * stand-in sockaddr_in: the player's IP, the slot's generation as the port,
 * and WS_TAG plus the slot index in sin_zero, which no address from recvfrom
 * carries (the UDP path zeroes it), so the two kinds can never be confused.
 *
 * TLS is a reverse proxy's job (a page served over https may only open
 * wss://). Behind one the peer is loopback, and the player's address comes
 * from the last X-Forwarded-For entry, the one the proxy itself appended.
 * That header is believed from loopback only: anyone else could write
 * whatever address they liked into it and walk past the per-address limits. */

#define WS_MAX_CONNS     SRV_MAX_CLIENTS
#define WS_RX_CAP        4096   /* the handshake, or a frame plus the next one's start */
#define WS_TX_CAP        65536
#define WS_HANDSHAKE_MS  5000
#define WS_IDLE_MS       30000  /* a live client pings every 2 s */
#define WS_TAG           0x57

typedef struct
{
    ShSock             fd;
    int                used;
    int                open;      /* the HTTP upgrade is done */
    unsigned short     gen;
    struct sockaddr_in addr;
    unsigned int       acceptMs;
    unsigned int       lastRxMs;
    int                rxLen;
    int                txLen;
    shn_u8             rx[WS_RX_CAP];
    shn_u8             tx[WS_TX_CAP];
} WsConn;

static WsConn          g_ws[WS_MAX_CONNS];
static ShSock          g_wsListen = SH_INVALID_SOCK;
static unsigned short  g_wsPort;

/* --- SHA-1, for the Sec-WebSocket-Accept answer and nothing else --- */

typedef struct { shn_u32 h[5]; shn_u8 blk[64]; unsigned long long len; int fill; } WsSha1Ctx;

static shn_u32 WsRol(shn_u32 v, int n) { return (v << n) | (v >> (32 - n)); }

static void WsSha1Block(WsSha1Ctx* s, const shn_u8* p)
{
    shn_u32 w[80], a, b, c, d, e, f, k, t;
    int     i;
    for (i = 0; i < 16; i++)
        w[i] = ((shn_u32)p[i * 4] << 24) | ((shn_u32)p[i * 4 + 1] << 16) |
               ((shn_u32)p[i * 4 + 2] << 8) | (shn_u32)p[i * 4 + 3];
    for (i = 16; i < 80; i++) w[i] = WsRol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4];
    for (i = 0; i < 80; i++)
    {
        if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                    k = 0xCA62C1D6u; }
        t = WsRol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = WsRol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void WsSha1Feed(WsSha1Ctx* s, const shn_u8* p, int n)
{
    while (n-- > 0)
    {
        s->blk[s->fill++] = *p++;
        s->len += 8;
        if (s->fill == 64) { WsSha1Block(s, s->blk); s->fill = 0; }
    }
}

static void WsSha1(const shn_u8* p, int n, shn_u8 out[20])
{
    WsSha1Ctx          s;
    unsigned long long bits;
    shn_u8             pad = 0x80, z = 0, lenBe[8];
    int                i;
    memset(&s, 0, sizeof(s));
    s.h[0] = 0x67452301u; s.h[1] = 0xEFCDAB89u; s.h[2] = 0x98BADCFEu;
    s.h[3] = 0x10325476u; s.h[4] = 0xC3D2E1F0u;
    WsSha1Feed(&s, p, n);
    bits = s.len;
    WsSha1Feed(&s, &pad, 1);
    while (s.fill != 56) WsSha1Feed(&s, &z, 1);
    for (i = 0; i < 8; i++) lenBe[i] = (shn_u8)(bits >> (56 - 8 * i));
    WsSha1Feed(&s, lenBe, 8);
    for (i = 0; i < 20; i++) out[i] = (shn_u8)(s.h[i / 4] >> (24 - 8 * (i % 4)));
}

static void WsBase64(const shn_u8* p, int n, char* out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i, o = 0;
    for (i = 0; i < n; i += 3)
    {
        shn_u32 v = (shn_u32)p[i] << 16;
        if (i + 1 < n) v |= (shn_u32)p[i + 1] << 8;
        if (i + 2 < n) v |= p[i + 2];
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? t[v & 63] : '=';
    }
    out[o] = '\0';
}

/* --- connections --- */

static void WsSetNonBlocking(ShSock fd)
{
#if defined(_WIN32)
    u_long nb = 1;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
}

static int WsWouldBlock(void)
{
#if defined(_WIN32)
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

static int WsListen(unsigned short port)
{
    struct sockaddr_in a;
    int                one = 1;

    g_wsListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_wsListen == SH_INVALID_SOCK)
    {
        return 0;
    }
    setsockopt(g_wsListen, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port        = htons(port);
    if (bind(g_wsListen, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(g_wsListen, 64) != 0)
    {
        SH_CLOSESOCK(g_wsListen);
        g_wsListen = SH_INVALID_SOCK;
        return 0;
    }
    WsSetNonBlocking(g_wsListen);
    return 1;
}

static int WsFlush(WsConn* w)
{
    while (w->txLen > 0)
    {
#if defined(MSG_NOSIGNAL)
        int n = (int)send(w->fd, (const char*)w->tx, (size_t)w->txLen, MSG_NOSIGNAL);
#else
        int n = (int)send(w->fd, (const char*)w->tx, (size_t)w->txLen, 0);
#endif
        if (n <= 0)
        {
            return (n < 0 && WsWouldBlock()) ? 1 : 0;
        }
        memmove(w->tx, w->tx + n, (size_t)(w->txLen - n));
        w->txLen -= n;
    }
    return 1;
}

/* Queues one frame. A frame that does not fit is dropped whole, the same as
 * a datagram lost on the way: half of one would wreck the stream. */
static void WsQueueFrame(WsConn* w, int opcode, const shn_u8* p, int n)
{
    int hdr = (n < 126) ? 2 : 4;
    if (w->txLen + hdr + n > WS_TX_CAP)
    {
        return;
    }
    w->tx[w->txLen++] = (shn_u8)(0x80 | opcode);
    if (n < 126)
    {
        w->tx[w->txLen++] = (shn_u8)n;
    }
    else
    {
        w->tx[w->txLen++] = 126;
        w->tx[w->txLen++] = (shn_u8)(n >> 8);
        w->tx[w->txLen++] = (shn_u8)n;
    }
    if (n > 0)
    {
        memcpy(w->tx + w->txLen, p, (size_t)n);
        w->txLen += n;
    }
}

static void SrvDispatch(const struct sockaddr_in* from, const shn_u8* buf, int n);

static void WsClose(WsConn* w)
{
    if (!w->used)
    {
        return;
    }
    if (w->open)
    {
        /* A closed tab is a goodbye: say so for the player rather than leave
         * their room waiting out the 15 s timeout. */
        Client* c = SrvFindByAddr(&w->addr);
        if (c)
        {
            shn_u8 bye[SHNET_HDR_SIZE];
            ShnPutHeader(bye, SHNET_MSG_BYE, 0, c->session);
            SrvDispatch(&w->addr, bye, SHNET_HDR_SIZE);
        }
    }
    SH_CLOSESOCK(w->fd);
    w->fd    = SH_INVALID_SOCK;
    w->used  = 0;
    w->open  = 0;
    w->rxLen = 0;
    w->txLen = 0;
    w->gen++;
}

static void WsSend(const struct sockaddr_in* to, const shn_u8* buf, int len)
{
    int     slot = to->sin_zero[1] | (to->sin_zero[2] << 8);
    WsConn* w;
    if (slot >= WS_MAX_CONNS)
    {
        return;
    }
    w = &g_ws[slot];
    if (!w->used || !w->open || htons(w->gen) != to->sin_port)
    {
        return;
    }
    WsQueueFrame(w, 0x2, buf, len);
    if (!WsFlush(w))
    {
        WsClose(w);
    }
}

static void WsAccept(unsigned int now)
{
    for (;;)
    {
        struct sockaddr_in peer;
        ShSockLen          plen = (ShSockLen)sizeof(peer);
        ShSock             fd   = accept(g_wsListen, (struct sockaddr*)&peer, &plen);
        int                i;
        if (fd == SH_INVALID_SOCK)
        {
            return;
        }
        for (i = 0; i < WS_MAX_CONNS && g_ws[i].used; i++)
        {
        }
        if (i == WS_MAX_CONNS)
        {
            SH_CLOSESOCK(fd);
            SrvWarnIp(0, SRV_WARN_WS_SLOTS, "! browser connection refused: all %d WebSocket slots are in use",
                      WS_MAX_CONNS);
            continue;
        }
        WsSetNonBlocking(fd);
        {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
        }
        g_ws[i].fd       = fd;
        g_ws[i].used     = 1;
        g_ws[i].open     = 0;
        g_ws[i].rxLen    = 0;
        g_ws[i].txLen    = 0;
        g_ws[i].acceptMs = now;
        g_ws[i].lastRxMs = now;
        memset(&g_ws[i].addr, 0, sizeof(g_ws[i].addr));
        g_ws[i].addr.sin_family = AF_INET;
        g_ws[i].addr.sin_addr   = peer.sin_addr;
        g_ws[i].addr.sin_port   = htons(g_ws[i].gen);
        g_ws[i].addr.sin_zero[0] = WS_TAG;
        g_ws[i].addr.sin_zero[1] = (unsigned char)(i & 0xFF);
        g_ws[i].addr.sin_zero[2] = (unsigned char)(i >> 8);
    }
}

/* The value of header `name` (case-insensitive) in the request, trimmed. */
static int WsHeader(const char* req, const char* name, char* out, int cap)
{
    const char* p   = req;
    size_t      nl  = strlen(name);
    while ((p = strstr(p, "\r\n")) != NULL)
    {
        p += 2;
        if (!strncmp(p, "\r\n", 2))
        {
            break;
        }
        {
            size_t i;
            for (i = 0; i < nl; i++)
            {
                char a = p[i], b = name[i];
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
                if (a != b) break;
            }
            if (i == nl && p[nl] == ':')
            {
                const char* v = p + nl + 1;
                int         o = 0;
                while (*v == ' ' || *v == '\t') v++;
                while (*v && *v != '\r' && o < cap - 1) out[o++] = *v++;
                while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t')) o--;
                out[o] = '\0';
                return 1;
            }
        }
    }
    return 0;
}

/* Returns 0 when the request is not a WebSocket upgrade. */
static int WsHandshake(WsConn* w, char* req)
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char   key[128], cat[192], accept[40], resp[256], fwd[256];
    shn_u8 dig[20];
    int    n;

    if (strncmp(req, "GET ", 4) != 0 || !WsHeader(req, "Sec-WebSocket-Key", key, (int)sizeof(key)) ||
        !key[0] || strlen(key) > 64)
    {
        return 0;
    }
    if (w->addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
        WsHeader(req, "X-Forwarded-For", fwd, (int)sizeof(fwd)))
    {
        const char*   last = strrchr(fwd, ',');
        unsigned long ip;
        last = last ? last + 1 : fwd;
        while (*last == ' ') last++;
        ip = inet_addr(last);
        if (ip != INADDR_NONE)
        {
            w->addr.sin_addr.s_addr = (shn_u32)ip;
        }
    }
    snprintf(cat, sizeof(cat), "%s%s", key, guid);
    WsSha1((const shn_u8*)cat, (int)strlen(cat), dig);
    WsBase64(dig, 20, accept);
    n = snprintf(resp, sizeof(resp),
                 "HTTP/1.1 101 Switching Protocols\r\n"
                 "Upgrade: websocket\r\n"
                 "Connection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (w->txLen + n > WS_TX_CAP)
    {
        return 0;
    }
    memcpy(w->tx + w->txLen, resp, (size_t)n);
    w->txLen += n;
    w->open = 1;
    if (g_verbose)
    {
        char a[48];
        SrvAddrStr(&w->addr, a, (int)sizeof(a));
        SrvLog("websocket open from %s", a);
    }
    return 1;
}

/* Handles every whole frame in rx. Returns 0 when the connection must close
 * (the client's close frame), -1 when it broke the protocol. */
static int WsFrames(WsConn* w)
{
    int pos = 0;
    while (w->rxLen - pos >= 2)
    {
        const shn_u8* f      = w->rx + pos;
        int           fin    = f[0] & 0x80;
        int           opcode = f[0] & 0x0F;
        int           masked = f[1] & 0x80;
        int           len    = f[1] & 0x7F;
        int           hdr    = 2;
        shn_u8        payload[SHNET_MTU];
        int           i;

        /* Clients always mask (RFC 6455 5.1); our datagrams always fit one
         * unfragmented frame, and anything larger is not a datagram. */
        if (!masked || (f[0] & 0x70))
        {
            return -1;
        }
        if (len == 126)
        {
            if (w->rxLen - pos < 4) break;
            len = (f[2] << 8) | f[3];
            hdr = 4;
        }
        else if (len == 127)
        {
            return -1;
        }
        if (len > SHNET_MTU)
        {
            return -1;
        }
        if (w->rxLen - pos < hdr + 4 + len)
        {
            break;
        }
        for (i = 0; i < len; i++)
        {
            payload[i] = (shn_u8)(f[hdr + 4 + i] ^ f[hdr + (i & 3)]);
        }
        pos += hdr + 4 + len;

        if (opcode == 0x8)
        {
            WsQueueFrame(w, 0x8, NULL, 0);
            WsFlush(w);
            return 0;
        }
        if (opcode == 0x9)
        {
            WsQueueFrame(w, 0xA, payload, len);
            continue;
        }
        if (opcode == 0x2)
        {
            if (!fin) return -1;
            SrvDispatch(&w->addr, payload, len);
            if (!w->used) return 1; /* the dispatch closed it */
            continue;
        }
        if (opcode == 0x0)
        {
            return -1;
        }
        /* text and pong: nothing to do */
    }
    if (pos > 0)
    {
        memmove(w->rx, w->rx + pos, (size_t)(w->rxLen - pos));
        w->rxLen -= pos;
    }
    return 1;
}

static void WsRead(WsConn* w, unsigned int now)
{
    for (;;)
    {
        int n;
        if (w->rxLen >= WS_RX_CAP)
        {
            char a[24];
            SrvIpStr(w->addr.sin_addr.s_addr, a, (int)sizeof(a));
            SrvWarnIp(w->addr.sin_addr.s_addr, SRV_WARN_WS_OVERFLOW,
                      "! browser %s filled its receive buffer without a whole frame; closed", a);
            WsClose(w);
            return;
        }
        n = (int)recv(w->fd, (char*)w->rx + w->rxLen, (size_t)(WS_RX_CAP - w->rxLen), 0);
        if (n == 0 || (n < 0 && !WsWouldBlock()))
        {
            WsClose(w);
            return;
        }
        if (n < 0)
        {
            break;
        }
        w->rxLen   += n;
        w->lastRxMs = now;

        if (!w->open)
        {
            char* end;
            w->rx[w->rxLen < WS_RX_CAP ? w->rxLen : WS_RX_CAP - 1] = 0;
            end = strstr((char*)w->rx, "\r\n\r\n");
            if (!end)
            {
                continue;
            }
            end[2] = '\0';
            if (!WsHandshake(w, (char*)w->rx))
            {
                char a[24];
                SrvIpStr(w->addr.sin_addr.s_addr, a, (int)sizeof(a));
                SrvWarnIp(w->addr.sin_addr.s_addr, SRV_WARN_WS_HANDSHAKE,
                          "! %s sent a request that is not a WebSocket upgrade; refused", a);
                static const char bad[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
                send(w->fd, bad, (int)sizeof(bad) - 1, 0);
                WsClose(w);
                return;
            }
            {
                int used = (int)(end + 4 - (char*)w->rx);
                memmove(w->rx, w->rx + used, (size_t)(w->rxLen - used));
                w->rxLen -= used;
            }
        }
        {
            const int r = WsFrames(w);
            if (r <= 0)
            {
                if (r < 0)
                {
                    char a[24];
                    SrvIpStr(w->addr.sin_addr.s_addr, a, (int)sizeof(a));
                    SrvWarnIp(w->addr.sin_addr.s_addr, SRV_WARN_WS_FRAME,
                              "! browser %s sent a malformed WebSocket frame; closed", a);
                }
                WsClose(w);
                return;
            }
        }
        if (!w->used)
        {
            return;
        }
    }
    if (!WsFlush(w))
    {
        WsClose(w);
    }
}

static void WsExpire(unsigned int now)
{
    int i;
    for (i = 0; i < WS_MAX_CONNS; i++)
    {
        WsConn* w = &g_ws[i];
        if (!w->used) continue;
        if ((!w->open && now - w->acceptMs > WS_HANDSHAKE_MS) || now - w->lastRxMs > WS_IDLE_MS)
        {
            WsClose(w);
        }
    }
}

/* Adds the listener and every connection to the select() sets. */
static void WsFdSets(fd_set* rd, fd_set* wr, ShSock* maxFd)
{
    int i;
    if (g_wsListen == SH_INVALID_SOCK)
    {
        return;
    }
    FD_SET(g_wsListen, rd);
    if (g_wsListen > *maxFd) *maxFd = g_wsListen;
    for (i = 0; i < WS_MAX_CONNS; i++)
    {
        if (!g_ws[i].used) continue;
        FD_SET(g_ws[i].fd, rd);
        if (g_ws[i].txLen > 0) FD_SET(g_ws[i].fd, wr);
        if (g_ws[i].fd > *maxFd) *maxFd = g_ws[i].fd;
    }
}

static void WsService(fd_set* rd, fd_set* wr, unsigned int now)
{
    int i;
    if (g_wsListen == SH_INVALID_SOCK)
    {
        return;
    }
    if (FD_ISSET(g_wsListen, rd))
    {
        WsAccept(now);
    }
    for (i = 0; i < WS_MAX_CONNS; i++)
    {
        WsConn* w = &g_ws[i];
        if (!w->used) continue;
        if (FD_ISSET(w->fd, rd))
        {
            WsRead(w, now);
        }
        if (w->used && w->txLen > 0 && FD_ISSET(w->fd, wr) && !WsFlush(w))
        {
            WsClose(w);
        }
    }
}
#endif /* !SH_MASTER_EMBED */

#ifndef SH_MASTER_EMBED
/* ------------------------------------------------------------------ */
/* Admin console                                                       */
/* ------------------------------------------------------------------ */

/* Commands come in as text datagrams on 127.0.0.1:g_adminPort and the answer
 * goes back the same way. Loopback only, so whoever can send one is already
 * logged in to this machine. `sh_master --console` (or `--cmd "..."`) is the
 * client end, so a server running under systemd with no terminal can still
 * be told to kick someone or tidy the marker store.
 *
 * Bans are kept in bans.txt beside the marker store, one per line:
 *   ip|uid <value> <until unix, 0 = forever> <name or note>  */

#define ADM_REPLY_MAX 60000
#define ADM_BAN_MAX   512

typedef struct
{
    int     isIp;
    shn_u32 value;     /* IPv4 in network order, or a persistent player id */
    long    until;     /* unix seconds; 0 = never lifts */
    char    note[SHNET_NAME_MAX];
} AdmBan;

static ShSock          g_adminSock = SH_INVALID_SOCK;
static unsigned short  g_adminPort = SHNET_DEFAULT_PORT + 3;
static AdmBan          g_bans[ADM_BAN_MAX];
static int             g_banCount;
static char            g_banPath[600];
static struct sockaddr_in g_admFrom; /* who sent the command AdmRun is running */
static void AdmPrintf(const char* fmt, ...);

/* Consoles in watch mode. A console refreshes its slot every half minute
 * while it watches; a closed terminal simply ages out. */
#define ADM_WATCH_MAX    8
#define ADM_WATCH_TTL_MS 90000u
static struct { struct sockaddr_in addr; unsigned int lastMs; } g_watch[ADM_WATCH_MAX];

static int AdmWatchLive(int i, unsigned int now)
{
    return g_watch[i].lastMs != 0 && now - g_watch[i].lastMs < ADM_WATCH_TTL_MS;
}

static void SrvFeed(const char* fmt, ...)
{
    char         line[640];
    char         stamp[16];
    time_t       t;
    struct tm*   tmv;
    va_list      ap;
    int          i, n, any = 0;
    unsigned int now = SrvMillis();

    t   = time(NULL);
    tmv = localtime(&t);
    if (!tmv || !strftime(stamp, sizeof(stamp), "%H:%M:%S", tmv)) stamp[0] = '\0';
    n = snprintf(line, sizeof(line) - 2, "%s  ", stamp);
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - 2 - (size_t)n, fmt, ap);
    va_end(ap);
    SrvLog("%s", line + strlen(stamp) + 2);

    /* Consoles that watch over the admin socket: one too old to read the
     * log file. */
    for (i = 0; i < ADM_WATCH_MAX; i++) any |= AdmWatchLive(i, now);
    if (!any || g_adminSock == SH_INVALID_SOCK) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    line[n]   = '\0';
    for (i = 0; i < ADM_WATCH_MAX; i++)
    {
        if (!AdmWatchLive(i, now)) continue;
        sendto(g_adminSock, line, (size_t)n, 0, (struct sockaddr*)&g_watch[i].addr, (ShSockLen)sizeof(g_watch[i].addr));
    }
}

/* A marker in the words the players see. The substitution is by hand, as in
 * the client: the phrase strings are data, never a printf format. */
static void SrvFeedMemo(const char* who, int kind, int phrase, int word, int phraseB, int wordB, int map,
                        unsigned int id, const char* typed)
{
    const int   k  = kind & 0x0F;
    const int   em = ShNetMemo_EmojiOf(kind, phraseB, wordB);
    const char* p;
    const char* w;
    const char* e;
    char        body[128];
    int         o = 0;

    if (k == SHNET_MARK_DEATH) { SrvFeed("x %s died on map %d (marker %u)", who, map, id); return; }
    if (k == SHNET_MARK_SAVE)  { SrvFeed("~ %s rested on map %d (marker %u)", who, map, id); return; }
    p = (phrase >= 0 && phrase < (int)(sizeof(s_phrases) / sizeof(s_phrases[0]))) ? s_phrases[phrase] : "?";
    w = (word == SHNET_MEMO_NONE && typed && typed[0]) ? typed
      : (word >= 0 && word < (int)(sizeof(s_words) / sizeof(s_words[0]))) ? s_words[word] : "?";
    e = (em >= 0) ? s_emoji[em] : "";
    while (*p && o < (int)sizeof(body) - 1)
    {
        if (p[0] == '%' && p[1] == 's')
        {
            const char* q = w;
            while (*q && o < (int)sizeof(body) - 1) body[o++] = *q++;
            p += 2;
            continue;
        }
        body[o++] = *p++;
    }
    body[o] = '\0';
    SrvFeed("memo %s on map %d: %s%s%s%s (marker %u)", who, map, e, e[0] ? "  " : "", body,
            (word == SHNET_MEMO_NONE) ? "  [typed word]" : "", id);
}

static void AdmCmdWatch(int on)
{
    unsigned int now  = SrvMillis();
    int          i, slot = -1;
    for (i = 0; i < ADM_WATCH_MAX; i++)
    {
        if (g_watch[i].lastMs && g_watch[i].addr.sin_port == g_admFrom.sin_port &&
            g_watch[i].addr.sin_addr.s_addr == g_admFrom.sin_addr.s_addr)
        {
            slot = i;
            break;
        }
        if (slot < 0 && !AdmWatchLive(i, now)) slot = i;
    }
    if (!on)
    {
        if (slot >= 0) g_watch[slot].lastMs = 0;
        return;
    }
    if (slot < 0)
    {
        AdmPrintf("watching: no free slot (%d consoles already watch)\n", ADM_WATCH_MAX);
        return;
    }
    g_watch[slot].addr   = g_admFrom;
    g_watch[slot].lastMs = now ? now : 1u;
    AdmPrintf("watching: joins and leaves, living-world chat and markers, rooms, invites. Press Enter to stop.\n");
}

static int AdmStrCaseCmp(const char* a, const char* b)
{
    for (;; a++, b++)
    {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a - 'A' + 'a' : (unsigned char)*a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b - 'A' + 'a' : (unsigned char)*b;
        if (ca != cb || !ca) return ca - cb;
    }
}

static char g_admOut[ADM_REPLY_MAX];
static int  g_admLen;

static void AdmPrintf(const char* fmt, ...)
{
    va_list ap;
    int     n;
    if (g_admLen >= ADM_REPLY_MAX - 1) return;
    va_start(ap, fmt);
    n = vsnprintf(g_admOut + g_admLen, (size_t)(ADM_REPLY_MAX - g_admLen), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    g_admLen += n;
    if (g_admLen > ADM_REPLY_MAX - 1) g_admLen = ADM_REPLY_MAX - 1;
}

static void AdmIpStr(shn_u32 ipNet, char* out, int cap)
{
    unsigned int ip = ntohl(ipNet);
    snprintf(out, (size_t)cap, "%u.%u.%u.%u", (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF);
}

/* Beside the marker store, so one -d moves both. */
static void AdmBanPathInit(void)
{
    const char* slash = strrchr(g_dbPath, '/');
#if defined(_WIN32)
    const char* bs = strrchr(g_dbPath, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (slash && g_dbPath[0])
        snprintf(g_banPath, sizeof(g_banPath), "%.*sbans.txt", (int)(slash - g_dbPath + 1), g_dbPath);
    else
        snprintf(g_banPath, sizeof(g_banPath), "bans.txt");
}

/* sh_master.log beside the marker store unless --log named one. */
static void SrvLogInit(void)
{
    const char* slash = strrchr(g_dbPath, '/');
#if defined(_WIN32)
    const char* bs = strrchr(g_dbPath, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (g_logOff) return;
    if (!g_logPath[0])
    {
        if (slash && g_dbPath[0])
            snprintf(g_logPath, sizeof(g_logPath), "%.*ssh_master.log", (int)(slash - g_dbPath + 1), g_dbPath);
        else
            snprintf(g_logPath, sizeof(g_logPath), "sh_master.log");
    }
    SrvLogOpen();
}

/* A heartbeat every quarter hour: who is on, and what the network did. */
static void SrvStatsNote(void)
{
    int i, players = 0, web = 0, rooms = 0;
    for (i = 0; i < g_clientHigh; i++)
    {
        const Client* c = &g_clients[i];
        if (!c->used) continue;
        players++;
        if (c->addr.sin_zero[0]) web++;
        if (c->room && c->roomHost) rooms++;
    }
    SrvLog("stats: %d player(s) (%d in a browser), %d co-op room(s), %d markers; last 15 min: %lu datagrams in, "
           "%lu over a player's limit, %lu for no live session, %lu unreadable",
           players, web, rooms, g_memoCount, g_statIn, g_statRateDrop, g_statStray, g_statJunk);
    g_statIn = g_statRateDrop = g_statStray = g_statJunk = 0;
}

static void AdmSaveBans(void)
{
    FILE* f = fopen(g_banPath, "w");
    int   i;
    if (!f)
    {
        SrvLog("could not write %s", g_banPath);
        return;
    }
    fprintf(f, "# sh_master bans: ip|uid value until(unix, 0 = forever) note\n");
    for (i = 0; i < g_banCount; i++)
    {
        char v[32];
        if (g_bans[i].isIp) AdmIpStr(g_bans[i].value, v, (int)sizeof(v));
        else                snprintf(v, sizeof(v), "%u", g_bans[i].value);
        fprintf(f, "%s %s %ld %s\n", g_bans[i].isIp ? "ip" : "uid", v, g_bans[i].until,
                g_bans[i].note[0] ? g_bans[i].note : "-");
    }
    fclose(f);
}

static void AdmLoadBans(void)
{
    FILE* f;
    char  line[256];
    AdmBanPathInit();
    f = fopen(g_banPath, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f) && g_banCount < ADM_BAN_MAX)
    {
        char  kind[8], val[64], note[64];
        long  until = 0;
        AdmBan b;
        note[0] = '\0';
        if (line[0] == '#' || sscanf(line, "%7s %63s %ld %63[^\r\n]", kind, val, &until, note) < 3) continue;
        memset(&b, 0, sizeof(b));
        b.isIp  = !strcmp(kind, "ip");
        b.value = b.isIp ? (shn_u32)inet_addr(val) : (shn_u32)strtoul(val, NULL, 10);
        b.until = until;
        snprintf(b.note, sizeof(b.note), "%s", strcmp(note, "-") ? note : "");
        g_bans[g_banCount++] = b;
    }
    fclose(f);
    if (g_banCount) SrvLog("loaded %d bans from %s", g_banCount, g_banPath);
}

/* 1 when an address or persistent id is banned now; expired bans are dropped. */
static int AdmIsBanned(shn_u32 ipNet, shn_u32 uid)
{
    long t = (long)time(NULL);
    int  i, hit = 0, dropped = 0;
    for (i = 0; i < g_banCount; i++)
    {
        if (g_bans[i].until && g_bans[i].until <= t)
        {
            g_bans[i--] = g_bans[--g_banCount];
            dropped = 1;
            continue;
        }
        if (g_bans[i].isIp ? (g_bans[i].value == ipNet) : (uid && g_bans[i].value == uid)) hit = 1;
    }
    if (dropped) AdmSaveBans();
    return hit;
}

static void AdmAddBan(int isIp, shn_u32 value, long minutes, const char* note)
{
    int i;
    for (i = 0; i < g_banCount; i++)
    {
        if (g_bans[i].isIp == isIp && g_bans[i].value == value) break;
    }
    if (i == g_banCount)
    {
        if (g_banCount >= ADM_BAN_MAX) return;
        g_banCount++;
    }
    g_bans[i].isIp  = isIp;
    g_bans[i].value = value;
    g_bans[i].until = minutes > 0 ? (long)time(NULL) + minutes * 60 : 0;
    snprintf(g_bans[i].note, sizeof(g_bans[i].note), "%s", note ? note : "");
}

/* A player by id number or by name (case-insensitive). NULL with a reason in
 * the reply when there is none, or the name is not unique. */
static Client* AdmFindPlayer(const char* who)
{
    char*   end;
    unsigned long id = strtoul(who, &end, 10);
    Client* hit = NULL;
    int     i, n = 0;
    if (*who && !*end)
    {
        for (i = 0; i < g_clientHigh; i++)
            if (g_clients[i].used && g_clients[i].playerId == (shn_u32)id) return &g_clients[i];
    }
    if (strchr(who, '#'))
    {
        n = SrvLookup(who, &hit);
        if (n == 1) return hit;
        AdmPrintf("no player \"%s\" (see players)\n", who);
        return NULL;
    }
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used && !AdmStrCaseCmp(g_clients[i].name, who))
        {
            hit = &g_clients[i];
            n++;
        }
    }
    if (n == 1) return hit;
    if (n > 1) AdmPrintf("more than one player is called \"%s\"; use name#tag or their id (see players)\n", who);
    else       AdmPrintf("no player \"%s\" (see players)\n", who);
    return NULL;
}

/* Tells the player why, then frees the slot as a goodbye would. The client
 * stays off this server until its player chooses to reconnect. */
static void AdmRemove(Client* c, const char* why, const char* verb)
{
    char text[SHNET_EVENT_MAX];
    SrvSendReject(&c->addr, SHNET_REJ_BANNED, why);
    snprintf(text, sizeof(text), "%s was %s", c->name, verb);
    SrvFeed("- %s %s by the admin (id %u)", c->name, verb, c->playerId);
    SrvRoomLeave(c, 1);
    c->used = 0;
    g_namesDirty = 1;
    SrvBroadcastEvent(SHNET_EV_LEAVE, c->playerId, text, NULL);
}

static void AdmCmdPlayers(void)
{
    unsigned int now = SrvMillis();
    int          i, n = 0;
    AdmPrintf("%-6s %-30s %-24s %4s %6s %5s %-10s %s\n", "id", "name#tag", "address", "map", "room", "ping", "uid", "build");
    for (i = 0; i < g_clientHigh; i++)
    {
        const Client* c = &g_clients[i];
        char          a[64];
        char          nt[SHNET_NAME_MAX + 8];
        if (!c->used) continue;
        SrvAddrStr(&c->addr, a, (int)sizeof(a));
        snprintf(nt, sizeof(nt), "%s#%04u", c->name, (unsigned)c->tag);
        AdmPrintf("%-6u %-30s %-24s %4d %6u %5d %-10u %s  (online %us)%s\n", c->playerId, nt, a, c->mapIdx,
                  (unsigned)c->room, c->pingMs, c->uid, c->build, (now - c->joinMs) / 1000u,
                  SrvIsSplitP2(c) ? "  split P2" : "");
        n++;
    }
    {
        long up = g_startUnix ? (long)time(NULL) - g_startUnix : 0;
        AdmPrintf("%d player(s); server up %ldd %02ldh %02ldm\n", n, up / 86400, (up / 3600) % 24, (up / 60) % 60);
    }
}

/* Marker owners match by persistent id (a number) or by the name they placed
 * it under (case-insensitive). */
static int AdmMemoOwnedBy(const Memo* m, const char* who)
{
    char*         end;
    unsigned long id = strtoul(who, &end, 10);
    if (*who && !*end && m->ownerId == (shn_u32)id) return 1;
    return !AdmStrCaseCmp(m->ownerName, who);
}

static void AdmCmdMemos(const char* who)
{
    int  i, shown = 0, total = 0;
    long t = (long)time(NULL);
    if (!who || !*who)
    {
        /* Who has placed the most, so a spammer stands out. */
        typedef struct { shn_u32 id; char name[SHNET_NAME_MAX]; int n; } Tally;
        static Tally tally[SRV_MAX_MEMOS > 4096 ? 4096 : SRV_MAX_MEMOS];
        int nt = 0, k;
        for (i = 0; i < g_memoCount; i++)
        {
            for (k = 0; k < nt && tally[k].id != g_memos[i].ownerId; k++) {}
            if (k == nt)
            {
                if (nt >= (int)(sizeof(tally) / sizeof(tally[0]))) continue;
                tally[nt].id = g_memos[i].ownerId;
                snprintf(tally[nt].name, sizeof(tally[nt].name), "%s", g_memos[i].ownerName);
                tally[nt].n = 0;
                nt++;
            }
            tally[k].n++;
        }
        for (k = 0; k < nt && k < 400; k++)
        {
            AdmPrintf("%6d  %-24s uid %u\n", tally[k].n, tally[k].name, tally[k].id);
        }
        AdmPrintf("%d markers from %d players\n", g_memoCount, nt);
        return;
    }
    AdmPrintf("%-8s %4s %-6s %5s %7s %8s %9s  %s\n", "id", "map", "kind", "likes", "against", "age", "days left",
              "typed word");
    for (i = 0; i < g_memoCount; i++)
    {
        const Memo* m = &g_memos[i];
        if (!AdmMemoOwnedBy(m, who)) continue;
        total++;
        if (shown < 200)
        {
            const int kind = m->kind & 0x0F;
            long      days = m->placedUnix ? (t - m->placedUnix) / 86400 : -1;
            char      left[16];
            /* Only messages run out this way: deaths go after a day, and a
             * resting place stays. */
            if (kind == SHNET_MARK_MEMO) snprintf(left, sizeof(left), "%.1f", (double)(SrvMemoExpiry(m) - t) / 86400.0);
            else                         snprintf(left, sizeof(left), "-");
            AdmPrintf("%-8u %4d %-6s %5u %7u %3ld days %9s  %s\n", m->memoId, m->mapIdx,
                      kind == SHNET_MARK_DEATH ? "death" : kind == SHNET_MARK_SAVE ? "rest" : "memo",
                      (unsigned)m->likes, (unsigned)m->dislikes, days, left, m->text);
            shown++;
        }
    }
    AdmPrintf("%d marker(s) by \"%s\"%s\n", total, who, total > shown ? " (first 200 shown)" : "");
}

/* kind: 0 older than `days`, 1 by owner, 2 by marker id, 3 death markers. */
static void AdmPrune(int kind, const char* arg, long days)
{
    long    cutoff = (long)time(NULL) - days * 86400;
    shn_u32 id     = (shn_u32)strtoul(arg ? arg : "0", NULL, 10);
    int     i, removed = 0;
    for (i = 0; i < g_memoCount; i++)
    {
        const Memo* m = &g_memos[i];
        int gone = (kind == 0) ? (m->placedUnix && m->placedUnix < cutoff)
                 : (kind == 1) ? AdmMemoOwnedBy(m, arg)
                 : (kind == 2) ? (m->memoId == id)
                 : (kind == 4) ? 1
                 : ((m->kind & 0x0F) == SHNET_MARK_DEATH && (days <= 0 || (m->placedUnix && m->placedUnix < cutoff)));
        if (gone)
        {
            SrvMemoRemoveAt(i--, SHNET_GONE_REMOVED);
            removed++;
        }
    }
    if (removed)
    {
        SrvSaveDb();
    }
    SrvLog("admin pruned %d marker(s)", removed);
    AdmPrintf("removed %d marker(s); %d left. Players standing there see them go at once.\n",
              removed, g_memoCount);
}

/* ------------------------------------------------------------------ */
/* The admin key: acting as the admin from inside the game             */
/* ------------------------------------------------------------------ */

/* The console above needs a login to the machine. This is the other way in:
 * a key the server holds (admin.key beside the marker store) and its owner
 * enters once in the game (/admin KEY). The game never sends it. Every act
 * carries a proof made from the key and from that session, that player and
 * that very act (ShnAdminProof), so a name, a player id, a Steam id or a
 * captured packet is no use to anyone else: without the key a marker cannot
 * be taken down. */
static char g_adminKey[SHNET_ADMIN_KEY_MAX + 1];
static char g_adminKeyPath[600];

static void AdmKeyLoad(void)
{
    const char* slash = strrchr(g_dbPath, '/');
    char        line[128];
    FILE*       f;
#if defined(_WIN32)
    const char* bs = strrchr(g_dbPath, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (slash && g_dbPath[0])
        snprintf(g_adminKeyPath, sizeof(g_adminKeyPath), "%.*sadmin.key", (int)(slash - g_dbPath + 1), g_dbPath);
    else
        snprintf(g_adminKeyPath, sizeof(g_adminKeyPath), "admin.key");

    g_adminKey[0] = '\0';
    f = fopen(g_adminKeyPath, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f))
    {
        const size_t n = strcspn(line, " \t\r\n");
        if (line[0] == '#' || n == 0) continue;
        /* Long enough that it cannot be guessed. A short one is refused
         * rather than trusted. */
        if (n >= 16 && n <= SHNET_ADMIN_KEY_MAX)
        {
            memcpy(g_adminKey, line, n);
            g_adminKey[n] = '\0';
        }
        break;
    }
    fclose(f);
    if (g_adminKey[0])
        SrvLog("admin key loaded from %s: its holder can remove markers from inside the game", g_adminKeyPath);
    else
        SrvLog("%s holds no usable admin key (16 to %d characters): nobody is admin in the game", g_adminKeyPath,
               SHNET_ADMIN_KEY_MAX);
}

static int AdmKeySave(void)
{
    FILE* f;
#if defined(_WIN32)
    f = fopen(g_adminKeyPath, "w");
    if (!f) return 0;
#else
    /* A password: for the server's own user and nobody else on the machine. */
    const int fd = open(g_adminKeyPath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    fchmod(fd, 0600);
    f = fdopen(fd, "w");
    if (!f)
    {
        close(fd);
        return 0;
    }
#endif
    fprintf(f, "# Silent Hill Online: whoever holds this key can remove markers from inside the game.\n%s\n",
            g_adminKey);
    return fclose(f) == 0;
}

static void AdmCmdAdminKey(const char* rest)
{
    if (!strcmp(rest, "new"))
    {
        static const char hex[] = "0123456789abcdef";
        shn_u8            rnd[16];
        int               i;
        SrvRandomBytes(rnd, (int)sizeof(rnd));
        for (i = 0; i < 16; i++)
        {
            g_adminKey[i * 2]     = hex[rnd[i] >> 4];
            g_adminKey[i * 2 + 1] = hex[rnd[i] & 15];
        }
        g_adminKey[32] = '\0';
        if (!AdmKeySave())
        {
            AdmPrintf("could not write %s: this key works until the server restarts\n", g_adminKeyPath);
        }
        AdmPrintf("admin key: %s\n"
                  "In the game, open chat and type   /admin %s   once. It is kept in the game's\n"
                  "settings and is never sent to anyone, this server included.\n"
                  "After that /remove takes down the marker you are standing on, and /remove ID any marker.\n"
                  "Whoever has this key can do the same, so keep it to yourself. adminkey new makes a new\n"
                  "one and this one stops working; adminkey off turns it off.\n", g_adminKey, g_adminKey);
    }
    else if (!strcmp(rest, "off"))
    {
        g_adminKey[0] = '\0';
        remove(g_adminKeyPath);
        AdmPrintf("no admin key now: nobody can remove markers from inside the game\n");
    }
    else if (!strcmp(rest, "show"))
    {
        if (g_adminKey[0]) AdmPrintf("admin key: %s   (in the game: /admin %s)\n", g_adminKey, g_adminKey);
        else               AdmPrintf("no admin key (adminkey new makes one)\n");
    }
    else
    {
        AdmPrintf("adminkey new | adminkey show | adminkey off\n%s\n",
                  g_adminKey[0] ? "A key is set." : "No key is set: nobody can remove markers from inside the game.");
    }
}

static void SrvHandleAdmin(Client* c, const shn_u8* p, int len)
{
    int                off = 0;
    int                op, i;
    shn_u32            arg, lo, hi;
    unsigned long long want;
    char               text[SHNET_EVENT_MAX];

    if (len < 16)
    {
        return;
    }
    op  = (int)ShnGetU8(p, &off);
    (void)ShnGetU8(p, &off);
    (void)ShnGetU16(p, &off);
    arg = ShnGetU32(p, &off);
    lo  = ShnGetU32(p, &off);
    hi  = ShnGetU32(p, &off);

    want = ShnAdminProof(g_adminKey, c->session, c->playerId, op, arg);
    if (!want || want != (((unsigned long long)hi << 32) | lo))
    {
        char addr[40];
        SrvAddrStr(&c->addr, addr, (int)sizeof(addr));
        SrvWarnIp(c->addr.sin_addr.s_addr, SRV_WARN_ADMIN,
                  "! %s (id %u, %s) sent an admin command without the admin key: refused", c->name, c->playerId,
                  addr);
        SrvSendEvent(c, SHNET_EV_SERVER, 0, g_adminKey[0] ? "The admin key was not accepted"
                                                           : "This server has no admin key");
        return;
    }
    if (op != SHNET_ADMIN_REMOVE)
    {
        return;
    }
    for (i = 0; i < g_memoCount; i++)
    {
        const Memo* m = &g_memos[i];
        if (m->memoId != arg)
        {
            continue;
        }
        SrvLog("admin %s (id %u, in the game) removed marker %u by %s on map %d%s%s", c->name, c->playerId,
               (unsigned)arg, m->ownerName, m->mapIdx, m->text[0] ? ", typed word: " : "", m->text);
        SrvMemoRemoveAt(i, SHNET_GONE_REMOVED);
        snprintf(text, sizeof(text), "Marker %u removed", (unsigned)arg);
        SrvSendEvent(c, SHNET_EV_SERVER, 0, text);
        return;
    }
    snprintf(text, sizeof(text), "There is no marker %u", (unsigned)arg);
    SrvSendEvent(c, SHNET_EV_SERVER, 0, text);
}

/* ------------------------------------------------------------------ */
/* Version and updates                                                 */
/* ------------------------------------------------------------------ */

/* The server looks at a folder on the web (update_url) for version.txt, and
 * says so when the number in it is higher than its own. It never installs
 * anything by itself: `sh_master --update`, "update" in the console, or a yes
 * at the question a server started by hand asks, download the build for this
 * machine and put it in place of this program's file.
 *
 * The settings are in sh_master.cfg beside the program, not beside the marker
 * store: whoever may write there may replace the program anyway, so the link
 * the next server comes from cannot be changed by anyone lesser. For the same
 * reason the admin port can turn the check on and off but cannot set the link,
 * and the install runs in the process of whoever asked for it, never in the
 * server that is serving. */

#define SRV_UPDATE_URL_DEFAULT "https://github.com/SlickAmogus/silenthill-online/releases/download/server"
#define SRV_UPDATE_EVERY_MS    (6u * 60u * 60u * 1000u)
/* "Start me again": Start-Server.bat loops on it, a service manager restarts. */
#define SRV_EXIT_RESTART       75

#if defined(_WIN64)
#define SRV_UPDATE_ASSET "sh_master.exe"
#define SRV_KEY_HINT     ""
#elif defined(__linux__) && defined(__x86_64__)
#define SRV_UPDATE_ASSET "sh_master-linux-x64"
#elif defined(__linux__) && defined(__aarch64__)
#define SRV_UPDATE_ASSET "sh_master-linux-arm64"
#else
#define SRV_UPDATE_ASSET ""
#endif
#ifndef SRV_KEY_HINT
#define SRV_KEY_HINT ", then Enter"
#endif

typedef struct
{
    int  version; /* 0: the file named none */
    int  proto;
    char commit[12];
    char built[32];
} UpdInfo;

typedef struct
{
    int running;
#if defined(_WIN32)
    HANDLE proc;
#else
    pid_t  pid;
#endif
} UpdJob;

static char         g_exePath[1024];       /* this program's file, found before anything can replace it */
static char         g_cfgPath[1100];
static char         g_updLatestPath[1100]; /* the release's version.txt as the server last read it */
static char         g_updUrl[320] = SRV_UPDATE_URL_DEFAULT;
static int          g_updOn = 1;           /* update_check=ask */
static int          g_updNoCheck;          /* --no-update-check: this run only */
static int          g_cfgCreated;
static int          g_cfgUrlBad;
static UpdJob       g_updJob;
static unsigned int g_updNextMs;           /* 0: look at the next tick */
static UpdInfo      g_updLatest;
static long         g_updReadUnix;         /* when the release was last read; 0 = not yet */
static int          g_updTold;             /* the newest version already reported in the log */
static int          g_updFailTold;
static int          g_restartArmed;
static unsigned int g_restartAtMs;
static int          g_restartNow;

static const char s_cfgDefault[] =
    "# Silent Hill Online server settings. Lines starting with # are ignored.\n"
    "# The server reads this file when it starts. An update never changes it.\n"
    "#\n"
    "# update_check: what the server does about new versions.\n"
    "#   ask  look for a newer server at start and every six hours. A newer one\n"
    "#        is reported in the log and the admin console, and a server started\n"
    "#        by hand in a window asks before it installs. Nothing is ever\n"
    "#        installed without a yes.\n"
    "#   off  never look and never ask. This is what \"never ask again\" sets.\n"
    "update_check=ask\n"
    "#\n"
    "# update_url: where new versions come from: a folder on the web that holds\n"
    "# version.txt and the server programs, laid out like the project's release.\n"
    "# Point it at your own copy to decide yourself what your server installs\n"
    "# (README.md, \"Running your own update channel\").\n"
    "update_url=" SRV_UPDATE_URL_DEFAULT "\n";

static const char* UpdVersionText(void)
{
    static char s[128];
#if SRV_VERSION_NUM > 0
    const char* commit = SRV_VERSION_COMMIT;
    if (commit[0])
        snprintf(s, sizeof(s), "version %d (%s, %s), protocol v%d", SRV_VERSION_NUM, commit, SRV_VERSION_DATE,
                 SHNET_PROTO_VER);
    else
        snprintf(s, sizeof(s), "version %d, protocol v%d", SRV_VERSION_NUM, SHNET_PROTO_VER);
#else
    snprintf(s, sizeof(s), "local build without a version number, protocol v%d", SHNET_PROTO_VER);
#endif
    return s;
}

static void UpdPathsInit(const char* argv0)
{
    char  dir[1024];
    char* slash;
#if defined(_WIN32)
    const DWORD n = GetModuleFileNameA(NULL, g_exePath, (DWORD)sizeof(g_exePath));
    char*       bs;
    (void)argv0;
    if (n == 0 || n >= sizeof(g_exePath)) g_exePath[0] = '\0';
#else
    const ssize_t n = readlink("/proc/self/exe", g_exePath, sizeof(g_exePath) - 1);
    if (n > 0)
    {
        g_exePath[n] = '\0';
    }
    else
    {
        /* No /proc (macOS, the BSDs): a path with a slash in it can be
         * resolved, a bare name found through PATH cannot, and then an update
         * says it does not know which file to replace. */
        char* abs = (argv0 && strchr(argv0, '/')) ? realpath(argv0, NULL) : NULL;
        snprintf(g_exePath, sizeof(g_exePath), "%s", abs ? abs : "");
        free(abs);
    }
#endif
    snprintf(dir, sizeof(dir), "%s", g_exePath);
    slash = strrchr(dir, '/');
#if defined(_WIN32)
    bs = strrchr(dir, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (slash) slash[1] = '\0';
    else       dir[0] = '\0';
    snprintf(g_cfgPath, sizeof(g_cfgPath), "%ssh_master.cfg", dir);
    snprintf(g_updLatestPath, sizeof(g_updLatestPath), "%ssh_master.latest", dir);
}

/* The link is handed to curl as one argument, without a shell; this keeps out
 * what could still end that argument early or be read as something else. */
static int UpdUrlOk(const char* u)
{
    const size_t n = strlen(u);
    size_t       i;
    if (strncmp(u, "https://", 8) != 0 && strncmp(u, "http://", 7) != 0) return 0;
    if (n < 10 || n > 300) return 0;
    for (i = 0; i < n; i++)
    {
        const unsigned char c = (unsigned char)u[i];
        if (!isalnum(c) && !strchr("-._~:/?#[]@!$&()*+,;=%", c)) return 0;
    }
    return 1;
}

static void UpdCfgLine(char* line)
{
    char*  eq;
    char*  val;
    size_t n;
    while (*line == ' ' || *line == '\t') line++;
    if (*line == '#') return;
    eq = strchr(line, '=');
    if (!eq) return;
    *eq = '\0';
    n   = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = '\0';
    val = eq + 1;
    while (*val == ' ' || *val == '\t') val++;
    n = strlen(val);
    while (n && (val[n - 1] == '\n' || val[n - 1] == '\r' || val[n - 1] == ' ' || val[n - 1] == '\t')) val[--n] = '\0';

    if (!strcmp(line, "update_check"))
    {
        g_updOn = !(!strcmp(val, "off") || !strcmp(val, "0") || !strcmp(val, "no") || !strcmp(val, "never"));
    }
    else if (!strcmp(line, "update_url"))
    {
        while (n && val[n - 1] == '/') val[--n] = '\0';
        if (UpdUrlOk(val))
        {
            snprintf(g_updUrl, sizeof(g_updUrl), "%s", val);
        }
        else
        {
            /* Not the default instead: a host who set a link means to choose
             * what gets installed, and a typo must not undo that. */
            g_updUrl[0] = '\0';
            g_cfgUrlBad = 1;
        }
    }
}

static void UpdCfgLoad(int create)
{
    char  line[512];
    FILE* f = fopen(g_cfgPath, "r");
    if (!f)
    {
        if (!create) return;
        f = fopen(g_cfgPath, "w");
        if (!f) return;
        fputs(s_cfgDefault, f);
        fclose(f);
        g_cfgCreated = 1;
        return;
    }
    while (fgets(line, sizeof(line), f)) UpdCfgLine(line);
    fclose(f);
}

/* Rewrites one setting in place and leaves every other line, comments
 * included, as the host wrote it. */
static int UpdCfgSet(const char* key, const char* value)
{
    char         tmp[1120];
    char         line[512];
    const size_t klen = strlen(key);
    FILE*        in   = fopen(g_cfgPath, "r");
    FILE*        out;
    int          done = 0;

    snprintf(tmp, sizeof(tmp), "%s.tmp", g_cfgPath);
    out = fopen(tmp, "w");
    if (!out)
    {
        if (in) fclose(in);
        return 0;
    }
    if (in)
    {
        while (fgets(line, sizeof(line), in))
        {
            const char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (!done && !strncmp(p, key, klen) && (p[klen] == '=' || p[klen] == ' ' || p[klen] == '\t'))
            {
                fprintf(out, "%s=%s\n", key, value);
                done = 1;
            }
            else
            {
                fputs(line, out);
            }
        }
        fclose(in);
    }
    else
    {
        fputs(s_cfgDefault, out);
    }
    if (!done) fprintf(out, "%s=%s\n", key, value);
    if (fclose(out) != 0)
    {
        remove(tmp);
        return 0;
    }
#if defined(_WIN32)
    if (!MoveFileExA(tmp, g_cfgPath, MOVEFILE_REPLACE_EXISTING))
#else
    if (rename(tmp, g_cfgPath) != 0)
#endif
    {
        remove(tmp);
        return 0;
    }
    return 1;
}

/* Starts a program without a shell and without waiting for it. What it prints
 * goes nowhere. */
static int UpdJobStart(UpdJob* j, const char* const* argv)
{
#if defined(_WIN32)
    char                cmd[2600];
    size_t              len = 0;
    int                 i;
    STARTUPINFOA        si;
    PROCESS_INFORMATION pi;
    for (i = 0; argv[i]; i++)
    {
        /* No argument passed here holds a quote or ends in a backslash (paths
         * to files, a link UpdUrlOk passed), so plain quoting is exact. */
        const int n = snprintf(cmd + len, sizeof(cmd) - len, "%s\"%s\"", i ? " " : "", argv[i]);
        if (n < 0 || (size_t)n >= sizeof(cmd) - len) return 0;
        len += (size_t)n;
    }
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    /* No handles inherited: a child holding the server's sockets would keep
     * the port bound across a restart. */
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    j->proc = pi.hProcess;
#else
    const pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0)
    {
        int       fd;
        const int nul = open("/dev/null", O_RDWR);
        if (nul >= 0)
        {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
        }
        for (fd = 3; fd < 1024; fd++) close(fd);
        execvp(argv[0], (char* const*)argv);
        _exit(127);
    }
    j->pid = pid;
#endif
    j->running = 1;
    return 1;
}

/* 1 once the program has ended, with its exit code in *code (-1 when it ended
 * some other way). */
static int UpdJobDone(UpdJob* j, int wait, int* code)
{
#if defined(_WIN32)
    DWORD ec = 0;
    if (WaitForSingleObject(j->proc, wait ? INFINITE : 0) != WAIT_OBJECT_0) return 0;
    *code = GetExitCodeProcess(j->proc, &ec) ? (int)ec : -1;
    CloseHandle(j->proc);
#else
    int         st = 0;
    const pid_t r  = waitpid(j->pid, &st, wait ? 0 : WNOHANG);
    if (r == 0) return 0;
    *code = (r == j->pid && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
#endif
    j->running = 0;
    return 1;
}

static int UpdCurlStart(UpdJob* j, const char* url, const char* outPath, int maxSeconds)
{
    char        secs[16], conn[16];
    const char* argv[20];
    int         n   = 0;
    const int   tls = !strncmp(url, "https://", 8);
#if defined(_WIN32)
    /* Windows 10 and later ship curl here. Named in full so that a curl.exe
     * dropped into the server's folder is not the one that runs. */
    static char curl[MAX_PATH + 16];
    if (!curl[0])
    {
        const UINT k = GetSystemDirectoryA(curl, MAX_PATH);
        if (k == 0 || k >= MAX_PATH) curl[0] = '\0';
        strcat(curl, curl[0] ? "\\curl.exe" : "curl");
        if (GetFileAttributesA(curl) == INVALID_FILE_ATTRIBUTES) strcpy(curl, "curl");
    }
    argv[n++] = curl;
#else
    argv[n++] = "curl";
#endif
    snprintf(secs, sizeof(secs), "%d", maxSeconds);
    snprintf(conn, sizeof(conn), "%d", maxSeconds < 10 ? maxSeconds : 10);
    argv[n++] = "-fsSLg"; /* g: the brackets a link may hold are not ranges to expand */
    argv[n++] = "--proto";
    argv[n++] = tls ? "=https" : "=http,https";
    argv[n++] = "--proto-redir"; /* an https link is never followed down to http */
    argv[n++] = tls ? "=https" : "=http,https";
    argv[n++] = "--connect-timeout";
    argv[n++] = conn;
    argv[n++] = "--max-time";
    argv[n++] = secs;
    argv[n++] = "-o";
    argv[n++] = outPath;
    argv[n++] = url;
    argv[n]   = NULL;
    remove(outPath);
    return UpdJobStart(j, argv);
}

static const char* UpdCurlWhy(int code)
{
    static char s[48];
    switch (code)
    {
        case 6:   return "the address could not be found";
        case 7:   return "could not connect";
        case 22:  return "the link answered with an error: the file may not be there";
        case 28:  return "it took too long";
        case 127: return "curl is not installed";
        default:  break;
    }
    snprintf(s, sizeof(s), "curl error %d", code);
    return s;
}

static int UpdNum(const char* p)
{
    int v = 0, digits = 0;
    while (*p == ' ' || *p == '\t') p++;
    for (; *p >= '0' && *p <= '9' && digits < 8; p++, digits++) v = v * 10 + (*p - '0');
    return (digits && (*p == '\0' || *p == '\n' || *p == '\r' || *p == ' ')) ? v : 0;
}

/* What the release says about itself ends up in the log and on a terminal, so
 * only plain characters are kept. */
static void UpdClean(char* dst, int cap, const char* src)
{
    int n = 0;
    while (*src == ' ' || *src == '\t') src++;
    for (; *src && n < cap - 1; src++)
    {
        const unsigned char c = (unsigned char)*src;
        if (isalnum(c) || c == ' ' || c == '-' || c == ':' || c == '.') dst[n++] = (char)c;
    }
    while (n && dst[n - 1] == ' ') n--;
    dst[n] = '\0';
}

static int UpdReadInfo(const char* path, UpdInfo* out)
{
    char  line[256];
    int   lines = 0;
    FILE* f     = fopen(path, "rb");
    memset(out, 0, sizeof(*out));
    if (!f) return 0;
    while (lines++ < 64 && fgets(line, sizeof(line), f))
    {
        if      (!strncmp(line, "version ", 8)) out->version = UpdNum(line + 8);
        else if (!strncmp(line, "proto ", 6))   out->proto = UpdNum(line + 6);
        else if (!strncmp(line, "commit ", 7))  UpdClean(out->commit, (int)sizeof(out->commit), line + 7);
        else if (!strncmp(line, "built ", 6))   UpdClean(out->built, (int)sizeof(out->built), line + 6);
    }
    fclose(f);
    return out->version > 0;
}

static int UpdEnabled(void)
{
    return g_updOn && !g_updNoCheck && SRV_VERSION_NUM > 0 && g_updUrl[0];
}

static void UpdAnnounce(const UpdInfo* in)
{
    if (in->version <= SRV_VERSION_NUM || in->version == g_updTold) return;
    g_updTold = in->version;
    SrvLog("update available: version %d (built %s). This server is version %d and keeps running as it is. "
           "To install it: \"update\" in the admin console, or sh_master --update. \"update off\" stops the checks",
           in->version, in->built, SRV_VERSION_NUM);
    if (in->proto > 0 && in->proto != SHNET_PROTO_VER)
    {
        SrvLog("version %d speaks protocol v%d and this server v%d: players on the newest game cannot join "
               "until this server is updated", in->version, in->proto, SHNET_PROTO_VER);
    }
}

/* Once a second from the serving loop. The fetch is a child process that is
 * only ever polled, so a slow or dead link never holds a datagram up. */
static void UpdTick(unsigned int now)
{
    char url[360];
    if (g_updJob.running)
    {
        UpdInfo in;
        int     code = -1;
        if (!UpdJobDone(&g_updJob, 0, &code)) return;
        if (code == 0 && UpdReadInfo(g_updLatestPath, &in))
        {
            g_updLatest   = in;
            g_updReadUnix = (long)time(NULL);
            g_updFailTold = 0;
            UpdAnnounce(&in);
        }
        else if (!g_updFailTold)
        {
            g_updFailTold = 1;
            SrvLog("update check: could not read %s/version.txt (%s). It is tried again every six hours; "
                   "update_check=off in %s stops it", g_updUrl, code == 0 ? "no version in it" : UpdCurlWhy(code),
                   g_cfgPath);
        }
        return;
    }
    if (!UpdEnabled()) return;
    if (g_updNextMs && (int)(now - g_updNextMs) < 0) return;
    g_updNextMs = now + SRV_UPDATE_EVERY_MS;
    if (!g_updNextMs) g_updNextMs = 1;
    snprintf(url, sizeof(url), "%s/version.txt", g_updUrl);
    if (!UpdCurlStart(&g_updJob, url, g_updLatestPath, 20) && !g_updFailTold)
    {
        g_updFailTold = 1;
        SrvLog("update check: curl could not be started, so new versions go unnoticed. "
               "update_check=off in %s stops the attempts", g_cfgPath);
    }
}

static void AdmCmdVersion(void)
{
    AdmPrintf("%s\n", UpdVersionText());
    if (SRV_VERSION_NUM == 0)
        AdmPrintf("update: a local build does not look for updates\n");
    else if (g_cfgUrlBad)
        AdmPrintf("update: checks are off, because update_url in %s is not an http(s) link\n", g_cfgPath);
    else if (!g_updOn)
        AdmPrintf("update: checks are off (update_check=off in %s; update ask turns them on)\n", g_cfgPath);
    else if (g_updNoCheck)
        AdmPrintf("update: checks are off for this run (--no-update-check)\n");
    else if (!g_updReadUnix)
        AdmPrintf("update: %s has not been read yet\n", g_updUrl);
    else if (g_updLatest.version > SRV_VERSION_NUM)
        AdmPrintf("update: version %d is available (built %s). Type update to install it, update off to stop "
                  "looking\n", g_updLatest.version, g_updLatest.built);
    else
        AdmPrintf("update: none, this is the newest (looked %ld min ago)\n",
                  ((long)time(NULL) - g_updReadUnix) / 60);
}

static void AdmCmdUpdate(const char* rest)
{
    if (!strcmp(rest, "off"))
    {
        g_updOn = 0;
        if (UpdCfgSet("update_check", "off"))
            AdmPrintf("update checks are off (saved in %s). update ask turns them back on\n", g_cfgPath);
        else
            AdmPrintf("update checks are off for this run. %s could not be written: set update_check=off there "
                      "to keep it\n", g_cfgPath);
    }
    else if (!strcmp(rest, "ask") || !strcmp(rest, "on"))
    {
        g_updOn       = 1;
        g_updNextMs   = 0;
        g_updTold     = 0;
        g_updFailTold = 0;
        if (UpdCfgSet("update_check", "ask"))
            AdmPrintf("update checks are on (saved in %s)\n", g_cfgPath);
        else
            AdmPrintf("update checks are on for this run. %s could not be written: set update_check=ask there to "
                      "keep it\n", g_cfgPath);
    }
    else if (!strcmp(rest, "check"))
    {
        g_updNextMs   = 0;
        g_updTold     = 0;
        g_updFailTold = 0;
        if (UpdEnabled()) AdmPrintf("looking now; version shows the answer in a few seconds\n");
        else              AdmPrintf("update checks are off; version says why\n");
    }
    else
    {
        AdmPrintf("update off | update ask | update check\n"
                  "To install a newer server, type update in the console (sh_master --console) or run "
                  "sh_master --update\n");
    }
}

static void AdmCmdRestart(const char* rest)
{
    char text[96];
    int  secs = 30, players = 0, i;

    if (!strcmp(rest, "cancel"))
    {
        if (!g_restartArmed)
        {
            AdmPrintf("no restart is pending\n");
            return;
        }
        g_restartArmed = 0;
        SrvBroadcastEvent(SHNET_EV_SERVER, 0, "The server restart was called off.", NULL);
        AdmPrintf("restart called off\n");
        return;
    }
    if (*rest)
    {
        if (!isdigit((unsigned char)*rest))
        {
            AdmPrintf("restart [seconds] | restart cancel\n");
            return;
        }
        secs = atoi(rest);
        if (secs > 3600) secs = 3600;
    }
    for (i = 0; i < g_clientHigh; i++)
    {
        if (g_clients[i].used) players++;
    }
    if (!players) secs = 0;
    if (secs > 0)
    {
        snprintf(text, sizeof(text), "The server will restart in %d seconds.", secs);
        SrvBroadcastEvent(SHNET_EV_SERVER, 0, text, NULL);
        for (i = 0; i < g_clientHigh; i++)
        {
            if (g_clients[i].used) SrvSendChat(&g_clients[i], SHNET_CHAT_GLOBAL, 0, "Server", text, NULL);
        }
    }
    g_restartArmed = 1;
    g_restartAtMs  = SrvMillis() + (unsigned int)secs * 1000u;
    if (secs > 0) AdmPrintf("%d player(s) warned; restarting in %d seconds\n", players, secs);
    else          AdmPrintf("restarting now\n");
}

static void AdmHelp(void)
{
    AdmPrintf(
        "players                      who is on, with ids, addresses and rooms\n"
        "kick <id|name|name#tag> [reason]\n"
        "                             remove a player (they can reconnect)\n"
        "ban <id|name|ip> [minutes] [reason]\n"
        "                             ban by address and player id; no minutes = forever\n"
        "unban <ip|uid>               lift a ban\n"
        "bans                         list bans\n"
        "memos [name|uid]             marker counts by player, or one player's markers, with their likes,\n"
        "                             dislikes and days left (a message lasts 7 days, 1 more per like)\n"
        "adminkey new | show | off    the key that lets its holder remove markers from inside the game\n"
        "                             (/admin KEY once, then /remove); new replaces the old one\n"
        "prune old <days>             delete markers older than <days>\n"
        "prune user <name|uid>        delete every marker by a player\n"
        "prune id <marker id>         delete one marker\n"
        "prune deaths [days]          delete death markers (all, or older than <days>)\n"
        "prune all                    delete every marker (a clean world before a release)\n"
        "say <text>                   message to everyone online\n"
        "save                         write the marker store now\n"
        "watch [all | N]              the log since the server started (all: the whole file, N: the\n"
        "                             last N lines), then live: joins, leaves, living-world chat and\n"
        "                             markers, deaths, rooms, invites, network trouble. Enter stops\n"
        "logfile                      where the log file is\n"
        "version                      this server's version, and whether a newer one is out\n"
        "update                       install the newest server (asks first), then offer to restart\n"
        "update off | ask | check     stop looking for new versions, look again, look right now\n"
        "restart [seconds]            warn the players, then start the server again (30 s; at once\n"
        "                             when nobody is on). restart cancel calls it off\n");
}

static void AdmRun(char* line)
{
    char* cmd;
    char* rest;
    char* p = line;

    g_admLen    = 0;
    g_admOut[0] = '\0';
    while (*p == ' ' || *p == '\t') p++;
    {
        size_t n = strlen(p);
        while (n && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ')) p[--n] = '\0';
    }
    cmd  = p;
    rest = strchr(p, ' ');
    if (rest)
    {
        *rest++ = '\0';
        while (*rest == ' ') rest++;
    }
    else
    {
        rest = p + strlen(p);
    }
    if (!*cmd) { AdmHelp(); return; }
    if (!strcmp(cmd, "watch"))   { AdmCmdWatch(1); return; } /* refreshed every half minute: not journal-worthy */
    if (!strcmp(cmd, "unwatch")) { AdmCmdWatch(0); return; }
    if (!strcmp(cmd, "logfile")) { AdmPrintf("logfile %s\n", g_logFile ? g_logAbs : "-"); return; }
    if (!strcmp(cmd, "version")) { AdmCmdVersion(); return; } /* every console asks it when it opens */
    /* Only what changes something goes in the log; looking (players, bans,
     * memos, help) is asked by scripts too, and filled it with noise. */
    if (strcmp(cmd, "players") && strcmp(cmd, "list") && strcmp(cmd, "who") && strcmp(cmd, "help") &&
        strcmp(cmd, "?") && strcmp(cmd, "bans") && strcmp(cmd, "memos"))
        SrvLog("admin: %s %s", cmd, rest);

    if (!strcmp(cmd, "update"))  { AdmCmdUpdate(rest); return; }
    if (!strcmp(cmd, "adminkey")) { AdmCmdAdminKey(rest); return; }
    if (!strcmp(cmd, "restart")) { AdmCmdRestart(rest); return; }
    if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) AdmHelp();
    else if (!strcmp(cmd, "players") || !strcmp(cmd, "list") || !strcmp(cmd, "who")) AdmCmdPlayers();
    else if (!strcmp(cmd, "kick"))
    {
        char*   why = strchr(rest, ' ');
        Client* c;
        char    text[SHNET_REJECT_MAX];
        if (why) { *why++ = '\0'; while (*why == ' ') why++; }
        if (!*rest) { AdmPrintf("kick <id|name> [reason]\n"); return; }
        c = AdmFindPlayer(rest);
        if (!c) return;
        snprintf(text, sizeof(text), "Removed by the server admin%s%s", (why && *why) ? ": " : "", why ? why : "");
        AdmPrintf("kicked %s (id %u)\n", c->name, c->playerId);
        AdmRemove(c, text, "removed");
    }
    else if (!strcmp(cmd, "ban"))
    {
        char*   tok = rest;
        char*   more = strchr(tok, ' ');
        long    minutes = 0;
        char*   why = NULL;
        Client* c = NULL;
        char    text[SHNET_REJECT_MAX];
        if (more) { *more++ = '\0'; while (*more == ' ') more++; }
        if (!*tok) { AdmPrintf("ban <id|name|ip> [minutes] [reason]\n"); return; }
        if (more && *more >= '0' && *more <= '9')
        {
            minutes = strtol(more, &why, 10);
            while (why && *why == ' ') why++;
        }
        else
        {
            why = more;
        }
        snprintf(text, sizeof(text), "Banned from this server%s%s", (why && *why) ? ": " : "", why ? why : "");
        if (strchr(tok, '.') && inet_addr(tok) != INADDR_NONE)
        {
            shn_u32 ip = (shn_u32)inet_addr(tok);
            int     i;
            AdmAddBan(1, ip, minutes, why);
            for (i = 0; i < g_clientHigh; i++)
            {
                if (g_clients[i].used && g_clients[i].addr.sin_addr.s_addr == ip)
                {
                    if (g_clients[i].uid) AdmAddBan(0, g_clients[i].uid, minutes, g_clients[i].name);
                    AdmRemove(&g_clients[i], text, "banned");
                }
            }
            AdmPrintf("banned %s%s\n", tok, minutes ? "" : " for good");
        }
        else
        {
            c = AdmFindPlayer(tok);
            if (!c) return;
            AdmAddBan(1, c->addr.sin_addr.s_addr, minutes, c->name);
            if (c->uid) AdmAddBan(0, c->uid, minutes, c->name);
            AdmPrintf("banned %s (id %u)%s\n", c->name, c->playerId, minutes ? "" : " for good");
            AdmRemove(c, text, "banned");
        }
        if (minutes) AdmPrintf("lifts in %ld minute(s)\n", minutes);
        AdmSaveBans();
    }
    else if (!strcmp(cmd, "unban"))
    {
        int     i, n = 0, isIp = strchr(rest, '.') != NULL;
        shn_u32 v = isIp ? (shn_u32)inet_addr(rest) : (shn_u32)strtoul(rest, NULL, 10);
        for (i = 0; i < g_banCount; i++)
        {
            if (g_bans[i].isIp == isIp && g_bans[i].value == v)
            {
                g_bans[i--] = g_bans[--g_banCount];
                n++;
            }
        }
        AdmSaveBans();
        AdmPrintf(n ? "unbanned %s\n" : "no ban on %s (see bans)\n", rest);
    }
    else if (!strcmp(cmd, "bans"))
    {
        int  i;
        long t = (long)time(NULL);
        AdmIsBanned(0, 0); /* drops expired ones */
        for (i = 0; i < g_banCount; i++)
        {
            char v[32];
            if (g_bans[i].isIp) AdmIpStr(g_bans[i].value, v, (int)sizeof(v));
            else                snprintf(v, sizeof(v), "%u", g_bans[i].value);
            if (g_bans[i].until)
                AdmPrintf("%-3s %-16s %ld min left  %s\n", g_bans[i].isIp ? "ip" : "uid", v,
                          (g_bans[i].until - t + 59) / 60, g_bans[i].note);
            else
                AdmPrintf("%-3s %-16s forever       %s\n", g_bans[i].isIp ? "ip" : "uid", v, g_bans[i].note);
        }
        AdmPrintf("%d ban(s)\n", g_banCount);
    }
    else if (!strcmp(cmd, "memos")) AdmCmdMemos(rest);
    else if (!strcmp(cmd, "prune"))
    {
        char* arg = strchr(rest, ' ');
        if (arg) { *arg++ = '\0'; while (*arg == ' ') arg++; }
        if (!strcmp(rest, "old") && arg && atol(arg) > 0)        AdmPrune(0, NULL, atol(arg));
        else if (!strcmp(rest, "user") && arg && *arg)          AdmPrune(1, arg, 0);
        else if (!strcmp(rest, "id") && arg && *arg)            AdmPrune(2, arg, 0);
        else if (!strcmp(rest, "deaths"))                       AdmPrune(3, NULL, arg ? atol(arg) : 0);
        else if (!strcmp(rest, "all"))                          AdmPrune(4, NULL, 0);
        else AdmPrintf("prune old <days> | prune user <name|uid> | prune id <marker id> | prune deaths [days] | prune all\n");
    }
    else if (!strcmp(cmd, "say"))
    {
        int i;
        if (!*rest) { AdmPrintf("say <text>\n"); return; }
        SrvBroadcastEvent(SHNET_EV_SERVER, 0, rest, NULL);
        /* And a chat line, which stays readable after the toast has gone. */
        for (i = 0; i < g_clientHigh; i++)
        {
            if (g_clients[i].used) SrvSendChat(&g_clients[i], SHNET_CHAT_GLOBAL, 0, "Server", rest, NULL);
        }
        AdmPrintf("sent\n");
    }
    else if (!strcmp(cmd, "save"))
    {
        SrvSaveDb();
        AdmSaveBans();
        AdmPrintf("saved %d markers to %s\n", g_memoCount, g_dbPath);
    }
    else AdmPrintf("unknown command \"%s\" (try help)\n", cmd);
}

static int AdmListen(void)
{
    struct sockaddr_in a;
    g_adminSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_adminSock == SH_INVALID_SOCK) return 0;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = htons(g_adminPort);
    if (bind(g_adminSock, (struct sockaddr*)&a, sizeof(a)) != 0)
    {
        SH_CLOSESOCK(g_adminSock);
        g_adminSock = SH_INVALID_SOCK;
        return 0;
    }
    WsSetNonBlocking(g_adminSock);
    return 1;
}

static void AdmService(void)
{
    for (;;)
    {
        char               line[1024];
        struct sockaddr_in from;
        ShSockLen          flen = (ShSockLen)sizeof(from);
        int n = (int)recvfrom(g_adminSock, line, sizeof(line) - 1, 0, (struct sockaddr*)&from, &flen);
        if (n <= 0) return;
        if (from.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) continue;
        line[n] = '\0';
        g_admFrom = from;
        AdmRun(line);
        if (g_admLen == 0) AdmPrintf("ok\n");
        sendto(g_adminSock, g_admOut, (size_t)g_admLen, 0, (struct sockaddr*)&from, flen);
    }
}

/* The client end: send one command, print the answer. 0 when the server did
 * not answer. */
static int AdmSendOne(ShSock s, const struct sockaddr_in* to, const char* cmd)
{
    static char    buf[ADM_REPLY_MAX + 1];
    fd_set         rd;
    struct timeval tv;
    int            n;
    sendto(s, cmd, strlen(cmd), 0, (const struct sockaddr*)to, (ShSockLen)sizeof(*to));
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    tv.tv_sec  = 3;
    tv.tv_usec = 0;
    if (select((int)s + 1, &rd, NULL, NULL, &tv) <= 0)
    {
        printf("no answer from the server on 127.0.0.1:%u (is it running? --admin PORT if it uses another)\n",
               (unsigned)g_adminPort);
        return 0;
    }
    n = (int)recv(s, buf, ADM_REPLY_MAX, 0);
    if (n > 0)
    {
        buf[n] = '\0';
        fputs(buf, stdout);
        fflush(stdout);
    }
    return 1;
}

/* Watch mode: print what the server pushes until Enter is pressed. The slot
 * on the server is refreshed every half minute; "unwatch" frees it on exit. */
static void AdmWatch(ShSock s, const struct sockaddr_in* to)
{
    static char  buf[ADM_REPLY_MAX + 1];
    char         line[64];
    unsigned int lastKeep = SrvMillis();

    if (!AdmSendOne(s, to, "watch")) return;
    for (;;)
    {
        fd_set         rd;
        struct timeval tv;
        int            n;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
#if !defined(_WIN32)
        FD_SET(0, &rd);
#endif
        tv.tv_sec  = 0;
        tv.tv_usec = 250000;
        n = select((int)s + 1, &rd, NULL, NULL, &tv);
#if defined(_WIN32)
        if (_kbhit())
        {
            if (fgets(line, sizeof(line), stdin)) {}
            break;
        }
#else
        if (n > 0 && FD_ISSET(0, &rd))
        {
            if (fgets(line, sizeof(line), stdin)) {}
            break;
        }
#endif
        if (n > 0 && FD_ISSET(s, &rd))
        {
            n = (int)recv(s, buf, ADM_REPLY_MAX, 0);
            if (n > 0 && strncmp(buf, "watching", 8) != 0) /* the keepalive's answer */
            {
                buf[n] = '\0';
                fputs(buf, stdout);
                fflush(stdout);
            }
        }
        if (SrvMillis() - lastKeep > 30000u)
        {
            sendto(s, "watch", 5, 0, (const struct sockaddr*)to, (ShSockLen)sizeof(*to));
            lastKeep = SrvMillis();
        }
    }
    sendto(s, "unwatch", 7, 0, (const struct sockaddr*)to, (ShSockLen)sizeof(*to));
}

/* The log the running server writes, as it reports it; 0 when it has none
 * (or is too old to say, and then watch falls back to the admin feed). */
static int AdmLogPath(ShSock s, const struct sockaddr_in* to, char* out, int cap)
{
    char           buf[1200];
    fd_set         rd;
    struct timeval tv;
    int            n;
    sendto(s, "logfile", 7, 0, (const struct sockaddr*)to, (ShSockLen)sizeof(*to));
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    tv.tv_sec  = 3;
    tv.tv_usec = 0;
    if (select((int)s + 1, &rd, NULL, NULL, &tv) <= 0) return 0;
    n = (int)recv(s, buf, sizeof(buf) - 1, 0);
    if (n <= 8) return 0;
    buf[n] = '\0';
    buf[strcspn(buf, "\r\n")] = '\0';
    if (strncmp(buf, "logfile ", 8) != 0 || !strcmp(buf + 8, "-")) return 0;
    snprintf(out, (size_t)cap, "%s", buf + 8);
    return 1;
}

#define ADM_REPLAY_LINES 5000

/* Where a replay of d[0..n) starts. lines < 0: this run's start line, or the
 * last ADM_REPLAY_LINES if it is further back than that (or rotated away);
 * 0: the whole file; N: the last N lines. *cut says lines were skipped. */
static long AdmReplayFrom(const char* d, long n, int lines, int* cut)
{
    const size_t markLen = strlen(SRV_LOG_START);
    const int    want    = lines < 0 ? ADM_REPLAY_LINES : lines;
    int          count   = 0;
    long         p;
    *cut = 0;
    if (lines == 0) return 0;
    for (p = n - 1; p >= 0; p--)
    {
        if (p > 0 && d[p - 1] != '\n') continue;
        count++;
        /* "YYYY-MM-DD HH:MM:SS  " precedes every line's text. */
        if (lines < 0 && n - p > 21 + (long)markLen && memcmp(d + p + 21, SRV_LOG_START, markLen) == 0)
            return p;
        if (count >= want)
        {
            *cut = p > 0;
            return p;
        }
    }
    return 0;
}

/* Waits up to a quarter second; 1 when Enter was pressed. */
static int AdmEnterPressed(void)
{
    char line[64];
#if defined(_WIN32)
    Sleep(250);
    if (_kbhit())
    {
        if (fgets(line, sizeof(line), stdin)) {}
        return 1;
    }
    return 0;
#else
    fd_set         rd;
    struct timeval tv;
    FD_ZERO(&rd);
    FD_SET(0, &rd);
    tv.tv_sec  = 0;
    tv.tv_usec = 250000;
    if (select(1, &rd, NULL, NULL, &tv) > 0 && FD_ISSET(0, &rd))
    {
        if (fgets(line, sizeof(line), stdin)) {}
        return 1;
    }
    return 0;
#endif
}

/* Which file an open handle is, to see the path name another one after a
 * rotation. Not the size from stat(): Windows keeps a file's directory entry
 * size stale while another process has it open for writing. */
static unsigned long long AdmFileId(FILE* f)
{
#if defined(_WIN32)
    BY_HANDLE_FILE_INFORMATION bi;
    HANDLE h = (HANDLE)_get_osfhandle(_fileno(f));
    if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &bi)) return 0;
    return ((unsigned long long)bi.dwVolumeSerialNumber << 40) ^ ((unsigned long long)bi.nFileIndexHigh << 32) ^
           (unsigned long long)bi.nFileIndexLow;
#else
    struct stat st;
    if (fstat(fileno(f), &st) != 0) return 0;
    return ((unsigned long long)st.st_dev << 40) ^ (unsigned long long)st.st_ino;
#endif
}

/* Watch over the log file: replay, then print what is appended until Enter.
 * The file is opened shareable and only read, so the server keeps writing
 * and rotating it; after a rotation the rest of the old file is printed and
 * reading goes on in the new one. */
static void AdmWatchFile(const char* path, int lines)
{
    FILE*              f = SrvShareOpen(path, 0);
    char*              d;
    long               n, from, pos;
    int                cut, skipped = 0;
    unsigned long long id;
    if (!f)
    {
        printf("cannot read the log %s\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    d = (char*)malloc((size_t)n + 1);
    if (!d)
    {
        fclose(f);
        printf("the log %s is too large to replay\n", path);
        return;
    }
    n    = (long)fread(d, 1, (size_t)n, f);
    from = AdmReplayFrom(d, n, lines, &cut);
    if (cut)
    {
        long p;
        for (p = 0; p < from; p++) skipped += d[p] == '\n';
        printf("-- %d earlier line(s) in %s are not shown; \"watch all\" shows the whole file, "
               "older logs are %s.1 to .%d\n", skipped, path, path, SRV_LOG_KEEP);
    }
    fwrite(d + from, 1, (size_t)(n - from), stdout);
    free(d);
    pos = n;
    id  = AdmFileId(f);
    printf("-- live from %s. Press Enter to stop.\n", path);
    fflush(stdout);

    while (!AdmEnterPressed())
    {
        char  buf[16384];
        long  got;
        FILE* nf = SrvShareOpen(path, 0);
        if (nf)
        {
            const unsigned long long nid = AdmFileId(nf);
            if (nid != 0 && nid != id)
            {
                /* Whatever the old file got after the last read. */
                fseek(f, pos, SEEK_SET);
                while ((got = (long)fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, (size_t)got, stdout);
                fclose(f);
                f   = nf;
                id  = nid;
                pos = 0;
            }
            else
            {
                fclose(nf);
            }
        }
        fseek(f, pos, SEEK_SET);
        while ((got = (long)fread(buf, 1, sizeof(buf), f)) > 0)
        {
            fwrite(buf, 1, (size_t)got, stdout);
            pos += got;
        }
        fflush(stdout);
    }
    fclose(f);
}

/* watch, watch all, watch N. */
static void AdmWatchCmd(ShSock s, const struct sockaddr_in* to, const char* arg)
{
    char path[1100];
    int  lines = -1;
    while (*arg == ' ') arg++;
    if (!strcmp(arg, "all")) lines = 0;
    else if (*arg >= '0' && *arg <= '9') lines = atoi(arg) > 0 ? atoi(arg) : 1;
    if (AdmLogPath(s, to, path, (int)sizeof(path)))
        AdmWatchFile(path, lines);
    else
        AdmWatch(s, to);
}

/* One command to the running server, its answer kept instead of printed. 0
 * when nobody answered. */
static int AdmAsk(ShSock s, const struct sockaddr_in* to, const char* cmd, char* out, int cap, int waitMs)
{
    fd_set         rd;
    struct timeval tv;
    int            n;
    out[0] = '\0';
    sendto(s, cmd, strlen(cmd), 0, (const struct sockaddr*)to, (ShSockLen)sizeof(*to));
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    tv.tv_sec  = waitMs / 1000;
    tv.tv_usec = (waitMs % 1000) * 1000;
    if (select((int)s + 1, &rd, NULL, NULL, &tv) <= 0) return 0;
    /* Windows reports a closed port here as a failed read, not as silence. */
    n = (int)recv(s, out, cap - 1, 0);
    if (n <= 0) return 0;
    out[n] = '\0';
    return 1;
}

/* The release's version.txt, read now and waited for. */
static int UpdFetchNow(UpdInfo* out, int maxSeconds, int quiet)
{
    char   url[360], path[1140];
    UpdJob j;
    int    code = -1, ok;

    if (!g_updUrl[0])
    {
        if (!quiet) printf("update_url in %s is not an http(s) link, so there is nowhere to look.\n", g_cfgPath);
        return 0;
    }
    snprintf(url, sizeof(url), "%s/version.txt", g_updUrl);
    /* Its own file: the serving process may be writing sh_master.latest. */
#if defined(_WIN32)
    snprintf(path, sizeof(path), "%s.%ld", g_updLatestPath, (long)GetCurrentProcessId());
#else
    snprintf(path, sizeof(path), "%s.%ld", g_updLatestPath, (long)getpid());
#endif
    memset(&j, 0, sizeof(j));
    if (!UpdCurlStart(&j, url, path, maxSeconds))
    {
        if (!quiet) printf("curl could not be started, and it is what looks for updates.\n");
        return 0;
    }
    UpdJobDone(&j, 1, &code);
    ok = code == 0 && UpdReadInfo(path, out);
    remove(path);
    if (!ok && !quiet) printf("Could not read %s (%s).\n", url, code == 0 ? "no version in it" : UpdCurlWhy(code));
    return ok;
}

/* Puts the release's build for this machine in place of this program's file.
 * The file it replaces stays beside it as .old. */
static int UpdInstall(const UpdInfo* in)
{
    char        url[400], fresh[1040], old[1040], num[16];
    const char* argv[4];
    UpdJob      j;
    int         code = -1;

    if (!SRV_UPDATE_ASSET[0])
    {
        printf("The release holds no ready-made server for this kind of machine. Update with install-server.sh\n"
               "from the new SHOnline-server.zip: it builds the server here.\n");
        return 0;
    }
    if (!g_exePath[0])
    {
        printf("This program cannot tell which file it was started from, so it cannot replace it.\n"
               "Start it by its full path and try again.\n");
        return 0;
    }
    snprintf(url, sizeof(url), "%s/%s", g_updUrl, SRV_UPDATE_ASSET);
    snprintf(fresh, sizeof(fresh), "%s.new", g_exePath);
    snprintf(old, sizeof(old), "%s.old", g_exePath);

    printf("Downloading version %d ...\n", in->version);
    fflush(stdout);
    memset(&j, 0, sizeof(j));
    if (!UpdCurlStart(&j, url, fresh, 600))
    {
        printf("curl could not be started. Nothing was changed.\n");
        return 0;
    }
    UpdJobDone(&j, 1, &code);
    if (code != 0)
    {
        printf("The download failed (%s). Nothing was changed.\n", UpdCurlWhy(code));
        remove(fresh);
        return 0;
    }
#if !defined(_WIN32)
    chmod(fresh, 0755);
#endif
    /* The download has to start on this machine and be the build version.txt
     * named. A release caught halfway through being replaced, or a build this
     * system cannot run, stops here with the working server untouched. */
    snprintf(num, sizeof(num), "%d", in->version);
    argv[0] = fresh;
    argv[1] = "--is-version";
    argv[2] = num;
    argv[3] = NULL;
    memset(&j, 0, sizeof(j));
    code = -1;
    if (UpdJobStart(&j, argv)) UpdJobDone(&j, 1, &code);
    if (code != 0)
    {
        printf("The download does not run on this machine, or is not version %d yet (the release may be in the\n"
               "middle of being replaced: try again in a few minutes). Nothing was changed.\n", in->version);
        remove(fresh);
        return 0;
    }
#if defined(_WIN32)
    /* A running program can be renamed, not overwritten. */
    if (!MoveFileExA(g_exePath, old, MOVEFILE_REPLACE_EXISTING))
    {
        printf("Could not move %s aside (error %lu). If a server from before the last update is still\n"
               "running, restart it first. Nothing was changed.\n", g_exePath, (unsigned long)GetLastError());
        remove(fresh);
        return 0;
    }
    if (!MoveFileExA(fresh, g_exePath, 0))
    {
        printf("Could not put the new server in place (error %lu). The old one was put back.\n",
               (unsigned long)GetLastError());
        MoveFileExA(old, g_exePath, 0);
        remove(fresh);
        return 0;
    }
#else
    remove(old);
    if (link(g_exePath, old) != 0)
    {
        /* A filesystem without hard links: the update goes on with no spare copy. */
        old[0] = '\0';
    }
    if (rename(fresh, g_exePath) != 0)
    {
        printf("Could not replace %s (%s). Nothing was changed.\n", g_exePath, strerror(errno));
        remove(fresh);
        return 0;
    }
#endif
    printf("Installed version %d as %s\n", in->version, g_exePath);
    if (old[0]) printf("The server it replaced is kept as %s\n", old);
    return 1;
}

/* Becomes the program on disk, on systems that can; elsewhere returns the code
 * that asks whatever started this server to start it again. */
static int UpdStartAgain(char** argv)
{
#if defined(_WIN32)
    (void)argv;
#else
    if (g_exePath[0])
    {
        int fd;
        fflush(NULL);
        /* The server that takes over must not ask about updates at its start:
         * nobody may be at the keyboard of a restart. */
        setenv("SH_MASTER_RESTARTED", "1", 1);
        for (fd = 3; fd < 1024; fd++) close(fd);
        execv(g_exePath, argv);
        fprintf(stderr, "could not start %s again: %s\n", g_exePath, strerror(errno));
    }
#endif
    return SRV_EXIT_RESTART;
}

static int UpdAtKeyboard(void)
{
#if defined(_WIN32)
    /* Not _isatty: that is also true of NUL, which is where a service wrapper
     * points both, and the question would then wait for a key nobody can press. */
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) &&
           GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode);
#else
    return isatty(0) && isatty(1);
#endif
}

/* One answer from whoever is at the keyboard, as a lower case letter; 0 when
 * the time runs out. */
static int UpdAskKey(int seconds)
{
#if defined(_WIN32)
    const unsigned int end = SrvMillis() + (unsigned int)seconds * 1000u;
    DWORD              mode;
    if (!GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode))
    {
        /* A script's pipe, or nothing at all: _kbhit only ever sees a real
         * keyboard and would sit out the whole wait. */
        char line[64];
        if (!fgets(line, sizeof(line), stdin))
        {
            printf("\n");
            return 0;
        }
        return tolower((unsigned char)line[0]);
    }
    while ((int)(end - SrvMillis()) > 0)
    {
        if (_kbhit())
        {
            const int c = _getch();
            if (c == 0 || c == 0xE0) /* arrow and function keys arrive as two */
            {
                _getch();
                continue;
            }
            printf("%c\n", isprint(c) ? c : ' ');
            return tolower(c);
        }
        Sleep(50);
    }
    printf("\n");
    return 0;
#else
    fd_set         rd;
    struct timeval tv;
    char           line[64];
    const char*    p = line;
    FD_ZERO(&rd);
    FD_SET(0, &rd);
    tv.tv_sec  = seconds;
    tv.tv_usec = 0;
    if (select(1, &rd, NULL, NULL, &tv) <= 0 || !fgets(line, sizeof(line), stdin))
    {
        printf("\n");
        return 0;
    }
    while (*p == ' ') p++;
    return tolower((unsigned char)*p);
#endif
}

/* --check-update: says what the release holds. 10 = it is newer than this. */
static int UpdCheckOnly(void)
{
    UpdInfo in;
    printf("This server: %s\n", UpdVersionText());
    if (!UpdFetchNow(&in, 20, 0)) return 1;
    printf("%s holds version %d (built %s, protocol v%d).\n", g_updUrl, in.version, in.built, in.proto);
    if (SRV_VERSION_NUM == 0)
    {
        printf("A local build has no number to compare with it.\n");
        return 0;
    }
    if (in.version <= SRV_VERSION_NUM)
    {
        printf("This is the newest.\n");
        return 0;
    }
    printf("A newer server is available. sh_master --update installs it.\n");
    return 10;
}

/* --update, and "update" typed in the console: look, ask, install, then offer
 * to restart the server that is running, which still runs the old file. */
static int UpdManual(int yes, ShSock s, const struct sockaddr_in* to)
{
    static char reply[ADM_REPLY_MAX + 1];
    UpdInfo     in;

    printf("This server: %s\nLooking at %s ...\n", UpdVersionText(), g_updUrl);
    fflush(stdout);
    if (!UpdFetchNow(&in, 20, 0)) return 1;
    if (SRV_VERSION_NUM > 0 && in.version <= SRV_VERSION_NUM)
    {
        printf("Version %d is the newest. Nothing to do.\n", SRV_VERSION_NUM);
        return 0;
    }
    printf("Version %d is available (built %s).\n", in.version, in.built);
    if (in.proto > 0 && in.proto != SHNET_PROTO_VER)
    {
        printf("It speaks protocol v%d and this server v%d: players on the newest game need it to join.\n",
               in.proto, SHNET_PROTO_VER);
    }
    if (!yes)
    {
        if (SRV_VERSION_NUM > 0) printf("Install it now? Type Y or N%s: ", SRV_KEY_HINT);
        else printf("This is a local build without a version number. Replace it with the release's build?\n"
                    "Type Y or N%s: ", SRV_KEY_HINT);
        fflush(stdout);
        if (UpdAskKey(120) != 'y')
        {
            printf("Nothing was changed.\n");
            return 0;
        }
    }
    if (!UpdInstall(&in)) return 1;

    if (!AdmAsk(s, to, "players", reply, (int)sizeof(reply), 1500))
    {
        printf("No server is running on admin port %u. The new version is what starts next time.\n",
               (unsigned)g_adminPort);
        return 0;
    }
    if (!yes)
    {
        printf("The server that is running still runs the old version. Restart it now? Anyone playing gets a\n"
               "30 second warning first. Type Y or N%s: ", SRV_KEY_HINT);
        fflush(stdout);
        if (UpdAskKey(120) != 'y')
        {
            printf("Not restarted. The new version is what starts next time (restart, in the console, does it).\n");
            return 0;
        }
    }
    if (!AdmAsk(s, to, "restart 30", reply, (int)sizeof(reply), 3000))
    {
        printf("The server did not answer. Restart it yourself to run the new version.\n");
        return 1;
    }
    if (!strncmp(reply, "unknown command", 15))
    {
        printf("The server that is running is too old to restart itself. Restart it yourself to run the new\n"
               "version (systemctl restart sh1pc, or close its window and start it again).\n");
        return 0;
    }
    fputs(reply, stdout);
    return 0;
}

/* A server started by hand in a window: look before serving, and ask. No
 * answer counts as "not now", so an unattended start that happens to have a
 * terminal is held up half a minute at most. Does not return when the new
 * version takes over. */
static void UpdStartupAsk(char** argv)
{
    UpdInfo in;
    int     key;

    if (!UpdEnabled() || getenv("SH_MASTER_RESTARTED") || !UpdAtKeyboard()) return;
    /* Said out loud: with no way out to the internet this is a wait of a few
     * seconds before the server opens, and a silent one looks like a hang. */
    printf("Looking for a newer server ...\n");
    fflush(stdout);
    if (!UpdFetchNow(&in, 6, 1) || in.version <= SRV_VERSION_NUM) return;

    printf("\nA newer server is available: version %d (built %s). This is version %d.\n", in.version, in.built,
           SRV_VERSION_NUM);
    if (in.proto > 0 && in.proto != SHNET_PROTO_VER)
    {
        printf("It speaks protocol v%d and this server v%d: players on the newest game need it to join.\n",
               in.proto, SHNET_PROTO_VER);
    }
    printf("  Y  update now\n"
           "  N  not now\n"
           "  A  never ask again\n"
           "Type Y, N or A%s (30 seconds, then not now): ", SRV_KEY_HINT);
    fflush(stdout);
    key = UpdAskKey(30);
    if (key == 'a')
    {
        g_updOn = 0;
        if (UpdCfgSet("update_check", "off"))
            printf("Update checks are off. update_check=ask in %s turns them back on, and sh_master --update\n"
                   "still updates whenever you ask.\n\n", g_cfgPath);
        else
            printf("Update checks are off for this run. %s could not be written: set update_check=off there\n"
                   "to keep it.\n\n", g_cfgPath);
        return;
    }
    if (key != 'y')
    {
        printf("Not now. The server starts as it is.\n\n");
        return;
    }
    if (!UpdInstall(&in))
    {
        printf("The server starts as it is.\n\n");
        return;
    }
#if defined(_WIN32)
    printf("Start the server again to run it (Start-Server.bat does that by itself).\n");
#else
    printf("Starting it ...\n\n");
#endif
    fflush(stdout);
    exit(UpdStartAgain(argv));
}

static int AdmClient(const char* oneCmd, const char* watchArg, int update)
{
    static char        reply[4096];
    struct sockaddr_in to;
    ShSock             s;
    char               line[1024];
#if defined(_WIN32)
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    memset(&to, 0, sizeof(to));
    to.sin_family      = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port        = htons(g_adminPort);
    /* Installing is done here, by whoever is typing, and never by the server
     * that is serving: see "Version and updates". */
    if (update || (oneCmd && !strcmp(oneCmd, "update")))
    {
        return UpdManual(update > 1, s, &to);
    }
    if (oneCmd)
    {
        return AdmSendOne(s, &to, oneCmd) ? 0 : 1;
    }
    if (watchArg)
    {
        AdmWatchCmd(s, &to, watchArg);
        return 0;
    }
    printf("Silent Hill Online server console. Type help for commands, quit to leave.\n");
    /* A server from before versions answers "unknown command", and nothing shows. */
    if (AdmAsk(s, &to, "version", reply, (int)sizeof(reply), 1500))
    {
        const char* at = strstr(reply, "update: version ");
        if (at)
        {
            printf("%.*s\n", (int)strcspn(at, "\n"), at);
        }
    }
    for (;;)
    {
        printf("> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        line[strcspn(line, "\r\n")] = '\0';
        if (!strcmp(line, "quit") || !strcmp(line, "exit")) break;
        if (!line[0]) continue;
        if (!strcmp(line, "update"))
        {
            UpdManual(0, s, &to);
            continue;
        }
        if (!strncmp(line, "watch", 5) && (line[5] == '\0' || line[5] == ' '))
        {
            AdmWatchCmd(s, &to, line + 5);
            continue;
        }
        AdmSendOne(s, &to, line);
    }
    return 0;
}
#endif /* !SH_MASTER_EMBED */

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int ShMaster_Serve(void);

#ifndef SH_MASTER_EMBED
static void SrvUsage(const char* argv0)
{
    printf("Silent Hill Online master server (protocol v%d)\n\n", SHNET_PROTO_VER);
    printf("  %s [options]\n\n", argv0);
    printf("  -p PORT      UDP port to listen on (default %d)\n", SHNET_DEFAULT_PORT);
    printf("  --ws PORT    also take browser players over WebSocket on TCP PORT\n");
    printf("               (behind a TLS proxy: browsers need wss://)\n");
    printf("  --admin PORT admin console port on 127.0.0.1 (default %d, 0 = off)\n", SHNET_DEFAULT_PORT + 3);
    printf("  --console    talk to the running server's admin console\n");
    printf("  --cmd TEXT   run one admin command on the running server (try help)\n");
    printf("  --watch [all | N]  the running server's log since it started, then live\n");
    printf("  --log FILE   write the log here (default sh_master.log beside the marker store)\n");
    printf("  --log-max MB rotate the log at this size (default 16; FILE.1 to .%d are kept)\n", SRV_LOG_KEEP);
    printf("  --no-log     no log file (the console's watch then shows only new events)\n");
    printf("  --version    which server this is\n");
    printf("  --check-update     say whether a newer server is out (exit code 10 when one is)\n");
    printf("  --update [--yes]   install the newest server and offer to restart the running one;\n");
    printf("               --yes asks nothing: it installs, warns the players and restarts\n");
    printf("  --no-update-check  do not look for new versions during this run\n");
    printf("               (sh_master.cfg beside the program holds update_check and update_url)\n");
    printf("  -n NAME      server name shown to players\n");
    printf("  -m TEXT      message of the day\n");
    printf("  -w WORD      require this password\n");
    printf("  -b ID        only admit clients whose build id is ID (repeatable)\n");
    printf("  --builds F   read allowed build ids from file F, one per line\n");
    printf("               (a client's id is logged on every join: \"build ...\")\n");
    printf("  -d FILE      marker store path (default memos.db)\n");
    printf("  --max N      maximum simultaneous players (default 512, up to 1024)\n");
    printf("  -i N         maximum players from one IP address (default %d)\n", SRV_MAX_PER_IP_DEFAULT);
    printf("  --no-ghosts  do not fan out positions\n");
    printf("  --no-memos   do not accept or serve messages\n");
    printf("  --no-deaths  do not accept or serve death markers\n");
    printf("  -v           log every query\n");
    printf("  -h           this text\n");
}

int main(int argc, char** argv)
{
    int         i;
    int         console   = 0;
    int         update    = 0;
    int         yes       = 0;
    int         checkOnly = 0;
    int         rc;
    const char* oneCmd    = NULL;
    const char* watchArg  = NULL;

    for (i = 1; i < argc; i++)
    {
        const char* a = argv[i];
        if (!strcmp(a, "-p") && i + 1 < argc)
        {
            g_port = (unsigned short)atoi(argv[++i]);
        }
        else if (!strcmp(a, "--version"))
        {
            printf("sh_master %s\n", UpdVersionText());
            return 0;
        }
        else if (!strcmp(a, "--is-version") && i + 1 < argc)
        {
            /* What an update runs the download with before trusting it. */
            return (SRV_VERSION_NUM > 0 && SRV_VERSION_NUM == atoi(argv[i + 1])) ? 0 : 1;
        }
        else if (!strcmp(a, "--update"))
        {
            update = 1;
        }
        else if (!strcmp(a, "--yes"))
        {
            yes = 1;
        }
        else if (!strcmp(a, "--check-update"))
        {
            checkOnly = 1;
        }
        else if (!strcmp(a, "--no-update-check"))
        {
            g_updNoCheck = 1;
        }
        else if (!strcmp(a, "--admin") && i + 1 < argc)
        {
            g_adminPort = (unsigned short)atoi(argv[++i]);
        }
        else if (!strcmp(a, "--console"))
        {
            console = 1;
        }
        else if (!strcmp(a, "--watch"))
        {
            watchArg = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : "";
        }
        else if (!strcmp(a, "--log") && i + 1 < argc)
        {
            snprintf(g_logPath, sizeof(g_logPath), "%s", argv[++i]);
        }
        else if (!strcmp(a, "--log-max") && i + 1 < argc)
        {
            const long mb = atol(argv[++i]);
            g_logMaxBytes = (mb > 0 ? mb : 1) * 1024L * 1024L;
        }
        else if (!strcmp(a, "--no-log"))
        {
            g_logOff = 1;
        }
        else if (!strcmp(a, "--cmd") && i + 1 < argc)
        {
            oneCmd = argv[++i];
        }
        else if (!strcmp(a, "--ws") && i + 1 < argc)
        {
            g_wsPort = (unsigned short)atoi(argv[++i]);
        }
        else if (!strcmp(a, "-n") && i + 1 < argc)
        {
            snprintf(g_serverName, sizeof(g_serverName), "%s", argv[++i]);
        }
        else if (!strcmp(a, "-m") && i + 1 < argc)
        {
            snprintf(g_motd, sizeof(g_motd), "%s", argv[++i]);
        }
        else if (!strcmp(a, "-w") && i + 1 < argc)
        {
            snprintf(g_password, sizeof(g_password), "%s", argv[++i]);
        }
        else if (!strcmp(a, "-i") && i + 1 < argc)
        {
            g_maxPerIp = atoi(argv[++i]);
            if (g_maxPerIp < 1)               g_maxPerIp = 1;
            if (g_maxPerIp > SRV_MAX_CLIENTS) g_maxPerIp = SRV_MAX_CLIENTS;
        }
        else if (!strcmp(a, "-b") && i + 1 < argc)
        {
            SrvAllowBuild(argv[++i]);
        }
        else if (!strcmp(a, "--builds") && i + 1 < argc)
        {
            SrvLoadBuildsFile(argv[++i]);
        }
        else if (!strcmp(a, "-d") && i + 1 < argc)
        {
            snprintf(g_dbPath, sizeof(g_dbPath), "%s", argv[++i]);
        }
        else if (!strcmp(a, "--max") && i + 1 < argc)
        {
            g_maxClients = atoi(argv[++i]);
            if (g_maxClients < 1)              g_maxClients = 1;
            if (g_maxClients > SRV_MAX_CLIENTS) g_maxClients = SRV_MAX_CLIENTS;
        }
        else if (!strcmp(a, "--no-ghosts")) g_featureFlags &= ~SHNET_SF_GHOSTS;
        else if (!strcmp(a, "--no-memos"))  g_featureFlags &= ~SHNET_SF_MEMOS;
        else if (!strcmp(a, "--no-deaths")) g_featureFlags &= ~SHNET_SF_DEATHS;
        else if (!strcmp(a, "-v"))          g_verbose = 1;
        else
        {
            SrvUsage(argv[0]);
            return (strcmp(a, "-h") && strcmp(a, "--help")) ? 1 : 0;
        }
    }

    UpdPathsInit(argv[0]);
    if (checkOnly)
    {
        UpdCfgLoad(0);
        return UpdCheckOnly();
    }
    if (console || oneCmd || watchArg || update)
    {
        UpdCfgLoad(0);
        return AdmClient(oneCmd, watchArg, update ? 1 + yes : 0);
    }
    UpdCfgLoad(1);
    UpdStartupAsk(argv);
    SrvSanitize(g_serverName, SHNET_SERVER_MAX);
    rc = ShMaster_Serve();
    return (rc == 0 && g_restartNow) ? UpdStartAgain(argv) : rc;
}
#endif /* !SH_MASTER_EMBED */

/* The server proper: everything is configured through the g_* globals (by main's
 * argument parsing, or by ShMaster_SetConfig when embedded in the client); this
 * binds the socket and serves until g_running clears. */
int ShMaster_Serve(void)
{
    struct sockaddr_in bindAddr;
    unsigned int       lastExpire = 0;

    /* Fresh every start: a restart invalidates outstanding cookies, which only
     * costs a client one extra CHALLENGE round trip. */
    SrvRandomBytes(g_cookieKey, (int)sizeof(g_cookieKey));

    g_memos = (Memo*)calloc(SRV_MAX_MEMOS, sizeof(Memo));
    if (!g_memos)
    {
        fprintf(stderr, "out of memory\n");
        return 1;
    }

#if defined(_WIN32)
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        {
            fprintf(stderr, "WSAStartup failed\n");
            return 1;
        }
    }
#endif

    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == SH_INVALID_SOCK)
    {
        fprintf(stderr, "socket() failed\n");
        return 1;
    }

    memset(&bindAddr, 0, sizeof(bindAddr));
    bindAddr.sin_family      = AF_INET;
    bindAddr.sin_addr.s_addr = INADDR_ANY;
    bindAddr.sin_port        = htons(g_port);
    if (bind(g_sock, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) != 0)
    {
        fprintf(stderr, "could not bind UDP port %u (already in use?)\n", (unsigned)g_port);
        return 1;
    }

    /* Non-blocking: the receive loop below drains until the socket is empty,
     * and on a blocking socket that last read parks the whole server between
     * datagrams, which stops the snapshot fan-out running at all. */
#if defined(_WIN32)
    {
        u_long nb = 1;
        ioctlsocket(g_sock, FIONBIO, &nb);
    }
#else
    {
        int fl = fcntl(g_sock, F_GETFL, 0);
        fcntl(g_sock, F_SETFL, fl | O_NONBLOCK);
    }
#endif

#if defined(_WIN32)
    {
        /* An ICMP port-unreachable from a client that just quit otherwise
         * latches recvfrom into a permanent WSAECONNRESET. */
        BOOL  b   = FALSE;
        DWORD ret = 0;
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
        WSAIoctl(g_sock, SIO_UDP_CONNRESET, &b, sizeof(b), NULL, 0, &ret, NULL, NULL);
    }
#endif

#ifndef SH_MASTER_EMBED
    if (g_wsPort && !WsListen(g_wsPort))
    {
        fprintf(stderr, "could not listen on TCP port %u for WebSocket clients\n", (unsigned)g_wsPort);
        return 1;
    }
    {
        int i;
        for (i = 0; i < WS_MAX_CONNS; i++) g_ws[i].fd = SH_INVALID_SOCK;
    }
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN); /* a browser tab closing mid-send */
#endif
    signal(SIGINT, SrvOnSignal);
#ifdef SIGTERM
    signal(SIGTERM, SrvOnSignal);
#endif
#endif

#ifndef SH_MASTER_EMBED
    SrvLogInit();
    if (SRV_VERSION_NUM > 0)
        SrvLog("%s (version %d, protocol v%d, log %s)", SRV_LOG_START, SRV_VERSION_NUM, SHNET_PROTO_VER,
               g_logFile ? g_logAbs : "off");
    else
        SrvLog("%s (local build, protocol v%d, log %s)", SRV_LOG_START, SHNET_PROTO_VER,
               g_logFile ? g_logAbs : "off");
    if (g_cfgCreated) SrvLog("settings file written: %s (update_check, update_url)", g_cfgPath);
    if (g_cfgUrlBad)
        SrvLog("update_url in %s is not an http(s) link: update checks are off until it is fixed", g_cfgPath);
#endif
    SrvLoadDb();
    SrvTokKeyInit();
    SrvLoadVotes();
    SrvLoadScores();
    SrvPurgeExpired();
    g_lastSaveMs = SrvMillis();
    g_startUnix  = (long)time(NULL);
#ifndef SH_MASTER_EMBED
    AdmLoadBans();
    AdmKeyLoad();
    if (g_adminPort && !AdmListen())
    {
        SrvLog("admin console unavailable: 127.0.0.1:%u is in use", (unsigned)g_adminPort);
    }
#endif

    SrvLog("\"%s\" listening on UDP %u  (max %d players, %d per address%s%s%s%s)",
           g_serverName, (unsigned)g_port, g_maxClients, g_maxPerIp,
           g_password[0] ? ", password" : "",
           (g_featureFlags & SHNET_SF_GHOSTS) ? "" : ", no ghosts",
           (g_featureFlags & SHNET_SF_MEMOS)  ? "" : ", no memos",
           (g_featureFlags & SHNET_SF_DEATHS) ? "" : ", no deaths");
#ifndef SH_MASTER_EMBED
    if (g_wsListen != SH_INVALID_SOCK)
    {
        SrvLog("browser players: WebSocket on TCP %u", (unsigned)g_wsPort);
    }
#endif

    while (g_running)
    {
        fd_set          rd, wr;
        struct timeval  tv;
        unsigned int    now;
        ShSock          maxFd = g_sock;
        int             ready;

        FD_ZERO(&rd);
        FD_ZERO(&wr);
        FD_SET(g_sock, &rd);
#ifndef SH_MASTER_EMBED
        WsFdSets(&rd, &wr, &maxFd);
        if (g_adminSock != SH_INVALID_SOCK)
        {
            FD_SET(g_adminSock, &rd);
            if (g_adminSock > maxFd) maxFd = g_adminSock;
        }
#endif
        tv.tv_sec  = 0;
        tv.tv_usec = 20000;

        ready = select((int)maxFd + 1, &rd, &wr, NULL, &tv) > 0;
#ifndef SH_MASTER_EMBED
        if (ready)
        {
            WsService(&rd, &wr, SrvMillis());
            if (g_adminSock != SH_INVALID_SOCK && FD_ISSET(g_adminSock, &rd))
            {
                AdmService();
            }
        }
#endif
        if (ready && FD_ISSET(g_sock, &rd))
        {
            int budget;
            for (budget = 0; budget < SRV_RX_PER_PASS; budget++)
            {
                shn_u8             buf[SHNET_MTU];
                struct sockaddr_in from;
                ShSockLen          flen = (ShSockLen)sizeof(from);
                int                n;

                n = (int)recvfrom(g_sock, (char*)buf, sizeof(buf), 0,
                                  (struct sockaddr*)&from, &flen);
                if (n <= 0)
                {
                    break;
                }
                memset(from.sin_zero, 0, sizeof(from.sin_zero));
                SrvDispatch(&from, buf, n);
            }
        }

        now = SrvMillis();
        SrvSendSnapshots(now);

        if (now - lastExpire >= 1000u)
        {
            static unsigned int s_lastPurge, s_lastNoise, s_lastStats;
            lastExpire = now;
            SrvExpire(now);
            if (!s_lastNoise) s_lastNoise = s_lastStats = now;
            if (now - s_lastNoise >= 60000u)
            {
                s_lastNoise = now;
                SrvNoiseTick();
            }
#ifndef SH_MASTER_EMBED
            if (now - s_lastStats >= 900000u)
            {
                s_lastStats = now;
                SrvStatsNote();
            }
#endif
            if (now - s_lastPurge >= 60000u)
            {
                s_lastPurge = now;
                SrvPurgeExpired();
            }
#ifndef SH_MASTER_EMBED
            WsExpire(now);
            UpdTick(now);
            if (g_restartArmed && (int)(now - g_restartAtMs) >= 0)
            {
                g_restartNow = 1;
                g_running    = 0;
            }
#endif
        }
        if (g_dbDirty && (now - g_lastSaveMs) >= SRV_SAVE_GAP_MS)
        {
            g_lastSaveMs = now;
            SrvSaveDb();
        }
    }

    SrvLog("shutting down");
    SrvSaveDb();
#ifndef SH_MASTER_EMBED
    if (g_logFile)
    {
        fclose(g_logFile);
        g_logFile = NULL;
    }
#endif
    SH_CLOSESOCK(g_sock);
#if defined(_WIN32)
    WSACleanup();
#endif
    free(g_memos);
    g_sock = SH_INVALID_SOCK;
    return 0;
}

#ifdef SH_MASTER_EMBED
/* Run inside the game as a co-op listen host. The relay's living-world extras
 * (ghosts, memos) stay idle because no one asks for them, and the empty db path
 * means it never touches the disk. ShMaster_Serve blocks on its own thread until
 * ShMaster_RequestStop clears g_running. */
void ShMaster_SetConfig(unsigned short port, int maxPlayers, const char* name)
{
    g_port = port ? port : SHNET_DEFAULT_PORT;
    if (maxPlayers > 0)
    {
        g_maxClients = maxPlayers;
        if (g_maxClients > SRV_MAX_CLIENTS) g_maxClients = SRV_MAX_CLIENTS;
    }
    if (name && name[0]) snprintf(g_serverName, sizeof(g_serverName), "%s", name);
    g_dbPath[0] = '\0';   /* no marker store on disk when embedded */
    /* Advertise only what this relay serves, so clients do not wait on ghost
     * snapshots or marker lists that will never come. */
    g_featureFlags &= ~(SHNET_SF_MEMOS | SHNET_SF_GHOSTS | SHNET_SF_MEMO2);
    g_running   = 1;
}

void ShMaster_RequestStop(void) { g_running = 0; }

int ShMaster_Running(void) { return g_running && g_sock != SH_INVALID_SOCK; }
#endif
