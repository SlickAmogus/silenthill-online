/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Randomizer settings store + gamedata/randomizer.cfg reader/writer. Owns the
 * single source of truth (g_RandoConfig) and the descriptor table that the
 * in-game panel (pc_rando_settings.c) and the Lua layer both enumerate. */

#include "pc_rando_config.h"
#include "sh_log.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define RANDO_CFG_PATH "gamedata/randomizer.cfg"

#define ZBIT(m) (1 << RANDO_MON_##m)

/* Jawso's default mixes, world by world, less the creeper: its bite plays a
 * reaction on Harry that only some maps carry (Remix copies it in from a
 * donor map; this port does not yet), so it is the host's to turn on. */
static const int ZONE_DEFAULTS[RANDO_ZONE_COUNT] = {
    [RANDO_ZONE_OUTSIDE]       = ZBIT(AIR_SCREAMER) | ZBIT(GROANER) | ZBIT(ROMPER),
    [RANDO_ZONE_OUTSIDE_OTHER] = ZBIT(NIGHT_FLUTTER) | ZBIT(WORMHEAD) | ZBIT(ROMPER),
    [RANDO_ZONE_SCHOOL]        = ZBIT(GREY_CHILD) | ZBIT(MUMBLER) | ZBIT(GROANER) | ZBIT(NURSE) | ZBIT(DOCTOR) | ZBIT(LARVAL_STALKER),
    [RANDO_ZONE_SCHOOL_OTHER]  = ZBIT(GREY_CHILD) | ZBIT(MUMBLER) | ZBIT(WORMHEAD) | ZBIT(NURSE) | ZBIT(DOCTOR),
    [RANDO_ZONE_HOSPITAL]      = ZBIT(GREY_CHILD) | ZBIT(MUMBLER) | ZBIT(WORMHEAD) | ZBIT(NURSE) | ZBIT(DOCTOR),
    [RANDO_ZONE_BUILDINGS]     = ZBIT(GREY_CHILD) | ZBIT(MUMBLER) | ZBIT(GROANER) | ZBIT(NURSE) | ZBIT(DOCTOR),
    [RANDO_ZONE_NOWHERE]       = ZBIT(STALKER) | ZBIT(WORMHEAD) | ZBIT(NURSE) | ZBIT(DOCTOR),
    [RANDO_ZONE_PARK]          = ZBIT(GREY_CHILD) | ZBIT(MUMBLER) | ZBIT(ROMPER) | ZBIT(WORMHEAD) | ZBIT(NIGHT_FLUTTER) | ZBIT(LARVAL_STALKER),
    [RANDO_ZONE_SEWERS]        = ZBIT(SCRATCHER) | ZBIT(GROANER) | ZBIT(ROMPER),
};

#define WPN_DEFAULT ((1 << RANDO_WPN_KNIFE) | (1 << RANDO_WPN_PIPE) | (1 << RANDO_WPN_HAMMER) | \
                     (1 << RANDO_WPN_HANDGUN) | (1 << RANDO_WPN_RIFLE) | (1 << RANDO_WPN_SHOTGUN))

static const s_RandoConfig RANDO_DEFAULTS = {
    .spawnDensity    = 100,
    .monsterMax      = 30,
    .areasToBoss     = 10,
    .entryLockSec    = 10,
    .enemyHealthPct  = 100,
    .weaponDamagePct = 100,
    .extraAmmo       = 30,
    .seed            = 0,
    .lockedDoorPct   = 20,
    .minibossPct     = 4,
    .starterWeapon   = RANDO_START_HANDGUN,
    .ending          = RANDO_END_BY_SCORE,
    .catHealth       = 45,
    .catWeapon       = 25,
    .catAmmo         = 30,
    .wDrink          = 69,
    .wKit            = 27,
    .wAmpoule        = 4,
    .wHandgunAmmo    = 67,
    .wShotgunAmmo    = 19,
    .wRifleAmmo      = 14,
    .weaponMask      = WPN_DEFAULT,
    .areaMask        = (1 << RANDO_AREA_COUNT) - 1,
    .minibossMask    = 3,
};

s_RandoConfig g_RandoConfig = {
    .spawnDensity    = 100,
    .monsterMax      = 30,
    .areasToBoss     = 10,
    .entryLockSec    = 10,
    .enemyHealthPct  = 100,
    .weaponDamagePct = 100,
    .extraAmmo       = 30,
    .seed            = 0,
    .lockedDoorPct   = 20,
    .minibossPct     = 4,
    .starterWeapon   = RANDO_START_HANDGUN,
    .ending          = RANDO_END_BY_SCORE,
    .catHealth       = 45,
    .catWeapon       = 25,
    .catAmmo         = 30,
    .wDrink          = 69,
    .wKit            = 27,
    .wAmpoule        = 4,
    .wHandgunAmmo    = 67,
    .wShotgunAmmo    = 19,
    .wRifleAmmo      = 14,
    .weaponMask      = WPN_DEFAULT,
    .areaMask        = (1 << RANDO_AREA_COUNT) - 1,
    .minibossMask    = 3,
};

void Pc_RandoConfig_ResetDefaults(void)
{
    g_RandoConfig = RANDO_DEFAULTS;
}

int Pc_RandoConfig_ZoneDefault(int zone)
{
    return (zone >= 0 && zone < RANDO_ZONE_COUNT) ? ZONE_DEFAULTS[zone] : 0;
}

int Pc_RandoConfig_ZoneMask(int zone)
{
    int m;
    if (zone < 0 || zone >= RANDO_ZONE_COUNT)
        return 0;
    m = g_RandoConfig.zoneMonsters[zone] & ((1 << RANDO_MON_COUNT) - 1);
    return m ? m : ZONE_DEFAULTS[zone];
}

void Pc_RandoConfig_Balance(int* moved, int* a, int* b)
{
    int rest, sum;
    if (*moved < 0)   *moved = 0;
    if (*moved > 100) *moved = 100;
    rest = 100 - *moved;
    sum  = *a + *b;
    if (sum <= 0)
    {
        *a = rest / 2;
    }
    else
    {
        *a = (*a * rest + sum / 2) / sum;
        if (*a > rest)
            *a = rest;
    }
    *b = rest - *a;
}

#define MON_ALL ((1 << RANDO_MON_COUNT) - 1)

/* Order here is the wire order and the panel's row order: APPEND ONLY. The
 * count/density knobs top out at the engine's limits (32 concurrent NPCs; 100% =
 * every good spot); the scaling knobs open up to 100x so "harder" is the natural
 * direction to push. */
static const s_RandoSetting SETTINGS[] = {
    { "spawn_density",  "Spawn density",      &g_RandoConfig.spawnDensity,     0,   100,  5, "%",  RANDO_SET_START },
    { "monster_max",    "Monster cap",        &g_RandoConfig.monsterMax,       1,    32,  1, "",   RANDO_SET_START },
    { "enemy_health",   "Enemy health",       &g_RandoConfig.enemyHealthPct,  10, 10000, 10, "%",  0 },
    { "weapon_damage",  "Weapon damage",      &g_RandoConfig.weaponDamagePct, 10, 10000, 10, "%",  0 },
    { "extra_ammo",     "Bonus handgun ammo", &g_RandoConfig.extraAmmo,         0,   999, 10, "",   RANDO_SET_START },
    { "areas_to_boss",  "Areas to boss",      &g_RandoConfig.areasToBoss,       1,    99,  1, "",   0 },
    { "entry_lock_sec", "Entry door lock",    &g_RandoConfig.entryLockSec,      0,   120,  5, " s", 0 },
    { "locked_doors",   "Locked doors",       &g_RandoConfig.lockedDoorPct,     0,    60,  5, "%",  RANDO_SET_START },
    { "miniboss_chance","Miniboss chance",    &g_RandoConfig.minibossPct,       0,    50,  1, "%",  RANDO_SET_START },
    { "seed",           "Seed",               &g_RandoConfig.seed,              0, 99999999, 1, "", RANDO_SET_HIDDEN | RANDO_SET_START },
    { "starter_weapon", "Starting weapon",    &g_RandoConfig.starterWeapon,     0, RANDO_START_COUNT - 1, 1, "", RANDO_SET_HIDDEN | RANDO_SET_START },
    { "ending",         "Ending",             &g_RandoConfig.ending,            0, RANDO_END_COUNT - 1,   1, "", RANDO_SET_HIDDEN },
    { "cat_health",     "Healing pickups",    &g_RandoConfig.catHealth,         0,   100,  5, "%",  RANDO_SET_HIDDEN },
    { "cat_weapon",     "Weapon pickups",     &g_RandoConfig.catWeapon,         0,   100,  5, "%",  RANDO_SET_HIDDEN },
    { "cat_ammo",       "Ammo pickups",       &g_RandoConfig.catAmmo,           0,   100,  5, "%",  RANDO_SET_HIDDEN },
    { "weight_health_drink", "Health drinks", &g_RandoConfig.wDrink,            0,   100,  1, "%",  RANDO_SET_HIDDEN },
    { "weight_first_aid",    "First aid kits",&g_RandoConfig.wKit,              0,   100,  1, "%",  RANDO_SET_HIDDEN },
    { "weight_ampoule",      "Ampoules",      &g_RandoConfig.wAmpoule,          0,   100,  1, "%",  RANDO_SET_HIDDEN },
    { "weight_handgun_ammo", "Handgun bullets",&g_RandoConfig.wHandgunAmmo,     0,   100,  1, "%",  RANDO_SET_HIDDEN },
    { "weight_shotgun_ammo", "Shotgun shells",&g_RandoConfig.wShotgunAmmo,      0,   100,  1, "%",  RANDO_SET_HIDDEN },
    { "weight_rifle_ammo",   "Rifle shells",  &g_RandoConfig.wRifleAmmo,        0,   100,  1, "%",  RANDO_SET_HIDDEN },
    { "weapons",        "Weapons",            &g_RandoConfig.weaponMask,        0, (1 << RANDO_WPN_COUNT) - 1, 1, "", RANDO_SET_HIDDEN },
    { "areas",          "Areas",              &g_RandoConfig.areaMask,          0, (1 << RANDO_AREA_COUNT) - 1, 1, "", RANDO_SET_HIDDEN | RANDO_SET_START },
    { "minibosses",     "Minibosses",         &g_RandoConfig.minibossMask,      0,     3,  1, "",   RANDO_SET_HIDDEN | RANDO_SET_START },
    { "enemies_outside",            "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_OUTSIDE],       0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_outside_otherworld", "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_OUTSIDE_OTHER], 0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_school",             "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_SCHOOL],        0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_otherworld_school",  "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_SCHOOL_OTHER],  0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_hospital",           "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_HOSPITAL],      0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_buildings",          "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_BUILDINGS],     0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_nowhere",            "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_NOWHERE],       0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_park",               "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_PARK],          0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
    { "enemies_sewers",             "", &g_RandoConfig.zoneMonsters[RANDO_ZONE_SEWERS],        0, MON_ALL, 1, "", RANDO_SET_HIDDEN },
};
#define N_SETTINGS ((int)(sizeof(SETTINGS) / sizeof(SETTINGS[0])))

int Pc_RandoConfig_Pack(unsigned char* out, int cap)
{
    int i;
    if (out == NULL || cap < 1 + N_SETTINGS * 4 || N_SETTINGS > 255)
        return 0;
    out[0] = (unsigned char)N_SETTINGS;
    for (i = 0; i < N_SETTINGS; i++)
    {
        unsigned int v = (unsigned int)*SETTINGS[i].value;
        out[1 + i * 4 + 0] = (unsigned char)(v);
        out[1 + i * 4 + 1] = (unsigned char)(v >> 8);
        out[1 + i * 4 + 2] = (unsigned char)(v >> 16);
        out[1 + i * 4 + 3] = (unsigned char)(v >> 24);
    }
    return 1 + N_SETTINGS * 4;
}

int Pc_RandoConfig_Unpack(const unsigned char* in, int len)
{
    int i, n;
    if (in == NULL || len < 1)
        return 0;
    n = in[0];
    if (len < 1 + n * 4)
        return 0;
    if (n > N_SETTINGS)
        n = N_SETTINGS;
    for (i = 0; i < n; i++)
    {
        unsigned int v = (unsigned int)in[1 + i * 4] | ((unsigned int)in[2 + i * 4] << 8) |
                         ((unsigned int)in[3 + i * 4] << 16) | ((unsigned int)in[4 + i * 4] << 24);
        *SETTINGS[i].value = Pc_RandoConfig_Clamp(&SETTINGS[i], (int)v);
    }
    return 1;
}

/* The plain number rows lead the table; the masks and choices after them have
 * their own menu pages. */
#define N_PLAIN 9

int Pc_RandoConfig_Count(void)
{
    return N_PLAIN;
}

const s_RandoSetting* Pc_RandoConfig_At(int i)
{
    return (i >= 0 && i < N_PLAIN) ? &SETTINGS[i] : NULL;
}

const s_RandoSetting* Pc_RandoConfig_ByKey(const char* key)
{
    int i;
    if (key == NULL)
        return NULL;
    for (i = 0; i < N_SETTINGS; i++)
        if (strcmp(SETTINGS[i].key, key) == 0)
            return &SETTINGS[i];
    return NULL;
}

int Pc_RandoConfig_Clamp(const s_RandoSetting* s, int v)
{
    if (s == NULL)
        return v;
    if (v < s->min)
        v = s->min;
    if (v > s->max)
        v = s->max;
    return v;
}

int Pc_RandoConfig_Adjust(int i, int dir)
{
    const s_RandoSetting* s = (i >= 0 && i < N_PLAIN) ? &SETTINGS[i] : NULL;
    if (s == NULL)
        return 0;
    *s->value = Pc_RandoConfig_Clamp(s, *s->value + dir * s->step);
    return *s->value;
}

static char* trim(char* s)
{
    char* e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

void Pc_RandoConfig_Load(void)
{
    FILE* f = fopen(RANDO_CFG_PATH, "rb");
    char  line[128];

    if (f == NULL)
        return; /* defaults stand; no file exists until a setting is changed */

    while (fgets(line, sizeof(line), f) != NULL)
    {
        char* eq;
        char* key;
        const s_RandoSetting* s;

        if (line[0] == '#' || line[0] == ';')
            continue;
        eq = strchr(line, '=');
        if (eq == NULL)
            continue;
        *eq = '\0';
        key = trim(line);
        s   = Pc_RandoConfig_ByKey(key);
        if (s != NULL)
            *s->value = Pc_RandoConfig_Clamp(s, atoi(trim(eq + 1)));
    }
    fclose(f);
    SH_LOG("[RANDO] settings loaded from %s", RANDO_CFG_PATH);
}

void Pc_RandoConfig_Save(void)
{
    FILE* f = fopen(RANDO_CFG_PATH, "wb");
    int   i;

    if (f == NULL)
    {
        SH_LOG("[RANDO] could not write %s", RANDO_CFG_PATH);
        return;
    }
    fprintf(f, "# Silent Hill randomizer settings. Edited in the game's menus or by hand.\n");
    fprintf(f, "# Delete this file to restore every default.\n");
    for (i = 0; i < N_SETTINGS; i++)
        fprintf(f, "%s = %d\n", SETTINGS[i].key, *SETTINGS[i].value);
    fclose(f);
    SH_LOG("[RANDO] settings saved to %s", RANDO_CFG_PATH);
}
