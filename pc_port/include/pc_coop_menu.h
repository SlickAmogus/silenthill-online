/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * pc_coop_menu.h - the simple co-op front end (host / join).
 *
 * An overlay opened from the main menu's Multiplayer row. Like the achievement
 * browser it does NOT change g_GameWork.gameState: it draws on top of the title
 * screen and owns the pad while it is up. Host / Join drive the Steam session
 * layer (sh_net_session.h); nothing here touches the master-server living world.
 */
#ifndef PC_COOP_MENU_H
#define PC_COOP_MENU_H

#ifdef __cplusplus
extern "C" {
#endif

/* 1 while the current game was launched as multiplayer (set at the co-op boot,
 * cleared at the title). The runtime gate for the in-game co-op features; a
 * normal single-player game leaves it 0. */
extern int g_PcCoopGame;

void Pc_CoopMenu_Open(void);        /* main-menu popup (Host / Join) */
/* A mouse button held as the menu takes the screen is not a click on it. */
void Pc_CoopMenu_SwallowClick(void);
void Pc_CoopMenu_OpenInGame(void);  /* in-game M menu (Resume / players / leave) */
/* Host, at the end of a co-op game over: Yes (when canContinue) / Load Game /
 * Quit Without Saving. Decided once one is picked, until the title boots it. */
void Pc_CoopMenu_OpenGameOver(int canContinue);
int  Pc_CoopMenu_GameOverDecided(void);
void Pc_CoopMenu_OpenSplitGuest(void); /* split screen Player 2: the lobby, joining Player 1 */
/* Split screen host: starts the game the moment Player 2's window has joined. */
void Pc_CoopMenu_SplitAutoStart(void);
void Pc_CoopMenu_Close(void);
int  Pc_CoopMenu_IsOpen(void);
int  Pc_CoopMenu_InGame(void);      /* 1 while the in-game M menu is up */

/* One frame of input, edges already derived by the caller. */
void Pc_CoopMenu_Update(int cancel, int up, int down, int confirm, int left, int right);

/* Text entry (Join by IP / room code). The overlay feeds the keyboard state to
 * FeedKeys every frame while Editing() is true; the field commits on Enter. */
int  Pc_CoopMenu_Editing(void);
void Pc_CoopMenu_FeedKeys(const unsigned char* ks);

/* Accessors for the renderer (sh_net_ui.c's Nu_DrawCoopMenu), which draws the
 * menu in the game's own blue double-frame style, on the title screen and in
 * game alike. */
int         Pc_CoopMenu_RowCount(void);
int         Pc_CoopMenu_Selected(void);
const char* Pc_CoopMenu_Title(void);
void        Pc_CoopMenu_RowText(int i, char* out, int cap);
void        Pc_CoopMenu_StatusText(char* out, int cap);
const char* Pc_CoopMenu_HintText(void); /* top-left note for the highlighted row, or "" */

/* How the current page lays out: plain buttons, label/value settings, the
 * server room table, or the member list. */
enum
{
    PC_COOP_VIEW_MENU = 0,
    PC_COOP_VIEW_SETTINGS,
    PC_COOP_VIEW_ROOMS,
    PC_COOP_VIEW_PLAYERS,
    PC_COOP_VIEW_SAVES,  /* the Start From list: two-line entries, newest first */
    PC_COOP_VIEW_ONLINE  /* everyone on the server: name and tag, where, status, ping */
};
int         Pc_CoopMenu_View(void);
/* One entry of the Start From list (row 0 is New Game): where, the time on
 * the right, and the details line. */
void        Pc_CoopMenu_SaveEntry(int row, char* line1, int cap1, char* line2, int cap2, char* right, int capR);
int         Pc_CoopMenu_IsTopLevel(void); /* root / in-game page: Esc closes */

/* A pointer press confirms its row on release. A renderer that turned the
 * held pointer into a list drag calls this so the release picks nothing. */
void        Pc_CoopMenu_CancelPress(void);

/* Mouse: the renderer computes which row is under the pointer (with the exact
 * geometry it draws the rows with, so they can never disagree) and hands that
 * row INDEX over here, -1 for none. Pc_CoopMenu_Update confirms it on the click,
 * edge-latched, once per press -- the render pass never confirms. */
void        Pc_CoopMenu_SetHover(int row);
void        Pc_CoopMenu_SetSelected(int i);
void        Pc_CoopMenu_Confirm(void);

/* The host's "Start Game" queues the boot here; title.c polls it each main-menu
 * frame and performs the actual New Game / load boot. Returns 0 none, 1 new
 * game, 2 load (save name written to outName), and clears the request. */
int         Pc_CoopMenu_TakeStartRequest(char* outName, int cap);
/* The difficulty a hosted New Game starts on: 0 easy, 1 normal, 2 hard. */
int         Pc_CoopMenu_NewGameDifficulty(void);

/* Music for the front end (pc_coop_music.c): the results-screen piece while
 * the multiplayer menu is up or a room is waited in at the title. Once a
 * frame from ShNet_GameTick. */
void        Pc_CoopMusic_Tick(void);
/* The Music row: the picked track's label, left/right through every track
 * (2..41, wrapping), and R back to the results theme. The pick is config. */
void        Pc_CoopMusic_RowText(char* out, int cap);
void        Pc_CoopMusic_Step(int dir);
void        Pc_CoopMusic_Reset(void);
int         Pc_CoopMusic_IsDefault(void);
/* Guest: reboot into another map, keeping the game (Teleport to Host / Bring Here). */
void        Pc_CoopMenu_RequestWarp(int mapIdx, int x, int z, short rotY);
/* The host loaded a save (or we just joined their game): reboot into it. */
void        Pc_CoopMenu_RequestReboot(const void* savegame);
/* Living-world invites (sh_net_invite.c): open a private room on the living
 * world server for the guest (0 when no server is configured), join one by
 * its code, and turn the running single-player game into the co-op host game
 * by rebooting into it where we stand. */
int         Pc_CoopMenu_InviteHost(void);
void        Pc_CoopMenu_InviteJoin(int code);
void        Pc_CoopMenu_RequestHostReboot(void);
/* Invites (sh_net_invite.c): the in-game "host from here or from the lobby"
 * question, the host setup at the title, the page that answers an invite,
 * joining a room by code from the menus (or once a game has gone back to the
 * title), and showing the lobby of the room we are in after that reset. */
void        Pc_CoopMenu_OpenInviteHostChoice(void);
void        Pc_CoopMenu_OpenHostForInvite(void);
void        Pc_CoopMenu_OpenInviteAnswer(void);
void        Pc_CoopMenu_JoinAtTitle(int code);
void        Pc_CoopMenu_LobbyAtTitle(void);
void        Pc_CoopMenu_InviteTick(void);
/* Everyone on the server as a menu page (the touch P button, the M menu's
 * Player List; invite = 1 picks someone to invite). The map button refreshes it. */
void        Pc_CoopMenu_OpenOnline(int invite);
void        Pc_CoopMenu_MapPressed(void);
/* One row of that page, for the renderer; gray = cannot be invited (hosting). */
int         Pc_CoopMenu_OnlineEntry(int i, char* name, int nameCap, unsigned int* tag, unsigned long long* id,
                                    char* where, int whereCap, char* status, int statusCap, int* ping, int* gray);

#ifdef __cplusplus
}
#endif

#endif /* PC_COOP_MENU_H */
