// The game's own interface art for the achievements screen and toast (oot_game_art.c): textures of its menus, item
// icons and text faces, read from the player's dump at runtime; nothing of it is in the repository.
#ifndef OOT_GAME_ART_H
#define OOT_GAME_ART_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// RGBA8 (straight alpha), rows top down; NULL rgba: none. Kept for the session: the menu uploads them again after a
// device loss.
typedef struct { int w, h; uint8_t *rgba; } ArtImage;

enum {
    ART_HEADER,          // the pause menu's header band (its lower edge curves; game_art_band_edge)
    ART_TAB,             // the open tab's plate (grey: the caller tints it)
    ART_PANEL,           // the Settings screen's wood panel
    ART_CAPTION,         // the caption box beside it (a soft shadow margin round the box)
    ART_SWIRL,           // the separator's ornament (a mask)
    ART_GRAIN,           // the noise the rows' fill carries (a mask)
    ART_BANNER,          // the "Thread of Time" banner: the plate (a mask) ...
    ART_BANNER_DECO,     // ... its grain and rim (a mask) ...
    ART_BANNER_SHADOW,   // ... and its shadow (a mask)
    ART_N
};
// The masks come as white with the value in alpha, so an ImGui colour tints them.

enum { FACE_TEXT, FACE_TITLE, FACE_N };
enum { FACES_DEFAULT, FACES_RUSSIAN, FACE_SETS };   // the game's default faces (Latin) and its Russian ones

// Loads everything on the calling thread (the achievements' thread; about a second, a few megabytes of memory while it
// runs). icons: the item icons to load by name. 1 when the textures came (some icons or faces may be missing).
int game_art_load(const char *const *icons, int n_icons);
int game_art_state(void);                       // 0 not loaded yet, 1 loaded, -1 failed (the screen draws without it)
const ArtImage *game_art(int id);
const ArtImage *game_art_icon(const char *name);   // NULL when not loaded
// The game's text faces as OpenType bytes (their .bfotf unscrambled), kept for the session; *n bytes, NULL when none.
// set: FACES_DEFAULT (Cetra Display Pro: Latin) or FACES_RUSSIAN (Clarimo UD PE: Latin and Cyrillic).
const uint8_t *game_art_face(int face, int set, size_t *n);
// The band's lower edge in ART_HEADER, per column of that texture (its last opaque row), for the open tab's slant.
const int16_t *game_art_band_edge(void);

#ifdef __cplusplus
}
#endif
#endif
