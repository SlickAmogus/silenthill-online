/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PC_RANDO_CONFIG_H
#define PC_RANDO_CONFIG_H

/* Randomizer tunables — their OWN store and file (gamedata/randomizer.cfg), kept
 * out of config.cfg so it stays clean. Defaults reproduce the original hardcoded
 * behaviour and are inert unless a run is live. The settings menus and the Lua
 * scripting layer both drive these through the descriptor table below, so a new
 * tunable is added in exactly one place.
 *
 * The item-type weights, the per-zone monster pools, the starting gun and the
 * seed are the option suite of Jawso's Remix add-on
 * (github.com/JawsoTW/Silent-Hill-Decomp---Remix), used with permission. */

/* Kinds of area a monster pool is chosen for (Jawso's zones). */
enum
{
    RANDO_ZONE_OUTSIDE = 0,
    RANDO_ZONE_OUTSIDE_OTHER,
    RANDO_ZONE_SCHOOL,
    RANDO_ZONE_SCHOOL_OTHER,
    RANDO_ZONE_HOSPITAL,
    RANDO_ZONE_BUILDINGS,
    RANDO_ZONE_NOWHERE,
    RANDO_ZONE_PARK,
    RANDO_ZONE_SEWERS,
    RANDO_ZONE_COUNT
};

/* Bit numbers of the monster masks. Append only: the masks are saved and sent. */
enum
{
    RANDO_MON_GREY_CHILD = 0,
    RANDO_MON_MUMBLER,
    RANDO_MON_CREEPER,
    RANDO_MON_GROANER,
    RANDO_MON_WORMHEAD,
    RANDO_MON_ROMPER,
    RANDO_MON_AIR_SCREAMER,
    RANDO_MON_NIGHT_FLUTTER,
    RANDO_MON_LARVAL_STALKER,
    RANDO_MON_STALKER,
    RANDO_MON_NURSE,
    RANDO_MON_DOCTOR,
    RANDO_MON_SCRATCHER,
    RANDO_MON_COUNT
};

/* Bit numbers of weaponMask. Append only. */
enum
{
    RANDO_WPN_KNIFE = 0,
    RANDO_WPN_PIPE,
    RANDO_WPN_HAMMER,
    RANDO_WPN_HANDGUN,
    RANDO_WPN_RIFLE,
    RANDO_WPN_SHOTGUN,
    RANDO_WPN_AXE,
    RANDO_WPN_KATANA,
    RANDO_WPN_CHAINSAW,
    RANDO_WPN_ROCK_DRILL,
    RANDO_WPN_HYPER_BLASTER,
    RANDO_WPN_COUNT
};

/* Bit numbers of areaMask. Append only. */
enum
{
    RANDO_AREA_POLICE = 0,
    RANDO_AREA_STREETS,
    RANDO_AREA_HOSPITAL_OTHER,
    RANDO_AREA_RESORT,
    RANDO_AREA_BOAT,
    RANDO_AREA_COUNT
};

enum
{
    RANDO_START_HANDGUN = 0,
    RANDO_START_SHOTGUN,
    RANDO_START_RIFLE,
    RANDO_START_RANDOM,
    RANDO_START_MELEE,
    RANDO_START_COUNT
};

enum
{
    RANDO_END_BY_SCORE = 0,
    RANDO_END_BAD,
    RANDO_END_BAD_PLUS,
    RANDO_END_GOOD,
    RANDO_END_GOOD_PLUS,
    RANDO_END_COUNT
};

typedef struct
{
    int spawnDensity;    /* % of good candidate spots to populate (100 = all) */
    int monsterMax;      /* per-area monster cap (engine hard limit is 32 NPCs) */
    int areasToBoss;     /* areas entered before the run ends at the boss */
    int entryLockSec;    /* seconds the door you came in through stays shut */
    int enemyHealthPct;  /* enemy HP scale %  (>100 = tougher) */
    int weaponDamagePct; /* player weapon-damage scale %  (>100 = stronger) */
    int extraAmmo;       /* bonus handgun rounds granted at run start */

    int seed;            /* 0 = a new one every run */
    int lockedDoorPct;   /* chance a door is locked */
    int minibossPct;     /* chance an open exit leads to a miniboss */
    int starterWeapon;   /* RANDO_START_* */
    int ending;          /* RANDO_END_* */
    int catHealth;       /* what a pickup becomes: the three add up to 100 */
    int catWeapon;
    int catAmmo;
    int wDrink;          /* healing type, the three add up to 100 */
    int wKit;
    int wAmpoule;
    int wHandgunAmmo;    /* ammo type among the guns carried, add up to 100 */
    int wShotgunAmmo;
    int wRifleAmmo;
    int weaponMask;      /* weapons a pickup may become */
    int areaMask;        /* areas in the pool */
    int minibossMask;    /* bit 0 Split Head, bit 1 Floatstinger */
    int zoneMonsters[RANDO_ZONE_COUNT]; /* 0 = that zone's default mix */
} s_RandoConfig;

extern s_RandoConfig g_RandoConfig;

#define RANDO_SET_HIDDEN 1 /* a mask: saved and sent, not a plain number row */
#define RANDO_SET_START  2 /* fixed once a run has started */

/* One tunable — enumerable by the panel, addressable by name from Lua. `value`
 * points straight at the matching g_RandoConfig field. */
typedef struct
{
    const char* key;    /* stable id: file key AND Lua name */
    const char* label;  /* panel display text */
    int*        value;  /* -> field in g_RandoConfig */
    int         min;
    int         max;
    int         step;   /* panel left/right increment */
    const char* suffix; /* "%", " s", "" — panel display only */
    int         flags;  /* RANDO_SET_* */
} s_RandoSetting;

int                   Pc_RandoConfig_Count(void);
const s_RandoSetting* Pc_RandoConfig_At(int i);
const s_RandoSetting* Pc_RandoConfig_ByKey(const char* key);

int  Pc_RandoConfig_Clamp(const s_RandoSetting* s, int v);
/* Nudge setting i by dir*step, clamped. Returns the new value. */
int  Pc_RandoConfig_Adjust(int i, int dir);
/* Restore every tunable to its shipped default (the panel's "Reset defaults"). */
void Pc_RandoConfig_ResetDefaults(void);

/* Keep a trio of weights adding up to 100 after `moved` changed (the other two
 * share the rest in their current proportion). */
void Pc_RandoConfig_Balance(int* moved, int* a, int* b);

/* The default monster mix of a zone, and the mix in effect (the host's choice,
 * or the default when that is empty). */
int  Pc_RandoConfig_ZoneDefault(int zone);
int  Pc_RandoConfig_ZoneMask(int zone);

/* The settings as bytes, for the host to hand to guests. Pack returns the
 * length written (0 if cap is too small); Unpack returns 1 when taken. A
 * longer blob from a newer build is read as far as this build knows. */
#define RANDO_CONFIG_WIRE_MAX 256
int  Pc_RandoConfig_Pack(unsigned char* out, int cap);
int  Pc_RandoConfig_Unpack(const unsigned char* in, int len);

/* gamedata/randomizer.cfg. Load sets defaults then overlays the file if present;
 * Save (re)writes it — called only when a value actually changes, so an untouched
 * install never creates the file. */
void Pc_RandoConfig_Load(void);
void Pc_RandoConfig_Save(void);

#endif /* PC_RANDO_CONFIG_H */
