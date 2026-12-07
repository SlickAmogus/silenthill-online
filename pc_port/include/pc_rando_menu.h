/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PC_RANDO_MENU_H
#define PC_RANDO_MENU_H

/* The Randomizer pages of the multiplayer menu (rows only; pc_coop_menu.c owns
 * the cursor, input and drawing). live = the host of a running game: only the
 * options that can change mid-run. */

#define PC_RANDO_MENU_STAY      0
#define PC_RANDO_MENU_LEAVE     1 /* back out of the randomizer pages */
#define PC_RANDO_MENU_EDIT_SEED 2 /* the caller opens its text field for a seed */

void        Pc_RandoMenu_Open(int live);
int         Pc_RandoMenu_RowCount(void);
const char* Pc_RandoMenu_Title(void);
const char* Pc_RandoMenu_Hint(int sel);
void        Pc_RandoMenu_RowText(int sel, char* out, int cap);
int         Pc_RandoMenu_Adjust(int sel, int dir);
int         Pc_RandoMenu_Confirm(int sel, int* newSel);
int         Pc_RandoMenu_Cancel(int* newSel);
void        Pc_RandoMenu_SetSeed(int seed);

#endif
