/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * pc_rando_menu.c - the Randomizer pages of the multiplayer menu.
 *
 * Rows only: pc_coop_menu.c owns the cursor, the input and the drawing, and
 * asks here what each row says and does. Two uses: the host setting a room up
 * at the title (every option), and the host of a running game (the options
 * that can change mid-run: anything that shapes a map's doors or spawn table
 * is fixed at the start, because partners build those from the settings they
 * loaded the map with).
 *
 * The item-type weights, the per-area monster mixes, the starting weapon and
 * the seed are the options of Jawso's Remix add-on, used with permission.
 */

#include <stdio.h>
#include <string.h>

#include "game.h"
#include "bodyprog/bodyprog.h"

#include "pc_rando.h"
#include "pc_rando_config.h"
#include "pc_rando_menu.h"

extern void ShNetRando_SettingsChanged(void);

enum
{
    RM_MAIN = 0,
    RM_ITEMS,
    RM_ENEMIES,
    RM_AREAS
};

enum
{
    RT_NUM = 0, /* a plain number of the settings table */
    RT_CHOICE,  /* one of a few names */
    RT_TRIO,    /* a weight kept adding up to 100 with two others */
    RT_BIT,     /* a bit of a mask */
    RT_MONSTER, /* a bit of the shown zone's monster mix */
    RT_ZONE,    /* which zone the monster rows show */
    RT_SEED,
    RT_LINK,
    RT_RESET,
    RT_ZONE_DEFAULT,
    RT_BACK
};

typedef struct
{
    int         type;
    const char* label;
    int*        v;
    int*        a; /* RT_TRIO: the other two */
    int*        b;
    int         n;    /* RT_CHOICE: count; RT_BIT / RT_MONSTER: bit; RT_LINK: page; RT_NUM: settings index */
    const char* const* names;
    int         keepOne; /* RT_BIT: the last bit of the mask cannot be turned off */
} RmRow;

#define RM_MAX_ROWS 28

static int s_page;
static int s_live;
static int s_zone;
static int s_returnSel[4];

static const char* const START_NAMES[RANDO_START_COUNT] = { "Handgun", "Shotgun", "Hunting Rifle", "Random Gun", "Steel Pipe Only" };
static const char* const END_NAMES[RANDO_END_COUNT]     = { "By Score", "Bad", "Bad +", "Good", "Good +" };
static const char* const ZONE_NAMES[RANDO_ZONE_COUNT]   = {
    "Streets", "Otherworld Streets", "School", "Otherworld School", "Hospital",
    "Other Buildings", "Nowhere", "Amusement Park", "Sewers",
};
static const char* const MON_NAMES[RANDO_MON_COUNT] = {
    "Grey Child", "Mumbler", "Creeper", "Groaner", "Wormhead", "Romper", "Air Screamer",
    "Night Flutter", "Larval Stalker", "Stalker", "Puppet Nurse", "Puppet Doctor", "Hanged Scratcher",
};
static const char* const WPN_NAMES[] = {
    "Kitchen Knife", "Steel Pipe", "Hammer", "Handgun", "Hunting Rifle", "Shotgun",
    "Axe", "Katana", "Chainsaw", "Rock Drill",
};
static const char* const AREA_NAMES[RANDO_AREA_COUNT] = {
    "Police Station", "Central Silent Hill", "Otherworld Hospital", "Resort Area", "Boat",
};

/* The zones the areas in the pool use; the others have no map to show in yet. */
static const int ZONES_IN_USE[] = { RANDO_ZONE_OUTSIDE, RANDO_ZONE_BUILDINGS, RANDO_ZONE_HOSPITAL };

static void rm_add(RmRow* rows, int* n, int type, const char* label, int* v, int arg)
{
    RmRow* r;
    if (*n >= RM_MAX_ROWS) return;
    r = &rows[(*n)++];
    memset(r, 0, sizeof(*r));
    r->type  = type;
    r->label = label;
    r->v     = v;
    r->n     = arg;
}

static void rm_num(RmRow* rows, int* n, const char* key)
{
    int i;
    for (i = 0; i < Pc_RandoConfig_Count(); i++)
    {
        const s_RandoSetting* s = Pc_RandoConfig_At(i);
        if (strcmp(s->key, key) == 0)
        {
            if (s_live && (s->flags & RANDO_SET_START)) return;
            rm_add(rows, n, RT_NUM, s->label, s->value, i);
            return;
        }
    }
}

static void rm_trio(RmRow* rows, int* n, const char* label, int* v, int* a, int* b)
{
    rm_add(rows, n, RT_TRIO, label, v, 0);
    rows[*n - 1].a = a;
    rows[*n - 1].b = b;
}

static int rm_build(RmRow* rows)
{
    int n = 0, i;
    s_RandoConfig* c = &g_RandoConfig;

    switch (s_page)
    {
    case RM_MAIN:
        if (!s_live)
        {
            rm_add(rows, &n, RT_SEED, "Seed", &c->seed, 0);
            rm_add(rows, &n, RT_CHOICE, "Starting Weapon", &c->starterWeapon, RANDO_START_COUNT);
            rows[n - 1].names = START_NAMES;
        }
        rm_num(rows, &n, "areas_to_boss");
        rm_num(rows, &n, "extra_ammo");
        rm_num(rows, &n, "spawn_density");
        rm_num(rows, &n, "monster_max");
        rm_num(rows, &n, "enemy_health");
        rm_num(rows, &n, "weapon_damage");
        rm_num(rows, &n, "locked_doors");
        rm_num(rows, &n, "miniboss_chance");
        rm_num(rows, &n, "entry_lock_sec");
        rm_add(rows, &n, RT_CHOICE, "Ending", &c->ending, RANDO_END_COUNT);
        rows[n - 1].names = END_NAMES;
        rm_add(rows, &n, RT_LINK, "Items", NULL, RM_ITEMS);
        if (!s_live)
        {
            rm_add(rows, &n, RT_LINK, "Enemies", NULL, RM_ENEMIES);
            rm_add(rows, &n, RT_LINK, "Areas", NULL, RM_AREAS);
            rm_add(rows, &n, RT_RESET, "Reset to Defaults", NULL, 0);
        }
        break;

    case RM_ITEMS:
        rm_trio(rows, &n, "Healing", &c->catHealth, &c->catWeapon, &c->catAmmo);
        rm_trio(rows, &n, "Weapons", &c->catWeapon, &c->catHealth, &c->catAmmo);
        rm_trio(rows, &n, "Ammo", &c->catAmmo, &c->catHealth, &c->catWeapon);
        rm_trio(rows, &n, "Health Drinks", &c->wDrink, &c->wKit, &c->wAmpoule);
        rm_trio(rows, &n, "First Aid Kits", &c->wKit, &c->wDrink, &c->wAmpoule);
        rm_trio(rows, &n, "Ampoules", &c->wAmpoule, &c->wDrink, &c->wKit);
        rm_trio(rows, &n, "Handgun Bullets", &c->wHandgunAmmo, &c->wShotgunAmmo, &c->wRifleAmmo);
        rm_trio(rows, &n, "Shotgun Shells", &c->wShotgunAmmo, &c->wHandgunAmmo, &c->wRifleAmmo);
        rm_trio(rows, &n, "Rifle Shells", &c->wRifleAmmo, &c->wHandgunAmmo, &c->wShotgunAmmo);
        for (i = 0; i < (int)(sizeof(WPN_NAMES) / sizeof(WPN_NAMES[0])); i++)
        {
            rm_add(rows, &n, RT_BIT, WPN_NAMES[i], &c->weaponMask, i);
        }
        break;

    case RM_ENEMIES:
        rm_add(rows, &n, RT_ZONE, "Area Type", NULL, 0);
        for (i = 0; i < RANDO_MON_COUNT; i++)
        {
            rm_add(rows, &n, RT_MONSTER, MON_NAMES[i], NULL, i);
        }
        rm_add(rows, &n, RT_ZONE_DEFAULT, "Use the Default Mix", NULL, 0);
        break;

    case RM_AREAS:
        for (i = 0; i < RANDO_AREA_COUNT; i++)
        {
            rm_add(rows, &n, RT_BIT, AREA_NAMES[i], &c->areaMask, i);
            rows[n - 1].keepOne = 1;
        }
        rm_add(rows, &n, RT_BIT, "Miniboss: Split Head", &c->minibossMask, 0);
        rm_add(rows, &n, RT_BIT, "Miniboss: Floatstinger", &c->minibossMask, 1);
        break;
    }
    rm_add(rows, &n, RT_BACK, "Back", NULL, 0);
    return n;
}

static void rm_changed(void)
{
    Pc_RandoConfig_Save();
    if (s_live) ShNetRando_SettingsChanged();
}

void Pc_RandoMenu_Open(int live)
{
    s_page = RM_MAIN;
    s_live = live;
    memset(s_returnSel, 0, sizeof(s_returnSel));
}

int Pc_RandoMenu_RowCount(void)
{
    RmRow rows[RM_MAX_ROWS];
    return rm_build(rows);
}

const char* Pc_RandoMenu_Title(void)
{
    switch (s_page)
    {
    case RM_ITEMS:   return "RANDOMIZER: ITEMS";
    case RM_ENEMIES: return "RANDOMIZER: ENEMIES";
    case RM_AREAS:   return "RANDOMIZER: AREAS";
    default:         return "RANDOMIZER";
    }
}

const char* Pc_RandoMenu_Hint(int sel)
{
    RmRow rows[RM_MAX_ROWS];
    int   n = rm_build(rows);
    if (sel >= 0 && sel < n)
    {
        const RmRow* r = &rows[sel];
        if (r->type == RT_SEED) return "The same seed builds the same run. Left: a new one every game. Right: roll one. Confirm: type one.";
        if (r->type == RT_TRIO) return "Each group of three adds up to 100.";
        if (r->type == RT_MONSTER && r->n == RANDO_MON_CREEPER) return "A creeper's bite can freeze Harry outside the maps it comes from.";
        if (r->type == RT_NUM && s_live) return "Applies to everyone at once.";
    }
    return "Randomizer options by Jawso";
}

void Pc_RandoMenu_RowText(int sel, char* out, int cap)
{
    RmRow rows[RM_MAX_ROWS];
    int   n = rm_build(rows);
    const RmRow* r;

    if (sel < 0 || sel >= n)
    {
        snprintf(out, cap, "Back");
        return;
    }
    r = &rows[sel];
    switch (r->type)
    {
    case RT_NUM:
    {
        const s_RandoSetting* s = Pc_RandoConfig_At(r->n);
        snprintf(out, cap, "%s:  %d%s", r->label, *r->v, s ? s->suffix : "");
        break;
    }
    case RT_CHOICE:
        snprintf(out, cap, "%s:  %s", r->label, r->names[(*r->v >= 0 && *r->v < r->n) ? *r->v : 0]);
        break;
    case RT_TRIO:
        snprintf(out, cap, "%s:  %d%%", r->label, *r->v);
        break;
    case RT_BIT:
        snprintf(out, cap, "%s:  %s", r->label, (*r->v & (1 << r->n)) ? "On" : "Off");
        break;
    case RT_MONSTER:
        snprintf(out, cap, "%s:  %s", r->label, (Pc_RandoConfig_ZoneMask(s_zone) & (1 << r->n)) ? "On" : "Off");
        break;
    case RT_ZONE:
        snprintf(out, cap, "%s:  %s", r->label, ZONE_NAMES[s_zone]);
        break;
    case RT_SEED:
        if (*r->v == 0) snprintf(out, cap, "Seed:  New Every Game");
        else            snprintf(out, cap, "Seed:  %d", *r->v);
        break;
    default:
        snprintf(out, cap, "%s", r->label);
        break;
    }
}

static void rm_zone_step(int dir)
{
    int i, at = 0, n = (int)(sizeof(ZONES_IN_USE) / sizeof(ZONES_IN_USE[0]));
    for (i = 0; i < n; i++)
    {
        if (ZONES_IN_USE[i] == s_zone) at = i;
    }
    s_zone = ZONES_IN_USE[(at + n + dir) % n];
}

int Pc_RandoMenu_Adjust(int sel, int dir)
{
    RmRow rows[RM_MAX_ROWS];
    int   n = rm_build(rows);
    RmRow* r;

    if (sel < 0 || sel >= n || dir == 0) return 0;
    r = &rows[sel];
    switch (r->type)
    {
    case RT_NUM:
        Pc_RandoConfig_Adjust(r->n, dir);
        break;
    case RT_CHOICE:
        *r->v = (*r->v + r->n + dir) % r->n;
        break;
    case RT_TRIO:
        *r->v += dir * 5;
        Pc_RandoConfig_Balance(r->v, r->a, r->b);
        break;
    case RT_BIT:
        if (r->keepOne && (*r->v & ~(1 << r->n)) == 0) return 1;
        *r->v ^= (1 << r->n);
        break;
    case RT_MONSTER:
    {
        int m = Pc_RandoConfig_ZoneMask(s_zone) ^ (1 << r->n);
        if (m == 0) return 1; /* an area type always has someone in it */
        g_RandoConfig.zoneMonsters[s_zone] = (m == Pc_RandoConfig_ZoneDefault(s_zone)) ? 0 : m;
        break;
    }
    case RT_ZONE:
        rm_zone_step(dir);
        return 1;
    case RT_SEED:
        *r->v = (dir < 0) ? 0 : (int)Pc_Rando_NewSeed();
        break;
    default:
        return 0;
    }
    rm_changed();
    return 1;
}

int Pc_RandoMenu_Confirm(int sel, int* newSel)
{
    RmRow rows[RM_MAX_ROWS];
    int   n = rm_build(rows);
    RmRow* r;

    if (sel < 0 || sel >= n) return PC_RANDO_MENU_STAY;
    r = &rows[sel];
    switch (r->type)
    {
    case RT_SEED:
        return PC_RANDO_MENU_EDIT_SEED;
    case RT_LINK:
        s_returnSel[RM_MAIN] = sel;
        s_page  = r->n;
        *newSel = 0;
        if (s_page == RM_ENEMIES) s_zone = ZONES_IN_USE[0];
        return PC_RANDO_MENU_STAY;
    case RT_RESET:
        Pc_RandoConfig_ResetDefaults();
        rm_changed();
        return PC_RANDO_MENU_STAY;
    case RT_ZONE_DEFAULT:
        g_RandoConfig.zoneMonsters[s_zone] = 0;
        rm_changed();
        return PC_RANDO_MENU_STAY;
    case RT_BACK:
        return Pc_RandoMenu_Cancel(newSel);
    default:
        Pc_RandoMenu_Adjust(sel, 1);
        return PC_RANDO_MENU_STAY;
    }
}

int Pc_RandoMenu_Cancel(int* newSel)
{
    if (s_page != RM_MAIN)
    {
        s_page  = RM_MAIN;
        *newSel = s_returnSel[RM_MAIN];
        return PC_RANDO_MENU_STAY;
    }
    return PC_RANDO_MENU_LEAVE;
}

void Pc_RandoMenu_SetSeed(int seed)
{
    if (seed < 0) seed = 0;
    if (seed > 99999999) seed = 99999999;
    g_RandoConfig.seed = seed;
    rm_changed();
}
