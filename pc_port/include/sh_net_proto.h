/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sh_net_proto.h - Silent Hill Online wire protocol, version 1.
 *
 * THE CONTRACT between the game client (pc_port/src/net) and the master server
 * (online_server/sh_master.c). Both compile this file verbatim; it is the one
 * place either side may learn the byte layout, so it deliberately includes
 * nothing at all — not even <stdint.h>, which cannot be pulled into a
 * translation unit that also sees the decomp's own u8/u32 typedefs.
 *
 * Transport is UDP. Every field is written through the ShnPut / ShnGet helpers
 * below rather than by casting a struct over the buffer: the client is built by
 * MinGW for x86-64 and the server may be built by anything, and a struct laid
 * over a datagram is a promise about padding and alignment that neither
 * compiler made.
 *
 * Byte order is LITTLE-ENDIAN on the wire, chosen because every machine that
 * will ever run either end is little-endian and the helpers make the choice
 * free. The helpers are endian-agnostic, so a big-endian build (the port has
 * PS3/360/N64 branches) interoperates without a #ifdef.
 *
 * Datagrams are capped at SHNET_MTU so nothing this protocol emits can be
 * fragmented by a home router; anything larger (a full roster, a busy map's
 * memo list) is paged across several datagrams instead.
 *
 * RELIABILITY: there is none, by design. STATE and SNAPSHOT are pure
 * fire-and-forget — a dropped position update is corrected 100ms later. The
 * handful of messages that DO matter (HELLO, MEMO_PLACE, MEMO_QUERY,
 * ROSTER_REQ) are re-sent by the client on a timer until the matching reply
 * arrives, which is the whole reliability layer and is enough for a protocol
 * with no ordering requirements.
 */
#ifndef SH_NET_PROTO_H
#define SH_NET_PROTO_H

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed-width aliases. Spelled out rather than taken from <stdint.h> so this
 * header stays includable from a decomp TU (whose own u8/u16/u32 would collide
 * with a system header's). The static assert below is the only guarantee
 * needed: every target is a 8/16/32 machine for these three widths. */
typedef unsigned char  shn_u8;
typedef unsigned short shn_u16;
typedef unsigned int   shn_u32;
typedef signed char    shn_s8;
typedef short          shn_s16;
typedef int            shn_s32;

/* GCC's -Wunused-function fires on a static helper no TU happens to call, and
 * every TU that includes this header uses a different subset. `static inline`
 * with the unused attribute keeps internal linkage without the noise. */
#if defined(__GNUC__)
#define SHN_FN static __inline__ __attribute__((unused))
#else
#define SHN_FN static
#endif

typedef char shn_static_assert_widths[
    (sizeof(shn_u8) == 1 && sizeof(shn_u16) == 2 && sizeof(shn_u32) == 4) ? 1 : -1];

#define SHNET_PROTO_VER   1
#define SHNET_MAGIC0      'S'
#define SHNET_MAGIC1      'H'
#define SHNET_MAGIC2      'O'
#define SHNET_MAGIC3      '1'

/* Payload cap. 1200 keeps the IP datagram under the 1280-byte floor every
 * IPv6 path must carry and well under a 1500-byte Ethernet MTU with room for
 * a PPPoE or VPN header, so nothing here is ever fragmented. */
#define SHNET_MTU         1200
#define SHNET_HDR_SIZE    12
#define SHNET_MAX_PAYLOAD (SHNET_MTU - SHNET_HDR_SIZE)

#define SHNET_DEFAULT_PORT 27888

#define SHNET_NAME_MAX     24   /* including the NUL */
#define SHNET_BUILD_MAX    24
/* The build id players must share to be in one room (server rooms, Steam
 * lobbies, Join by IP). One tag for every platform of a release, so a phone
 * can join a PC: the executable's hash differed per platform, and on Android
 * was the system's own app_process. Bump it whenever the co-op wire format or
 * the shared game logic changes in a way the previous build cannot follow. */
#define SHNET_COOP_BUILD   "coop-2026-12-07"

/* SHNET_MSG_S_NPC kinds. Not host-only: every player shares the monsters it
 * runs (sh_net_npc.c), so these ride the one type the room server relays
 * from anyone. */
#define SHNET_NPC_SNAP 1
#define SHNET_NPC_ATK  2
#define SHNET_NPC_RELEASE 3 /* map, u32 row mask: these are no longer mine (a room load) */
#define SHNET_SERVER_MAX   32
#define SHNET_MOTD_MAX     128
#define SHNET_REJECT_MAX   96
#define SHNET_EVENT_MAX    96

/* Upper bounds the server enforces on memo template indices. The tables live
 * in sh_net_memo.c and are append-only; it asserts it stays under these. */
#define SHNET_MEMO_PHRASE_MAX 64
#define SHNET_MEMO_WORD_MAX   256
#define SHNET_MEMO_NONE       0xFFFF /* second half of a memo left empty */

/* A message's word may be typed instead of picked (servers with
 * SHNET_SF_MEMO2). wordA is then SHNET_MEMO_NONE and the text travels beside
 * it: printable ASCII, slur-masked on both ends, this long with its NUL. */
#define SHNET_MEMO_TEXT_MAX   32

/* How long a message stays where it was left, and what each like adds. The
 * server's rule; here so the game can say it in the same numbers. */
#define SHNET_MEMO_LIFE_S     (7L * 86400L)
#define SHNET_MEMO_LIKE_S     86400L

/* World coordinates any sane pose stays within (Q19.12, +-2048 m). */
#define SHNET_COORD_MAX    (2048 << 12)

/* ------------------------------------------------------------------ */
/* Message types                                                       */
/* ------------------------------------------------------------------ */
enum
{
    SHNET_MSG_HELLO      = 0x01, /* C->S  join / reconnect */
    SHNET_MSG_WELCOME    = 0x02, /* S->C  accepted, here is your session */
    SHNET_MSG_PING       = 0x03, /* C->S  u32 client ms [, u32 last round trip ms] */
    SHNET_MSG_PONG       = 0x04, /* S->C */
    SHNET_MSG_BYE        = 0x05, /* C->S  clean disconnect */
    SHNET_MSG_REJECT     = 0x06, /* S->C  refused, with a reason */
    SHNET_MSG_CHALLENGE  = 0x07, /* S->C  echo this cookie in your HELLO (u32) */

    SHNET_MSG_STATE      = 0x10, /* C->S  this player's position, ~10Hz */
    SHNET_MSG_SNAPSHOT   = 0x11, /* S->C  everyone else on this map, ~10Hz */

    SHNET_MSG_ROSTER_REQ = 0x20, /* C->S  who is online (for the player list) */
    SHNET_MSG_ROSTER     = 0x21, /* S->C  one page of the roster */

    SHNET_MSG_MEMO_PLACE = 0x30, /* C->S  leave a message / death marker */
    SHNET_MSG_MEMO_QUERY = 0x31, /* C->S  what is on this map */
    SHNET_MSG_MEMO_LIST  = 0x32, /* S->C  one page of markers */
    SHNET_MSG_MEMO_RATE  = 0x33, /* C->S  +1 / -1 on someone's memo */
    SHNET_MSG_MEMO_ACK   = 0x34, /* S->C  your placement landed, here is its id */

    SHNET_MSG_CHAT_SAY   = 0x35, /* C->S  a line the player typed (scope + text) */
    SHNET_MSG_CHAT_MSG   = 0x36, /* S->C  a line to show (scope + sender + text) */

    SHNET_MSG_MEMO_GONE  = 0x37, /* S->C  a marker left the map: u32 id, u8 map, u8 SHNET_GONE_*, u16 pad
                                  *       (clients that send SHNET_CAP_MEMO2) */
    SHNET_MSG_ADMIN      = 0x38, /* C->S  u8 SHNET_ADMIN_*, u8 pad, u16 pad, u32 arg, u32 proof lo, u32 proof hi
                                  *       (ShnAdminProof); answered with an EVENT */

    SHNET_MSG_EVENT      = 0x40, /* S->C  a line for the toast feed */

    /* ---- Session messages ----
     * Peer to peer between the members of a Steam lobby, NOT to the master
     * server. They travel on the Steam relay (sh_net_steam.c) rather than the
     * UDP socket, but they carry the same header and go through the same
     * ShnPut/ShnGet helpers, so one parser covers both and a co-op message
     * added later is just another type in this range. */
    SHNET_MSG_S_HELLO    = 0x50, /* P2P  I am here, this is my name and map */
    SHNET_MSG_S_PING     = 0x51,
    SHNET_MSG_S_PONG     = 0x52,
    SHNET_MSG_S_BYE      = 0x53,
    SHNET_MSG_S_POS      = 0x54, /* P2P  my position/anim this tick (co-op presence) */
    SHNET_MSG_S_WORLD    = 0x55, /* P2P  host -> guests: boot into this map (u8 map, u8 flags, u16 n, n bytes of the host's savegame) */
    SHNET_MSG_S_ITEM     = 0x56, /* P2P  I picked this up; everyone gets it too */
    SHNET_MSG_S_DAMAGE   = 0x57, /* P2P  I hit YOU: apply this damage to yourself (friendly fire) */
    SHNET_MSG_S_KICK     = 0x58, /* P2P  host -> member: you have been removed */
    SHNET_MSG_S_NPC_SNAP = 0x59, /* P2P  host -> all: the monsters it runs (sh_net_npc.c) */
    SHNET_MSG_S_NPC_HIT  = 0x5A, /* P2P  member -> host: I hit your monster */
    SHNET_MSG_S_NPC_ATK  = 0x5B, /* P2P  host -> member: your monster hit you */
    SHNET_MSG_S_WORLD_FL = 0x5C, /* P2P  host -> all: event flags + enemy states (the world's progress) */
    SHNET_MSG_S_FLAG_SET = 0x5D, /* P2P  member -> all: I took this pickup (event flag index) */
    SHNET_MSG_S_NPC      = 0x5F, /* P2P  any player -> all: first byte SHNET_NPC_*; the monsters it runs, or one of them hit you */
    SHNET_MSG_S_CTRL     = 0x5E, /* P2P  small game-control notes, first byte = SHNET_CTRL_* kind
                                  *      (pause, pause request, permissions, voice line, cutscene) */

    /* Co-op over a relay server (sh_master rooms). The transport the session layer
     * rides when it is NOT using Steam P2P: the host creates a room, guests join
     * by code or from a list, and the server forwards each member's traffic to
     * the rest of the room. A COOP_RELAY payload is itself one of the S_* messages
     * above, so the session's own wire format is reused unchanged inside it. */
    SHNET_MSG_ROOM_CREATE   = 0x60, /* C->S  open a room (u8 maxPlayers, name) */
    SHNET_MSG_ROOM_JOIN     = 0x61, /* C->S  join a room by code (u16 code) */
    SHNET_MSG_ROOM_LEAVE    = 0x62, /* C->S  leave the current room */
    SHNET_MSG_ROOM_LIST_REQ = 0x63, /* C->S  list open rooms */
    SHNET_MSG_ROOM_JOINED   = 0x64, /* S->C  you are in: your member id, code, host id, roster */
    SHNET_MSG_ROOM_ROSTER   = 0x65, /* S->C  the room roster changed */
    SHNET_MSG_ROOM_REJECT   = 0x66, /* S->C  create/join refused (reason) */
    SHNET_MSG_ROOM_LIST     = 0x67, /* S->C  one page of open rooms */
    SHNET_MSG_COOP_RELAY    = 0x68, /* C->S fromMe / S->C fromPeer: (u32 peerId, S_* payload) */
    SHNET_MSG_ROOM_KICK     = 0x69, /* C->S  room host removes a member (u32 playerId) */
    /* Living world invites: one player asks another, met as a ghost, into a
     * co-op room. C->S (u32 toId, u8 action, u8 pad, u16 code); the server
     * forwards it as S->C (u32 fromId, u8 action, u8 pad, u16 code, name).
     * An unknown toId comes back to the sender as SHNET_INV_GONE. */
    SHNET_MSG_INVITE        = 0x6A,

    /* Social (clients that send SHNET_CAP_SOCIAL). Every player has a tag for
     * the session, a 4-digit number the server hands out and keeps unique, so
     * "Harry#2048" names exactly one person. Commands find each other by it. */
    SHNET_MSG_LOOKUP      = 0x6B, /* C->S  u16 req, u16 pad, query[SHNET_QUERY_MAX] ("name" or "name#1234")
                                   * S->C  u16 req, u8 SHNET_LOOK_*, u8 matches, then one SHNET_LOOKUP_ENTRY */
    SHNET_MSG_WHISPER     = 0x6C, /* C->S  u32 to, text[SHNET_CHAT_MAX]
                                   * S->C  u32 other, u16 otherTag, u8 SHNET_PM_*, u8 SHNET_RF_*, u32 otherToken,
                                   *       name[SHNET_NAME_MAX] (the other party), text[SHNET_CHAT_MAX] */
    SHNET_MSG_REPORT      = 0x6D, /* C->S  u32 who, reason[SHNET_REPORT_MAX]; answered with an EVENT */
    SHNET_MSG_ROOM_BLOCKS = 0x6E, /* C->S  room host: u8 n, n x u32 address tokens it will not take in */

    /* The game modes' leaderboard. A score is a claim: the server never sees a
     * game, so it only refuses the impossible (SHNET_SCORE_* limits) and keeps
     * the name it knows the sender by. A server from before 2026-12-07 does
     * not answer these. */
    SHNET_MSG_SCORE_SUBMIT   = 0x70, /* C->S  u16 req, u8 mode (SHNET_MODE_*), u8 players, u32 seed, s32 score,
                                      *       s32 team, u32 seconds, u16 kills, u16 items, u16 areas, u16 flags,
                                      *       u32 settings hash */
    SHNET_MSG_SCORE_ACK      = 0x71, /* S->C  u16 req, u8 taken, u8 pad, u32 rank (1 = best), u32 total */
    SHNET_MSG_SCORE_LIST_REQ = 0x72, /* C->S  u16 req, u8 board (SHNET_BOARD_*), u8 page */
    SHNET_MSG_SCORE_LIST     = 0x73  /* S->C  u16 req, u8 board, u8 page, u8 more, u8 count, u32 total, then count x
                                      *       SHNET_SCORE_ENTRY: name[SHNET_NAME_MAX], s32 score, s32 team, u32 seed,
                                      *       u32 seconds, u8 players, u8 pad, u16 pad, u32 unix time */
};

#define SHNET_MODE_RANDOMIZER 1
#define SHNET_BOARD_ALL       0
#define SHNET_BOARD_WEEK      1
#define SHNET_SCORE_SUBMIT_LEN 32
#define SHNET_SCORE_ENTRY     (SHNET_NAME_MAX + 4 + 4 + 4 + 4 + 4 + 4)
#define SHNET_SCORES_PER_PAGE 10
/* What the randomizer can award: 100 a kill and 50 a pickup, less penalties. */
#define SHNET_SCORE_PER_KILL  100
#define SHNET_SCORE_PER_ITEM  50

#define SHNET_QUERY_MAX  (SHNET_NAME_MAX + 8)
#define SHNET_REPORT_MAX 120
#define SHNET_TAG_MIN    1000
#define SHNET_TAG_MAX    9999

/* HELLO's caps field (after uid). */
#define SHNET_CAP_SOCIAL   (1u << 0) /* reads tags/tokens, sends LOOKUP/WHISPER/REPORT */
#define SHNET_CAP_SPLIT_P2 (1u << 1) /* a split-screen Player 2 window: in rooms only, never named to others */
#define SHNET_CAP_MEMO2    (1u << 2) /* reads SHNET_MEMO_ENTRY_V2 lists and MEMO_GONE */

/* Why a marker left (MEMO_GONE). */
#define SHNET_GONE_EXPIRED 0 /* its days ran out */
#define SHNET_GONE_REMOVED 1 /* an admin took it down */
#define SHNET_GONE_RETIRED 2 /* its owner left a newer one, or the map was full */

/* ADMIN acts. */
#define SHNET_ADMIN_REMOVE 1 /* arg = marker id */
#define SHNET_ADMIN_KEY_MAX 64

/* Per-player flags in the social roster, chat, whisper and lookup entries. */
#define SHNET_RF_DUPNAME   (1u << 0) /* someone else online has this name: show the tag */
#define SHNET_RF_ROOMHOST  (1u << 1) /* hosts a co-op room */
#define SHNET_RF_INROOM    (1u << 2) /* in a co-op room (host or guest) */
#define SHNET_RF_SPLIT     (1u << 3) /* plays split screen with a Player 2 beside them */

/* LOOKUP answer. */
enum
{
    SHNET_LOOK_OK        = 0,
    SHNET_LOOK_NOTFOUND  = 1,
    SHNET_LOOK_AMBIGUOUS = 2, /* the name alone fits several: add the #tag */
    SHNET_LOOK_SELF      = 3
};
/* u32 id, u16 tag, u8 SHNET_RF_*, u8 map (0xFF none), u32 token, name, u16 room, u8 in room, u8 room max */
#define SHNET_LOOKUP_ENTRY (4 + 2 + 1 + 1 + 4 + SHNET_NAME_MAX + 2 + 1 + 1)

/* WHISPER direction, S->C. */
enum
{
    SHNET_PM_IN   = 0, /* from them to you */
    SHNET_PM_OUT  = 1, /* yours, delivered to them */
    SHNET_PM_GONE = 2  /* yours, not delivered: they left */
};

/* The social roster entry: SHNET_ROSTER_ENTRY, then u16 tag, u8 SHNET_RF_*, u8 pad, u32 token. The
 * roster header's last u16 carries the entry size when it is this one. */
#define SHNET_ROSTER_ENTRY_SOCIAL (36 + 8)

/* Global chat: one line per player per this long. The pieces one long message
 * is sent as count once (up to SHNET_CHAT_BURST lines, SHNET_CHAT_BURST_MS apart). */
#define SHNET_CHAT_GLOBAL_GAP_MS 10000
#define SHNET_CHAT_BURST         3
#define SHNET_CHAT_BURST_MS      1500

/* SHNET_MSG_INVITE actions. */
enum
{
    SHNET_INV_INVITE  = 1, /* come and play with me */
    SHNET_INV_CANCEL  = 2, /* never mind (withdrawn, or expired on either side) */
    SHNET_INV_ACCEPT  = 3, /* yes: open a room and tell me its code */
    SHNET_INV_DECLINE = 4, /* no */
    SHNET_INV_BUSY    = 5, /* already in a game or weighing another invite */
    SHNET_INV_JOIN    = 6, /* the room is open: join code `code` */
    SHNET_INV_GONE    = 7, /* server: that player is no longer here */
    SHNET_INV_SAVING  = 8, /* yes, but saving my own game first: keep the invite open */
    SHNET_INV_FULL    = 9  /* server: the inviter's game has no seat left (to both ends) */
};
/* INVITE's pad byte on ACCEPT and SAVING: seats wanted (2 = a split-screen
 * pair). The server holds that many seats in the inviter's room until the
 * guest arrives, cancels, or the hold runs out. On JOIN it says where the
 * host is: SHNET_INVJ_LOBBY = still in the lobby, not yet in a game. */
#define SHNET_INVJ_LOBBY 1
/* INVITE's pad byte on a CANCEL: why it was called off. */
#define SHNET_INVC_FULL  1 /* the inviter's game filled up before the answer */

/* Marker kinds. */
enum
{
    SHNET_MARK_MEMO  = 0, /* templated player message */
    SHNET_MARK_DEATH = 1, /* someone died here */
    SHNET_MARK_SAVE  = 2  /* someone saved here (a lit spot in the fog) */
};

/* STATE / SNAPSHOT player flag bits. */
enum
{
    SHNET_PF_ALIVE      = 1 << 0,
    SHNET_PF_FLASHLIGHT = 1 << 1,
    SHNET_PF_RUNNING    = 1 << 2,
    SHNET_PF_CUTSCENE   = 1 << 3, /* ghost hides: the player is not really "there" */
    SHNET_PF_AIMING     = 1 << 4,
    SHNET_PF_MENU       = 1 << 5,
    SHNET_PF_GCONSOLE   = 1 << 6, /* host only: guests may use the console and debug keys */
    SHNET_PF_FFIRE      = 1 << 7, /* accepts hits from other players (friendly fire is on) */
    SHNET_PF_COMBAT     = 1 << 8  /* a monster is on me, or just hit me: not a safe respawn spot */
};

/* WELCOME feature bits — a server can host ghosts without memos, etc. */
enum
{
    SHNET_SF_GHOSTS = 1 << 0,
    SHNET_SF_MEMOS  = 1 << 1,
    SHNET_SF_DEATHS = 1 << 2,
    SHNET_SF_EVENTS = 1 << 3,
    SHNET_SF_MEMO2  = 1 << 4  /* typed words, likes and dislikes, lifetimes, MEMO_GONE, ADMIN */
};

/* REJECT reasons. */
enum
{
    SHNET_REJ_VERSION  = 1,
    SHNET_REJ_FULL     = 2,
    SHNET_REJ_PASSWORD = 3,
    SHNET_REJ_BANNED   = 4,
    SHNET_REJ_NAME     = 5,
    SHNET_REJ_BUILD    = 6  /* build id not on the server's allow-list */
};

/* Chat scope. Also the value the U key cycles through. */
enum
{
    SHNET_CHAT_GLOBAL = 0, /* everyone connected to the server */
    SHNET_CHAT_GAME   = 1, /* everyone on the same map: "Level" chat */
    SHNET_CHAT_COOP   = 2, /* the co-op room only; rides SHNET_CTRL_CHAT inside the room, never CHAT_SAY */
    SHNET_CHAT_ALL    = 3  /* client view only: every channel at once */
};

#define SHNET_CHAT_MAX 160   /* max UTF-8 bytes of one chat line, incl. NUL */

/* EVENT kinds. */
enum
{
    SHNET_EV_JOIN   = 0,
    SHNET_EV_LEAVE  = 1,
    SHNET_EV_DEATH  = 2,
    SHNET_EV_SERVER = 3,
    SHNET_EV_MEMO   = 4
};

/* Entry sizes, so both ends page identically. */
#define SHNET_SNAP_ENTRY   24
#define SHNET_ROSTER_ENTRY 36
#define SHNET_MEMO_ENTRY   34
/* A list entry with the author's name after it (servers from 2026-10-21);
 * a client reads the name when the entries are that long. */
#define SHNET_MEMO_ENTRY_NAMED (SHNET_MEMO_ENTRY + SHNET_NAME_MAX)
/* What a client with SHNET_CAP_MEMO2 is sent: the named entry, then u16 likes,
 * u16 dislikes, s8 the reader's own vote (+1, -1, 0 none), u8 pad and the
 * typed word. Still one length for every entry of a datagram, which is how a
 * reader tells the three apart. */
#define SHNET_MEMO_ENTRY_V2    (SHNET_MEMO_ENTRY_NAMED + 6 + SHNET_MEMO_TEXT_MAX)
/* MEMO_PLACE: the fixed part, and with a typed word after it. */
#define SHNET_MEMO_PLACE_LEN      28
#define SHNET_MEMO_PLACE_LEN_TEXT (SHNET_MEMO_PLACE_LEN + SHNET_MEMO_TEXT_MAX)

#define SHNET_SNAP_MAX   ((SHNET_MAX_PAYLOAD - 8) / SHNET_SNAP_ENTRY)
#define SHNET_ROSTER_MAX ((SHNET_MAX_PAYLOAD - 8) / SHNET_ROSTER_ENTRY)
#define SHNET_MEMO_MAX   ((SHNET_MAX_PAYLOAD - 8) / SHNET_MEMO_ENTRY_NAMED)
#define SHNET_MEMO_V2_MAX ((SHNET_MAX_PAYLOAD - 8) / SHNET_MEMO_ENTRY_V2)

/* ------------------------------------------------------------------ */
/* Serialization primitives                                            */
/* ------------------------------------------------------------------ */
/* Cursor-style: every helper advances *off. The caller checks the final
 * offset against the buffer size once, rather than at every field. Callers
 * MUST size the buffer for the worst case before writing. */

SHN_FN void ShnPutU8(shn_u8* b, int* off, shn_u8 v)
{
    b[(*off)++] = v;
}

SHN_FN void ShnPutU16(shn_u8* b, int* off, shn_u16 v)
{
    b[(*off)++] = (shn_u8)(v & 0xFF);
    b[(*off)++] = (shn_u8)((v >> 8) & 0xFF);
}

SHN_FN void ShnPutU32(shn_u8* b, int* off, shn_u32 v)
{
    b[(*off)++] = (shn_u8)(v & 0xFF);
    b[(*off)++] = (shn_u8)((v >> 8) & 0xFF);
    b[(*off)++] = (shn_u8)((v >> 16) & 0xFF);
    b[(*off)++] = (shn_u8)((v >> 24) & 0xFF);
}

SHN_FN void ShnPutS32(shn_u8* b, int* off, shn_s32 v)
{
    ShnPutU32(b, off, (shn_u32)v);
}

SHN_FN void ShnPutS16(shn_u8* b, int* off, shn_s16 v)
{
    ShnPutU16(b, off, (shn_u16)v);
}

/* Fixed-width field, always exactly `cap` bytes on the wire, NUL padded and
 * NUL terminated. A short string does not shorten the datagram: fixed offsets
 * are what let a reader skip a field it does not care about. */
SHN_FN void ShnPutStr(shn_u8* b, int* off, const char* s, int cap)
{
    int i = 0;
    while (i < cap - 1 && s != 0 && s[i] != '\0')
    {
        b[*off + i] = (shn_u8)s[i];
        i++;
    }
    while (i < cap)
    {
        b[*off + i] = 0;
        i++;
    }
    *off += cap;
}

SHN_FN shn_u8 ShnGetU8(const shn_u8* b, int* off)
{
    return b[(*off)++];
}

SHN_FN shn_u16 ShnGetU16(const shn_u8* b, int* off)
{
    shn_u16 v = (shn_u16)(b[*off] | ((shn_u16)b[*off + 1] << 8));
    *off += 2;
    return v;
}

SHN_FN shn_u32 ShnGetU32(const shn_u8* b, int* off)
{
    shn_u32 v = (shn_u32)b[*off] | ((shn_u32)b[*off + 1] << 8) |
                ((shn_u32)b[*off + 2] << 16) | ((shn_u32)b[*off + 3] << 24);
    *off += 4;
    return v;
}

SHN_FN shn_s32 ShnGetS32(const shn_u8* b, int* off)
{
    return (shn_s32)ShnGetU32(b, off);
}

SHN_FN shn_s16 ShnGetS16(const shn_u8* b, int* off)
{
    return (shn_s16)ShnGetU16(b, off);
}

/* Reads `cap` wire bytes into a caller buffer of `outCap`, always NUL
 * terminating. The wire field is consumed in full even when the destination is
 * smaller, or every field after it would be read at the wrong offset. */
SHN_FN void ShnGetStr(const shn_u8* b, int* off, int cap, char* out, int outCap)
{
    int i;
    for (i = 0; i < cap; i++)
    {
        if (i < outCap - 1)
        {
            out[i] = (char)b[*off + i];
        }
    }
    if (outCap > 0)
    {
        out[(cap < outCap - 1) ? cap : outCap - 1] = '\0';
    }
    *off += cap;
}

/* ------------------------------------------------------------------ */
/* Header                                                              */
/* ------------------------------------------------------------------ */

SHN_FN void ShnPutHeader(shn_u8* b, shn_u8 type, shn_u16 payloadLen, shn_u32 session)
{
    int off = 0;
    ShnPutU8(b, &off, SHNET_MAGIC0);
    ShnPutU8(b, &off, SHNET_MAGIC1);
    ShnPutU8(b, &off, SHNET_MAGIC2);
    ShnPutU8(b, &off, SHNET_MAGIC3);
    ShnPutU8(b, &off, SHNET_PROTO_VER);
    ShnPutU8(b, &off, type);
    ShnPutU16(b, &off, payloadLen);
    ShnPutU32(b, &off, session);
}

/* Returns 1 and fills the out params when `b` is a well-formed datagram of
 * `len` bytes whose declared payload actually fits; 0 otherwise. A caller that
 * gets 0 must drop the packet without looking at any of it — this is the only
 * place a hostile datagram is filtered. */
SHN_FN int ShnParseHeader(const shn_u8* b, int len, shn_u8* outType,
                          shn_u16* outPayloadLen, shn_u32* outSession)
{
    int off = 4;
    if (len < SHNET_HDR_SIZE)
    {
        return 0;
    }
    if (b[0] != SHNET_MAGIC0 || b[1] != SHNET_MAGIC1 ||
        b[2] != SHNET_MAGIC2 || b[3] != SHNET_MAGIC3)
    {
        return 0;
    }
    if (ShnGetU8(b, &off) != SHNET_PROTO_VER)
    {
        return 0;
    }
    *outType       = ShnGetU8(b, &off);
    *outPayloadLen = ShnGetU16(b, &off);
    *outSession    = ShnGetU32(b, &off);
    if (*outPayloadLen > SHNET_MAX_PAYLOAD ||
        SHNET_HDR_SIZE + (int)*outPayloadLen > len)
    {
        return 0;
    }
    return 1;
}

/* Non-cryptographic. This exists so a private server can require a shared word
 * without either end linking a hash library, and to keep the plaintext off the
 * wire — it is NOT a defence against anyone who can watch the traffic. */
SHN_FN shn_u32 ShnHashPassword(const char* s)
{
    shn_u32 h = 2166136261u;
    if (s == 0)
    {
        return 0;
    }
    while (*s)
    {
        h ^= (shn_u8)*s++;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

/* Printable ASCII only, in place: anything a peer or server names (players,
 * rooms, servers, MOTD, chat) reaches the font, the UI and the log, and must
 * not carry control bytes, newlines or bytes the font has no glyph for. */
SHN_FN void ShnSanitizeText(char* s)
{
    if (s == 0) return;
    for (; *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c < 32 || c > 126) *s = '?';
    }
}

/* ------------------------------------------------------------------ */
/* Handshake                                                           */
/* ------------------------------------------------------------------ */

/* HELLO = ver u16, pad u8, chara u8, reconnect u32, name, build, proof u32,
 * cookie u32. A HELLO without the cookie field is an outdated client. The
 * server answers a HELLO whose cookie is not the one it would issue to that
 * address with a 16-byte CHALLENGE (smaller than the HELLO, so it cannot be
 * used to amplify), and allocates nothing until the cookie comes back, which
 * proves the sender really receives at the address it claims. */
/* Co-op peer messages own 0x50..0x5F; the relay forwards that whole range
 * (framing checked) so a new S_* type needs no server change. The ones that
 * change everyone's game may only come from the world's owner. */
/* SHNET_MSG_S_CTRL kinds (first payload byte). Host-only kinds are checked
 * by the receiver against the session host. */
enum
{
    SHNET_CTRL_PAUSE     = 1, /* host -> all: u8 paused */
    SHNET_CTRL_PAUSE_REQ = 2, /* member -> host: please pause */
    SHNET_CTRL_PERM      = 3, /* host -> all: u8 count, then {u64 id, u8 flags} */
    SHNET_CTRL_VOICE     = 4, /* member -> all: u8 chara, u8 line, u16 xaIdx */
    SHNET_CTRL_CUTSCENE  = 5, /* member -> all: u8 map, u8 row, s32 x,y,z, s16 rot (repeated while the scene runs) */
    SHNET_CTRL_DIE       = 6, /* member -> all: u8 map; I died in the alley (map0_s00), die with me */
    SHNET_CTRL_GATE      = 7, /* member -> all: u8 map, u8 row, u8 state (1 waiting at a story door, 2 went through, 3 host: come through with me,
                              * 4 the game moves me by this row, then s32 x,y,z where I stand: come if you stand with me) */
    SHNET_CTRL_SUMMON    = 8, /* host -> one: u64 target, u8 map, s32 x,y,z, s16 rot; come to me */
    SHNET_CTRL_RESTART   = 9, /* host -> all: u16 gen, u8 map, s_Savegame; I loaded a save, start from it with me */
    SHNET_CTRL_ITEM_USED = 10, /* member -> all: u8 item, u8 count; I used up this key item, drop yours too */
    SHNET_CTRL_CHAT      = 11, /* member -> all: a Coop chat line, NUL-terminated, at most SHNET_CHAT_MAX */
    SHNET_CTRL_RULES     = 14, /* host -> all: u8 damage, u8 health, in quarters (6 = 1.5x); then u8 sync consumables
                                *  (SHNET_SYNC_*), u8 keep items on death (SHNET_KEEP_*), and the host's six
                                *  consumable counts (SHNET_CONSUMABLE_IDS order) */
    SHNET_CTRL_EXAMINE   = 15, /* member -> all: u8 map, u8 row, u8 state; 1 I am looking at this pickup, 0 done */
    SHNET_CTRL_PICKUP    = 16, /* member -> all: u8 item, u8 taken; I answered the pickup prompt (a sound and a note for the room) */
    SHNET_CTRL_GAMEOVER  = 13, /* host -> all: u16 gen; nobody is left alive, the game over plays for everyone */
    SHNET_CTRL_FOLLOW    = 17, /* split-screen Player 1 -> Player 2: u16 room code, u8 lobby; join it with me */
    SHNET_CTRL_RANDO     = 20, /* host -> all: the room plays the randomizer: u32 seed, u8 stage, u8 ending,
                                *  then the settings (Pc_RandoConfig_Pack). Repeated every 2 s and on change. */
    SHNET_CTRL_RANDO_SCORE = 21, /* member -> all: u16 kills, u16 items, u16 damage (HP), u16 areas, s32 score,
                                  *  u8 flags (1 = at the boss). Repeated every 2 s. */
    SHNET_CTRL_NAME      = 19, /* member -> all: I changed my name; the new one, NUL-terminated (SHNET_NAME_MAX) */
    SHNET_CTRL_MAPS      = 18, /* member -> all: u32 paper map flags I just gained; they are yours too */
    SHNET_CTRL_SKIN      = 12  /* member -> all: the Harry swap worn, as its file name without extension
                                * ("HERO_CJ", NUL-terminated, at most 95; empty = none; games before
                                * 2026-11-08 sent a lowercase play-as token, still accepted). A partner with
                                * a file of that name draws theirs; anyone else draws Harry. Repeated every
                                * few seconds and on change. */
};
#define SHNET_PERM_CHEATS 1    /* this guest may use the console, quick-menu cheats, binds */

static inline void ShnPutU64(shn_u8* b, int* off, unsigned long long v)
{
    int i;
    for (i = 0; i < 8; i++) { b[(*off)++] = (shn_u8)(v & 0xFF); v >>= 8; }
}
static inline unsigned long long ShnGetU64(const shn_u8* b, int* off)
{
    unsigned long long v = 0;
    int i;
    for (i = 7; i >= 0; i--) v = (v << 8) | b[*off + i];
    *off += 8;
    return v;
}

/* The host's item rules (Host a Game). Sync consumables: how health items and
 * ammo reach the guests. Keep items on death: what a respawn keeps. */
#define SHNET_SYNC_START 0 /* the host's at the start; each player's own after */
#define SHNET_SYNC_NO    1 /* only key items; a guest starts with the basics */
#define SHNET_SYNC_YES   2 /* at the start, on every pickup, and on a guest's respawn */
#define SHNET_KEEP_HOST   0 /* only the host keeps consumables through a death */
#define SHNET_KEEP_NO     1 /* key items and the basics only */
#define SHNET_KEEP_HALF   2 /* half of each */
#define SHNET_KEEP_YES    3 /* everything */
#define SHNET_CONSUMABLE_COUNT 6 /* health drink, first aid kit, ampoule, handgun bullets, rifle shells, shotgun shells */

#define SHNET_MSG_S_FIRST 0x50
#define SHNET_MSG_S_LAST  0x5F
#define SHNET_S_HOST_ONLY(t) ((t) == SHNET_MSG_S_WORLD || (t) == SHNET_MSG_S_KICK || \
                              (t) == SHNET_MSG_S_NPC_SNAP || (t) == SHNET_MSG_S_NPC_ATK || \
                              (t) == SHNET_MSG_S_WORLD_FL)
/* Types the session hands to the game thread whole (ShSession_TakeGame). */
#define SHNET_S_IS_GAME(t)   ((t) >= SHNET_MSG_S_NPC_SNAP && (t) <= SHNET_MSG_S_LAST)

#define SHNET_HELLO_LEN_OLD (2 + 1 + 1 + 4 + SHNET_NAME_MAX + SHNET_BUILD_MAX + 4)
#define SHNET_HELLO_LEN     (SHNET_HELLO_LEN_OLD + 4)
/* + uid u32: a persistent per-install id (online_uid), the identity memos
 * are attributed to. The session's player id is reused across visits, so it
 * cannot be. 0 = an older client; the server uses its player id then. */
#define SHNET_HELLO_LEN_UID (SHNET_HELLO_LEN + 4)
/* + caps u32 (SHNET_CAP_*). WELCOME then ends with u16 tag, u16 pad. */
#define SHNET_HELLO_LEN_CAPS (SHNET_HELLO_LEN_UID + 4)

/* SipHash-2-4 (Aumasson and Bernstein), the standard keyed hash for exactly
 * this: short inputs, a secret key, outputs an attacker must not predict. */
#define SHN_ROTL64(x, b) (((x) << (b)) | ((x) >> (64 - (b))))
#define SHN_SIPROUND(v0, v1, v2, v3) do { \
    v0 += v1; v1 = SHN_ROTL64(v1, 13); v1 ^= v0; v0 = SHN_ROTL64(v0, 32); \
    v2 += v3; v3 = SHN_ROTL64(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = SHN_ROTL64(v3, 21); v3 ^= v0; \
    v2 += v1; v1 = SHN_ROTL64(v1, 17); v1 ^= v2; v2 = SHN_ROTL64(v2, 32); } while (0)

SHN_FN unsigned long long ShnSipHash(const shn_u8 key[16], const void* data, int len)
{
    const shn_u8*      in = (const shn_u8*)data;
    unsigned long long k0 = 0, k1 = 0, m, b;
    unsigned long long v0, v1, v2, v3;
    int                i, left;

    for (i = 0; i < 8; i++)
    {
        k0 |= (unsigned long long)key[i] << (8 * i);
        k1 |= (unsigned long long)key[8 + i] << (8 * i);
    }
    v0 = 0x736f6d6570736575ULL ^ k0;
    v1 = 0x646f72616e646f6dULL ^ k1;
    v2 = 0x6c7967656e657261ULL ^ k0;
    v3 = 0x7465646279746573ULL ^ k1;
    if (len < 0) len = 0;
    b = (unsigned long long)len << 56;
    for (; len >= 8; len -= 8, in += 8)
    {
        m = 0;
        for (i = 0; i < 8; i++) m |= (unsigned long long)in[i] << (8 * i);
        v3 ^= m;
        SHN_SIPROUND(v0, v1, v2, v3);
        SHN_SIPROUND(v0, v1, v2, v3);
        v0 ^= m;
    }
    left = len;
    for (i = 0; i < left; i++) b |= (unsigned long long)in[i] << (8 * i);
    v3 ^= b;
    SHN_SIPROUND(v0, v1, v2, v3);
    SHN_SIPROUND(v0, v1, v2, v3);
    v0 ^= b;
    v2 ^= 0xff;
    SHN_SIPROUND(v0, v1, v2, v3);
    SHN_SIPROUND(v0, v1, v2, v3);
    SHN_SIPROUND(v0, v1, v2, v3);
    SHN_SIPROUND(v0, v1, v2, v3);
    return v0 ^ v1 ^ v2 ^ v3;
}

/* What a client sends in HELLO's proof field: the password bound to this
 * server's cookie, so a captured HELLO is useless against any other cookie
 * and the password itself never crosses the wire. 0 = no password. Weak
 * passwords can still be guessed offline from a capture; that is the limit
 * of any shared-secret scheme without a PAKE. */
SHN_FN shn_u32 ShnPasswordProof(const char* pw, shn_u32 cookie)
{
    static const shn_u8 kDeriveA[16] = { 'S','H','O','1','-','p','w','-','d','e','r','i','v','e','-','A' };
    static const shn_u8 kDeriveB[16] = { 'S','H','O','1','-','p','w','-','d','e','r','i','v','e','-','B' };
    shn_u8              key[16];
    shn_u8              c[8];
    unsigned long long  h0, h1;
    int                 n = 0, i;

    if (pw == 0 || pw[0] == 0)
    {
        return 0;
    }
    while (pw[n] && n < 256) n++;
    h0 = ShnSipHash(kDeriveA, pw, n);
    h1 = ShnSipHash(kDeriveB, pw, n);
    for (i = 0; i < 8; i++)
    {
        key[i]     = (shn_u8)(h0 >> (8 * i));
        key[8 + i] = (shn_u8)(h1 >> (8 * i));
    }
    for (i = 0; i < 4; i++) c[i] = (shn_u8)(cookie >> (8 * i));
    c[4] = 'p'; c[5] = 'r'; c[6] = 'o'; c[7] = 'f';
    h0 = ShnSipHash(key, c, 8) & 0xFFFFFFFFULL;
    return h0 ? (shn_u32)h0 : 1u;
}

/* What an ADMIN message carries instead of the server's admin key: the key
 * bound to this session, this player id, this act and its argument. The key
 * never crosses the wire, a capture cannot be turned into any other act, and
 * replaying it only repeats the one it already was. Sixty-four bits, so it
 * cannot be found by trying. 0 = no key. */
SHN_FN unsigned long long ShnAdminProof(const char* adminKey, shn_u32 session, shn_u32 playerId, int op, shn_u32 arg)
{
    static const shn_u8 kDeriveA[16] = { 'S','H','O','1','-','a','d','m','i','n','-','k','e','y','-','A' };
    static const shn_u8 kDeriveB[16] = { 'S','H','O','1','-','a','d','m','i','n','-','k','e','y','-','B' };
    shn_u8              key[16];
    shn_u8              c[16];
    unsigned long long  h0, h1;
    int                 n = 0, i;

    if (adminKey == 0 || adminKey[0] == 0)
    {
        return 0;
    }
    while (adminKey[n] && n < SHNET_ADMIN_KEY_MAX) n++;
    h0 = ShnSipHash(kDeriveA, adminKey, n);
    h1 = ShnSipHash(kDeriveB, adminKey, n);
    for (i = 0; i < 8; i++)
    {
        key[i]     = (shn_u8)(h0 >> (8 * i));
        key[8 + i] = (shn_u8)(h1 >> (8 * i));
    }
    for (i = 0; i < 4; i++)
    {
        c[i]     = (shn_u8)(session >> (8 * i));
        c[4 + i] = (shn_u8)(playerId >> (8 * i));
        c[8 + i] = (shn_u8)(arg >> (8 * i));
    }
    c[12] = (shn_u8)op;
    c[13] = 'a'; c[14] = 'd'; c[15] = 'm';
    h0 = ShnSipHash(key, c, 16);
    return h0 ? h0 : 1ULL;
}

#ifdef __cplusplus
}
#endif

#endif /* SH_NET_PROTO_H */
