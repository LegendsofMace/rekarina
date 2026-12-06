// The achievements' screen and toast in the game's own look (ui/achievements_page.cpp): the menu's Achievements tab and
// the notice of an unlock while playing. Present path only (menu.cpp), under the present lock.
#pragma once
#include "imgui.h"

extern "C" {
#include "ui/menu.h"
}

struct AchHints {
    const char *l, *r;          // the buttons that switch the two lists (L / R, Q / E)
    const char *back;           // the button that leaves the screen (B, Esc)
    const char *prev, *next;    // the menu's tabs L on the first list and R on the second lead to (their names)
    const char *lists, *menu;   // the guide's words: the lists' keys ("Section"), the way back ("Menu")
};

// The whole screen while the Achievements tab is open. What the player asked: ACH_STAY, ACH_PREV_TAB (L on the first
// list), ACH_NEXT_TAB (R on the second), ACH_BACK (B, Esc: back to the menu's tab the screen was opened from; there a
// second B or Esc closes the menu, as on its other tabs).
enum { ACH_STAY, ACH_PREV_TAB, ACH_NEXT_TAB, ACH_BACK };
int ach_page_frame(const MenuTarget *t, float scale, const AchHints &h);
// The toast of an unlock: each overlay frame; it shows while the menu is closed and waits while it is open. True while
// it draws.
bool ach_toast_frame(const MenuTarget *t, float scale, bool menu_open);
bool ach_toast_waiting(void);   // an unlock waits for its toast or one shows: the overlay frame has to run
// The game's faces into the font atlas (menu.cpp fonts_up, before the atlas is built); nothing for a CJK menu, whose
// own fonts stay.
void ach_page_fonts(ImFontAtlas *fa, float scale, const char *menu_lang);
// The faces, or the foes' words, were read after the atlas was made: make it again (behind a loading screen, or at the
// next opening).
bool ach_page_fonts_stale(void);
// The foes' words (Japanese, Korean or Chinese) for the glyphs of the game language's system font (menu.cpp fonts_up,
// once per atlas): the atlas is marked made with them or without.
const char *ach_page_foe_words(void);
void ach_page_vk_release(void);    // the textures go before the device does (menu.cpp menu_vk_release)
