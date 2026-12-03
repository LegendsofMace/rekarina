// The mouse in OoT's own menus (the pause screen, the title's lists, the options, the save dialogs, the talk choices):
// while a menu screen with a focused button is in front and the keyboard and mouse were used last, the Windows pointer
// is released and shown (menu_cursor.c set_pointer), the button under it takes the focus as the pad would move it, a
// left click on a button is A on it, a right click is B, the wheel turns the pause screen's pages (L, R) and steps
// through other lists (up, down), and the pause screen's L and R signs and the Back prompt take a click.
//
// What the game does and where was read from the Longshot project's game/oot_menu.c (GPL-3.0: read for behaviour, this
// is our own code). Its build of the game has the same main as ours: its f_X is our main + (X - 0x80020000).
// - main+0x2d1380 updates every menu screen once a frame (x0 the screen; several of the game's threads run screens);
//   the site menumouse (recomp/patches-oot-v111.txt) calls oot_menu_update there, after its prologue.
// - A screen's buttons: a list whose head is at screen+136 and first node at +144; a node's entry is the node minus the
//   int at screen+156, the entry's button at entry+24, the next node at node+8. A screen whose focus manager
//   (*(*(screen+32)+96)) is 0 takes no pad input.
// - A button's byte at +56 is not 0 while it has the focus. Its hit box (*(button+0x58)) holds the global matrix at
//   +0x28 (3 x 4 by column: x scale [0], y scale [4], translation [9], [10]) and its rectangle (x, y, w, h) at +0x84, in
//   the layout's units: 3840 x 2160, the origin at the middle, y up (the matrix is 0 while its page is not shown).
//   A slot's second box (+0xb0 on: scale at +0xd8, centre at +0xfc) is centred on its picture; a hit box that covers a
//   side of the picture only is taken mirrored about that centre too.
// - main+0x86ffc0(screen, button, 0) gives a button the focus, as the game's own screens do.
// - The pause screen's object has the vtable at main+0x4bebaa8; its tab bar has no buttons of the list: the L sign at x
//   -1100..-926, the R sign at 942..1100, y 900..1080. The Back prompt sits at x 1600..1900, y -1080..-960 on the
//   screens that have one.
// REKARINA_MENU_CURSOR (live, default 1; the TotK row's key): 0 leaves the menus to the keys and the pad.
// REKARINA_MENU_MOUSE_LOG=1: the screens, the focus changes and the clicks into the log.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#include "input_wsys.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "layout.h"
#include "patches.h"
#endif

#if defined(GAME_OOT) && defined(RT_PATCH_PAGE)

#define HOST_MENU_UPDATE (RT_PATCH_PAGE + 0xcf0)
#define FOCUS_SET (MOD_MAIN_BASE + 0x86ffc0ull)
#define PAUSE_VTABLE (MOD_MAIN_BASE + 0x4bebaa8ull)
// The item choice held open with R in play (a carousel turned by the d-pad): a screen with a focused button, yet play
// goes on under it and the mouse stays the camera's.
#define ITEM_CHOICE_VTABLE (MOD_MAIN_BASE + 0x4bed430ull)
// The ocarina's list of songs, shown while ZL is held with the ocarina out (13 buttons in an arc; the screen comes with
// the ocarina and takes the focus with ZL): taken as a menu, it released the pointer, mouse buttons stop counting while
// the pointer is free (input.c poll_merged), so the right button's ZL let go and the list closed at once; Z held it
// open (xe.nei, 2026-12-01). Like the item choice, it leaves the mouse to play.
#define SONG_LIST_VTABLE (MOD_MAIN_BASE + 0x4bea4f8ull)

static int rd(uint64_t a, void *out, size_t n) { return a >= 0x10000 && a < RT_ADDRESS_LIMIT && plat_mem_read(a, out, n); }
static uint64_t rd64(uint64_t a) {
    uint64_t v = 0;
    return rd(a, &v, 8) ? v : 0;
}

static int log_on(void) {
    static int on = -1;
    if (on < 0) on = cfg_env("REKARINA_MENU_MOUSE_LOG") != NULL;
    return on;
}

static int setting_on(void) {
    const char *v = cfg_get("REKARINA_MENU_CURSOR"), *in = cfg_get("REKARINA_INPUT");
    return !(v && !strcmp(v, "0")) && !(in && !strcmp(in, "none"));
}

// ---- a screen's buttons and their boxes
enum { MAX_BUTTONS = 128 };
typedef struct { float x0, y0, x1, y1; } Box;

static int buttons_of(uint64_t screen, uint64_t *out) {
    const uint64_t head = screen + 136;
    int32_t off = 0;
    if (!rd(screen + 156, &off, 4)) return 0;
    uint64_t node = rd64(screen + 144);
    int n = 0;
    for (int guard = 0; node && node != head && guard < 400; guard++) {
        uint64_t button = rd64(node - (uint64_t)(int64_t)off + 24);
        if (button && n < MAX_BUTTONS) out[n++] = button;
        node = rd64(node + 8);
    }
    return n;
}

static int focused(uint64_t button) {
    uint8_t s = 0;
    return rd(button + 56, &s, 1) && s;
}

static int button_box(uint64_t button, Box *r) {
    float m[12], b[4], s2 = 0, c[2];
    uint64_t box = rd64(button + 0x58);
    if (!box || !rd(box + 0x28, m, sizeof m) || !rd(box + 0x84, b, sizeof b)) return 0;
    float sx = m[0], sy = m[4], tx = m[9], ty = m[10];
    if (!(sx > 1e-3f) || !(sy > 1e-3f) || !(b[2] > 0) || !(b[3] > 0) || !isfinite(tx) || !isfinite(ty)) return 0;
    r->x0 = tx + sx * b[0], r->x1 = tx + sx * (b[0] + b[2]);
    r->y0 = ty + sy * b[1], r->y1 = ty + sy * (b[1] + b[3]);
    if (rd(box + 0xd8, &s2, 4) && s2 > 1e-3f && rd(box + 0xfc, c, sizeof c) && isfinite(c[0]) && isfinite(c[1])) {
        float w = r->x1 - r->x0, h = r->y1 - r->y0, cx = (r->x0 + r->x1) / 2, cy = (r->y0 + r->y1) / 2;
        if (fabsf(c[0] - cx) < w && fabsf(c[1] - cy) < h) {   // the picture's centre near the box: both sides of it
            r->x0 = fminf(r->x0, 2 * c[0] - r->x1), r->x1 = fmaxf(r->x1, 2 * c[0] - r->x0);
            r->y0 = fminf(r->y0, 2 * c[1] - r->y1), r->y1 = fmaxf(r->y1, 2 * c[1] - r->y0);
        }
    }
    return 1;
}

// The boxes as the mouse takes them: a box under 100 x 100 (a mark beside a line of text in the title's lists) made
// 1100 wide about its centre; boxes one above the other (centres under 60 apart across) grown to meet halfway over a
// gap under 240, and a column's end rows by the gap they have to their neighbour, so a list has no dead lines.
static int boxes_of(uint64_t screen, uint64_t *btn, Box *box) {
    uint64_t all[MAX_BUTTONS];
    int k = buttons_of(screen, all), n = 0;
    for (int i = 0; i < k; i++)
        if (button_box(all[i], &box[n])) btn[n++] = all[i];
    for (int i = 0; i < n; i++)
        if (box[i].x1 - box[i].x0 < 100 && box[i].y1 - box[i].y0 < 100) {
            float cx = (box[i].x0 + box[i].x1) / 2;
            box[i].x0 = cx - 550, box[i].x1 = cx + 550;
        }
    Box out[MAX_BUTTONS];
    for (int i = 0; i < n; i++) {
        float cx = (box[i].x0 + box[i].x1) / 2, above = -1, below = -1;
        for (int j = 0; j < n; j++) {
            float ox = (box[j].x0 + box[j].x1) / 2, up = box[j].y0 - box[i].y1, down = box[i].y0 - box[j].y1;
            if (j == i || fabsf(ox - cx) > 60) continue;
            if (up >= 0 && up < 240 && (above < 0 || up < above)) above = up;
            if (down >= 0 && down < 240 && (below < 0 || down < below)) below = down;
        }
        out[i] = box[i];
        if (above >= 0) out[i].y1 += above / 2;
        if (below >= 0) out[i].y0 -= below / 2;
        if (above >= 0 && below < 0) out[i].y0 -= above / 2;
        if (below >= 0 && above < 0) out[i].y1 += below / 2;
    }
    memcpy(box, out, (size_t)n * sizeof *out);
    return n;
}

// The button under (x, y), the smallest box that holds it (a slot inside a panel); 0 none.
static uint64_t hit_test(uint64_t screen, float x, float y) {
    uint64_t btn[MAX_BUTTONS];
    Box box[MAX_BUTTONS];
    int n = boxes_of(screen, btn, box);
    uint64_t hit = 0;
    float best = 0;
    for (int i = 0; i < n; i++) {
        if (x < box[i].x0 || x > box[i].x1 || y < box[i].y0 || y > box[i].y1) continue;
        float area = (box[i].x1 - box[i].x0) * (box[i].y1 - box[i].y0);
        if (!hit || area < best) hit = btn[i], best = area;
    }
    return hit;
}

// 1 when one of the screen's buttons has the focus and is shown.
static int has_focus(uint64_t screen) {
    uint64_t btn[MAX_BUTTONS];
    int n = buttons_of(screen, btn);
    Box b;
    for (int i = 0; i < n; i++)
        if (focused(btn[i]) && button_box(btn[i], &b)) return 1;
    return 0;
}

// The pause screen's page of a button, from the page object's name (the object at *(button+32), or at
// *(*(button+32)+48) when the byte at +65 has 0x20; its name at *(*(*(obj+128)+248)+24)): 0 Collection, 1 Equipment,
// 2 Items, 3 System; -1 another or none.
static int page_of(uint64_t button) {
    static const char *const pages[4] = {"PaCollectMenu_00", "PaEquipmentMenu_00", "PaItemMenu_00", "PaSystemMenu_00"};
    uint8_t flags = 0;
    if (!rd(button + 65, &flags, 1)) return -1;
    uint64_t obj = rd64((flags & 0x20) ? rd64(button + 32) + 48 : button + 32);
    uint64_t s = rd64(rd64(rd64(obj + 128) + 248) + 24);
    char name[24] = {0};
    if (!s || !rd(s, name, sizeof name - 1)) return -1;
    for (int i = 0; i < 4; i++)
        if (!strncmp(name, pages[i], strlen(pages[i])) && !name[strlen(pages[i])]) return i;
    return -1;
}

// The page shown: the page of the screen's focused button (-1 none known).
static int page_now(uint64_t screen) {
    uint64_t btn[MAX_BUTTONS];
    int n = buttons_of(screen, btn);
    Box b;
    for (int i = 0; i < n; i++)
        if (focused(btn[i]) && button_box(btn[i], &b)) return page_of(btn[i]);
    return -1;
}

// ---- a call of the game's own code from the site, with every register as the site had it
static uint64_t guest_call3(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2) {
    uint64_t x[32], sp = c->sp, pc = c->pc, nzcv = c->nzcv;
    __uint128_t v[32];
    memcpy(x, c->x, sizeof x);
    memcpy(v, c->v, sizeof v);
    uint64_t r = rt_call(c, fn, 3, a0, a1, a2);
    memcpy(c->x, x, sizeof x);
    memcpy(c->v, v, sizeof v);
    c->sp = sp, c->pc = pc, c->nzcv = nzcv;
    return r;
}

// ---- the screens seen, and the one in front
// The menu in front: of the screens updated in the last 100 ms that have a focused button shown (or lost it under
// 0.5 s ago: a list between two rows), the one first seen last (a dialog over the screen that opened it). Whether a
// screen has a focused button is looked at every sixth update (each look reads its list).
typedef struct { uint64_t screen, vt, first, seen, lost; int focus; unsigned n; } Seen;
static Seen seen[24];
static PlatMutex seen_lock = PLAT_MUTEX_INIT;
static volatile uint64_t g_front, g_front_ns;   // the front menu screen and plat_now_ns of its last update
static volatile int32_t g_active;               // oot_menu_mouse_poll: the pointer is the menu's now
static volatile int32_t g_wheel;                // wheel notches the poll took for the menu, not yet used
static volatile uint64_t g_pause_ns;            // plat_now_ns of the pause screen's last update with a focused button

// vk_texture.c (the eviction sweeps): 1 while the pause screen is shown (updated in the last quarter second with a
// focused button: the test the front screen takes, so a pause screen object that is only kept is not counted).
int oot_pause_shown(void) {
    uint64_t at = __atomic_load_n(&g_pause_ns, __ATOMIC_RELAXED);
    return at && plat_now_ns() - at < 250000000ull;
}

static Seen *seen_of(uint64_t screen, uint64_t now) {
    Seen *old = NULL;
    for (int i = 0; i < 24; i++) {
        if (seen[i].screen == screen) return &seen[i];
        if (!old || seen[i].seen < old->seen) old = &seen[i];
    }
    memset(old, 0, sizeof *old);
    old->screen = screen, old->first = now, old->vt = rd64(screen);
    if (log_on())
        rt_log("menu mouse: a screen %#llx (vtable main+%#llx)%s", (unsigned long long)screen,
               (unsigned long long)(old->vt - MOD_MAIN_BASE), old->vt == PAUSE_VTABLE ? ", the pause screen" : "");
    return old;
}

// ---- pad presses the mouse asks for, given to the game by the poll
typedef struct { uint64_t bit, from, to; } Tap;
static Tap taps[16];
static int ntaps;
static PlatMutex tap_lock = PLAT_MUTEX_INIT;

static void tap(int button, uint64_t delay_ms, uint64_t hold_ms) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&tap_lock);
    uint64_t from = now + delay_ms * 1000000ull;
    for (int i = 0; i < ntaps; i++)   // the same button again starts once the last press of it is let go
        if (taps[i].bit == 1ull << button && taps[i].to + 60000000ull > from) from = taps[i].to + 60000000ull;
    if (ntaps < 16) taps[ntaps].bit = 1ull << button, taps[ntaps].from = from, taps[ntaps++].to = from + hold_ms * 1000000ull;
    plat_mutex_unlock(&tap_lock);
}

// DEBUG-MENUMOUSESIM: REKARINA_MENU_MOUSE_SIM=<ms>:<x>,<y>[:L|R|W<n>];... the pointer from a list instead of the mouse,
// in the layout's units, from the first update of a front screen on (ms after it), with the menu taken as the mouse's
// whatever the window and the last device are: a test of the hover, the clicks and the wheel without the real mouse.
static struct { uint64_t ms; float x, y; char act; int wheel; } sim[32];
static int nsim = -1, sim_next;
static uint64_t sim_t0;
static int sim_on(void) {
    if (nsim >= 0) return nsim > 0;
    nsim = 0;
    const char *e = cfg_env("REKARINA_MENU_MOUSE_SIM");
    for (const char *p = e; p && *p && nsim < 32;) {
        unsigned long long ms;
        float x, y;
        int used = 0;
        if (sscanf(p, "%llu:%f,%f%n", &ms, &x, &y, &used) != 3) break;
        p += used;
        sim[nsim].ms = ms, sim[nsim].x = x, sim[nsim].y = y, sim[nsim].act = 0, sim[nsim].wheel = 0;
        if (*p == ':') {
            p++;
            sim[nsim].act = *p;
            if (*p == 'W') sim[nsim].wheel = (int)strtol(p + 1, (char **)&p, 10);
            else if (*p) p++;
        }
        nsim++;
        while (*p && *p != ';') p++;
        if (*p == ';') p++;
    }
    if (nsim) rt_log("menu mouse: %d simulated pointer events (REKARINA_MENU_MOUSE_SIM)", nsim);
    return nsim > 0;
}

// ---- the site: a menu screen's update
static void menu_update(Cpu *c) {
    uint64_t screen = c->x[0], now = plat_now_ns();
    if (!screen || (screen & 7) || screen >= RT_ADDRESS_LIMIT) return;
    plat_mutex_lock(&seen_lock);
    Seen *me = seen_of(screen, now);
    me->seen = now;
    if (me->n++ % 6 == 0) {
        int had = me->focus;
        me->focus = me->vt != ITEM_CHOICE_VTABLE && me->vt != SONG_LIST_VTABLE && rd64(rd64(screen + 32) + 96) &&
                    has_focus(screen);
        if (had && !me->focus) me->lost = now;
        if (log_on() && had != me->focus)
            rt_log("menu mouse: screen %#llx %s a focused button", (unsigned long long)screen, me->focus ? "has" : "lost");
    }
    const Seen *front = NULL;
    for (int i = 0; i < 24; i++)
        if (seen[i].screen && now - seen[i].seen < 100000000ull && (seen[i].focus || now - seen[i].lost < 500000000ull) &&
            (!front || seen[i].first > front->first))
            front = &seen[i];
    int mine = front == me, pause = me->vt == PAUSE_VTABLE;
    if (mine) __atomic_store_n(&g_front, screen, __ATOMIC_RELAXED), __atomic_store_n(&g_front_ns, now, __ATOMIC_RELAXED);
    if (pause && (me->focus || now - me->lost < 500000000ull)) __atomic_store_n(&g_pause_ns, now, __ATOMIC_RELAXED);
    plat_mutex_unlock(&seen_lock);
    if (!mine) return;
    {   // REKARINA_MENU_MOUSE_LOG: the front screen's buttons and their boxes, when it comes in front and every 2 s
        static uint64_t logged, logged_ns;
        if (log_on() && (logged != screen || now - logged_ns > 2000000000ull)) {
            logged = screen, logged_ns = now;
            uint64_t all[MAX_BUTTONS];
            int n = buttons_of(screen, all);
            char line[1800];
            int k = snprintf(line, sizeof line, "menu mouse: front screen %#llx: %d buttons:", (unsigned long long)screen, n);
            for (int i = 0; i < n && k < (int)sizeof line - 48; i++) {
                Box bx;
                if (button_box(all[i], &bx))
                    k += snprintf(line + k, sizeof line - k, " [%.0f %.0f %.0f %.0f%s]", bx.x0, bx.y0, bx.x1, bx.y1,
                                  focused(all[i]) ? " F" : "");
                else
                    k += snprintf(line + k, sizeof line - k, " [-]");
            }
            rt_log("%s", line);
        }
    }

    // the pointer's moves and clicks (this screen's thread; one screen in front, so one thread at a time)
    static int was_active, held_l, held_r;
    static float last_x, last_y;
    static uint64_t asked;   // the button the mouse gave the focus last, until the mouse moves on
    static int tab_goal = -1;   // a page of the pause screen whose tab was clicked
    static uint64_t tab_since, tab_step;
    int active = __atomic_load_n(&g_active, __ATOMIC_RELAXED);
    int l = ikb_down(KEY_MOUSE_L), r = ikb_down(KEY_MOUSE_R), click_l = active && l && !held_l, click_r = active && r && !held_r;
    held_l = l, held_r = r;
    int wheel = __atomic_exchange_n(&g_wheel, 0, __ATOMIC_RELAXED);
    float nx, ny, rect[4], px, py, x, y;
    if (sim_on()) {   // DEBUG-MENUMOUSESIM: the pause screen's only
        static float sx = 0, sy = 0;
        if (!pause) return;
        if (!sim_t0) sim_t0 = now;
        click_l = click_r = 0;
        while (sim_next < nsim && (now - sim_t0) / 1000000ull >= sim[sim_next].ms) {
            sx = sim[sim_next].x, sy = sim[sim_next].y;
            click_l |= sim[sim_next].act == 'L', click_r |= sim[sim_next].act == 'R', wheel += sim[sim_next].wheel;
            rt_log("menu mouse: simulated event %d at %llu ms: (%.0f, %.0f) %c", sim_next,
                   (unsigned long long)((now - sim_t0) / 1000000ull), sx, sy, sim[sim_next].act ? sim[sim_next].act : '-');
            sim_next++;
        }
        x = sx, y = sy, px = x / 3840.0f + 0.5f, py = 0.5f - y / 2160.0f;
    } else {
        if (!active || !ikb_pointer(&nx, &ny) || !gfx_picture_rect(rect) || rect[2] <= 0 || rect[3] <= 0) {
            was_active = 0;
            return;
        }
        px = (nx - rect[0]) / rect[2], py = (ny - rect[1]) / rect[3];
        x = (px - 0.5f) * 3840.0f, y = (0.5f - py) * 2160.0f;
    }
    int moved = was_active && (fabsf(x - last_x) > 2 || fabsf(y - last_y) > 2);
    if (!was_active) asked = 0;   // the pointer has just come: no hover until it moves
    was_active = 1, last_x = x, last_y = y;
    if (px < 0 || px > 1 || py < 0 || py > 1) return;   // off the picture (a letterbox's bars)

    uint64_t hit = moved || click_l ? hit_test(screen, x, y) : 0;
    int just = 0;
    if (hit && moved && hit != asked && !focused(hit)) {
        guest_call3(c, FOCUS_SET, screen, hit, 0);
        asked = hit, just = 1;
        if (log_on()) rt_log("menu mouse: (%.0f, %.0f): the focus to button %#llx", x, y, (unsigned long long)hit);
    }
    if (click_l && hit) {
        if (!focused(hit) && hit != asked) guest_call3(c, FOCUS_SET, screen, hit, 0), asked = hit, just = 1;
        tap(B_A, just ? 50 : 0, 80);   // A once the focus has landed
        if (log_on()) rt_log("menu mouse: click (%.0f, %.0f): A on button %#llx", x, y, (unsigned long long)hit);
    } else if (click_l) {
        const char *what = NULL;
        if (y > -1080 && y < -960 && x >= 1600 && x < 1900) tap(B_B, 0, 80), what = "the Back prompt: B";
        else if (pause && y > 900 && y < 1080 && x >= -1100 && x < -926) tap(B_L, 0, 120), what = "the L sign";
        else if (pause && y > 900 && y < 1080 && x >= 942 && x <= 1100) tap(B_R, 0, 120), what = "the R sign";
        else if (pause && y > 900 && y < 1080 && x >= -926 && x < 942) {   // a page's name: L or R toward it, below
            tab_goal = x < -462 ? 0 : x < 6 ? 1 : x < 474 ? 2 : 3, tab_since = now, tab_step = 0;
            what = "a tab";
        }
        if (log_on() && what) rt_log("menu mouse: click (%.0f, %.0f): %s", x, y, what);
    }
    // A tab clicked: L or R one at a time toward its page, each once the page before has come and the focus with it
    // (a press while a page slides in is lost); given up after 4 s.
    if (tab_goal >= 0) {
        int cur = pause ? page_now(screen) : -1;
        if (!pause || cur == tab_goal || now - tab_since > 4000000000ull) tab_goal = -1;
        else if (cur >= 0 && now - tab_step > 350000000ull) {
            tap(cur > tab_goal ? B_L : B_R, 0, 120), tab_step = now;
            if (log_on()) rt_log("menu mouse: tab: page %d toward %d", cur, tab_goal);
        }
    }
    if (click_r) tap(B_B, 0, 80);
    for (int i = 0; wheel && i < (wheel < 0 ? -wheel : wheel) && i < 4; i++)   // a notch a press, 120 ms apart
        tap(pause ? (wheel > 0 ? B_L : B_R) : (wheel > 0 ? B_UP : B_DOWN), 0, 60);
}

// Each pad read (menu_cursor.c menu_cursor_poll, the game's thread): 1 while a menu of the game has the pointer; the
// presses the mouse asked for go into this read.
int oot_menu_mouse_poll(uint64_t *buttons) {
    static int said;
    if (!said) said = 1, rt_log("menu mouse: on (REKARINA_MENU_CURSOR=0 turns it off)");
    uint64_t now = plat_now_ns();
    int wheel = ikb_wheel_take();
    static int set = -2;
    if (set == -2) set = rt_patch_set("menumouse");
    int on = setting_on() && rt_patch_enabled(set) &&
             now - __atomic_load_n(&g_front_ns, __ATOMIC_RELAXED) < 100000000ull &&
             ((ikb_foreground() && input_kbm_last()) || sim_on());
    __atomic_store_n(&g_active, on, __ATOMIC_RELAXED);
    if (on && wheel) __atomic_add_fetch(&g_wheel, wheel, __ATOMIC_RELAXED);
    plat_mutex_lock(&tap_lock);
    for (int i = 0; i < ntaps;) {
        if (now >= taps[i].from && now < taps[i].to && on) *buttons |= taps[i].bit;
        if (now >= taps[i].to || !on) taps[i] = taps[--ntaps];
        else i++;
    }
    plat_mutex_unlock(&tap_lock);
    return on;
}

__attribute__((constructor)) static void oot_menu_mouse_register(void) {
    rt_register_host(HOST_MENU_UPDATE, menu_update);
}

#elif defined(GAME_OOT)
int oot_menu_mouse_poll(uint64_t *buttons) {
    (void)buttons;
    return 0;
}
int oot_pause_shown(void) { return -1; }
#endif
