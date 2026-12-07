/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef SH_NET_RANDO_H
#define SH_NET_RANDO_H

/* The randomizer as a room's game mode: the host's seed and settings reach
 * every guest before its first map loads (in S_WORLD) and again whenever they
 * change (SHNET_CTRL_RANDO); every player tells the room its score. */

/* Host, as its New Game is about to boot: arm or stand down the mode from the
 * setup menu's choice. Returns the map the game starts in, or -1 for the story. */
int  ShNetRando_HostStart(void);

/* Host: the block that follows its savegame in S_WORLD. Returns its length. */
int  ShNetRando_BuildWorldExtra(unsigned char* out, int cap);
/* Guest at the title, with the host's savegame in hand: take that block (len 0
 * = a story room). */
void ShNetRando_TakeWorldExtra(const unsigned char* in, int len);

/* Every frame from ShNet_GameTick (inGame = standing in a map). */
void ShNetRando_Tick(int inGame);
void ShNetRando_CtrlIn(unsigned long long from, const unsigned char* p, int len);
/* The host changed a setting in a menu: tell the room now. */
void ShNetRando_SettingsChanged(void);

typedef struct
{
    unsigned long long id;
    char               name[32];
    int                kills, items, damage, areas, score;
    int                atBoss;
    int                self;
} ShNetRandoScore;

/* The room's scores, our own first. */
int  ShNetRando_ScoreCount(void);
const ShNetRandoScore* ShNetRando_Score(int i);
int  ShNetRando_TeamScore(void);

/* The results screen that ends a room's run (drawn by sh_net_ui.c). */
int  ShNetRando_FinaleActive(void);
unsigned int ShNetRando_FinaleAge(void); /* ms since the boss died */
int  ShNetRando_FinaleReady(void);       /* Confirm leaves */
int  ShNetRando_FinalCount(void);
const ShNetRandoScore* ShNetRando_Final(int i);
int  ShNetRando_FinalTeam(void);
unsigned int ShNetRando_FinalSeed(void);
int  ShNetRando_FinalSeconds(void);
void ShNetRando_FinalePad(int confirm);
/* Our place on the server's leaderboard: 0 waiting for a line to the server, 1 sent, 2 placed, 3 not taken. */
int  ShNetRando_FinalRank(unsigned int* rank, unsigned int* total);

#endif
