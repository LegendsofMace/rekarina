// The Win32 back end of the keyboard and the mouse (input_wsys.h; input.c merges them with the gamepad): Win32 virtual
// keys to the key ids of input_map.h, the mouse camera's motion (raw input, WM_INPUT; or the hidden cursor's motion with
// REKARINA_MOUSE_RAW=0) and the cursor capture. Keys and their map: docs/controls.md.
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "input_win.h"
#include "input_map.h"
#include "input_wsys.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "ui/menu.h"
#include "vk.h"

// Win32 virtual key of a key id (the one place that knows them), 0 for an id without a key.
static int key_vk(int key) {
    if (key >= KEY_A && key <= KEY_Z) return 'A' + (key - KEY_A);
    if (key >= KEY_0 && key <= KEY_9) return '0' + (key - KEY_0);
    if (key >= KEY_NUM0 && key <= KEY_NUM9) return VK_NUMPAD0 + (key - KEY_NUM0);
    switch (key) {
    case KEY_SPACE: return VK_SPACE;
    case KEY_TAB: return VK_TAB;
    case KEY_LSHIFT: return VK_LSHIFT;
    case KEY_LCTRL: return VK_LCONTROL;
    case KEY_UP: return VK_UP;
    case KEY_DOWN: return VK_DOWN;
    case KEY_LEFT: return VK_LEFT;
    case KEY_RIGHT: return VK_RIGHT;
    case KEY_MOUSE_L: return VK_LBUTTON;
    case KEY_MOUSE_R: return VK_RBUTTON;
    case KEY_MOUSE_M: return VK_MBUTTON;
    case KEY_MOUSE_X1: return VK_XBUTTON1;
    case KEY_MOUSE_X2: return VK_XBUTTON2;
    case KEY_ENTER: return VK_RETURN;
    case KEY_BACKSPACE: return VK_BACK;
    case KEY_RSHIFT: return VK_RSHIFT;
    case KEY_RCTRL: return VK_RCONTROL;
    case KEY_LALT: return VK_LMENU;
    case KEY_CAPSLOCK: return VK_CAPITAL;
    case KEY_INSERT: return VK_INSERT;
    case KEY_DELETE: return VK_DELETE;
    case KEY_HOME: return VK_HOME;
    case KEY_END: return VK_END;
    case KEY_PAGEUP: return VK_PRIOR;
    case KEY_PAGEDOWN: return VK_NEXT;
    case KEY_F2: return VK_F2;
    case KEY_F3: return VK_F3;
    case KEY_F4: return VK_F4;
    case KEY_F5: return VK_F5;
    case KEY_F6: return VK_F6;
    case KEY_F7: return VK_F7;
    case KEY_F9: return VK_F9;
    case KEY_F12: return VK_F12;
    case KEY_NUM_ADD: return VK_ADD;
    case KEY_NUM_SUB: return VK_SUBTRACT;
    case KEY_NUM_MUL: return VK_MULTIPLY;
    case KEY_NUM_DIV: return VK_DIVIDE;
    case KEY_NUM_DECIMAL: return VK_DECIMAL;
    case KEY_MINUS: return VK_OEM_MINUS;
    case KEY_EQUALS: return VK_OEM_PLUS;
    case KEY_LBRACKET: return VK_OEM_4;
    case KEY_RBRACKET: return VK_OEM_6;
    case KEY_SEMICOLON: return VK_OEM_1;
    case KEY_APOSTROPHE: return VK_OEM_7;
    case KEY_COMMA: return VK_OEM_COMMA;
    case KEY_PERIOD: return VK_OEM_PERIOD;
    case KEY_SLASH: return VK_OEM_2;
    case KEY_BACKSLASH: return VK_OEM_5;
    case KEY_GRAVE: return VK_OEM_3;
    }
    return 0;
}

uint32_t input_key_char(int key) {
    if (key < KEY_MINUS || key > KEY_GRAVE) return 0;
    return MapVirtualKeyW((UINT)key_vk(key), MAPVK_VK_TO_CHAR) & 0x7fffffffu;   // the top bit marks a dead key
}

// ---- mouse camera: raw motion accumulated by the window thread, one stick sample per presented frame
static volatile LONG mouse_dx, mouse_dy;   // raw counts since the last frame sample
static volatile LONG mouse_travel;          // raw counts moved in total, captured or not (ikb_mouse_travel)
static volatile LONG mouse_wheel;           // the wheel's turn not yet taken (ikb_wheel_take), 120 a notch
static volatile LONG cur_captured;         // cursor hidden and confined to the client area
static volatile LONG cur_centred;          // cursor mode: cursor_take put the cursor in the middle since the capture began
static volatile LONG cur_active;           // WM_ACTIVATEAPP: the window's application is active

// REKARINA_MOUSE_RAW (default 1, live). 1: the camera takes the raw counts of WM_INPUT, which the Windows pointer speed and
// "Enhance pointer precision" (its acceleration) never touch. 0: it takes how far the hidden cursor moved, both of them
// applied, for a player who wants the desktop's feel (on a touchpad, say). WM_INPUT asks on every message, so the parsed
// value is kept until cfg_version changes; two threads that parse at once store the same value, and one that stored an
// older version number parses again at its next call.
static volatile LONG raw_mode = -1;
static volatile LONG raw_seen;
static int mouse_raw(void) {
    unsigned v = cfg_version();
    LONG r = raw_mode;
    if (r < 0 || (unsigned)raw_seen != v) {
        r = cfg_bool("REKARINA_MOUSE_RAW") != 0;
        InterlockedExchange(&raw_seen, (LONG)v);
        InterlockedExchange(&raw_mode, r);
    }
    return (int)r;
}
// The mouse's report rate as the window thread sees it (one WM_INPUT a report, and a WM_MOUSEMOVE beside it): a mouse
// polled at 4 or 8 kHz sends that many a second while it moves. A player saw 60 fps fall to 40 while moving a high-DPI
// mouse; the log names each new highest rate (from 1,000 a second up, doubling), so his log says what his mouse sends.
// Window thread only: no locking.
static void mouse_rate_note(void) {
    static ULONGLONG second;
    static unsigned count, logged = 500;
    ULONGLONG now = GetTickCount64();
    if (now - second >= 1000) {
        if (count >= logged * 2)
            logged = count, rt_log("input: the mouse sent %u raw reports in a second (the window thread handles each)", count);
        second = now, count = 0;
    }
    count++;
}

// Key state (REKARINA_KEY_STATE, default window; read once). window: the window thread keeps which keys and mouse
// buttons are held from WM_INPUT (raw keyboard and mouse), and ikb_down reads that table. async: every read asks
// GetAsyncKeyState, as before 2026-11-28. The game reads the pad about twice a frame on its job threads, and each read
// asked about all 108 keys: 48 us on the 9700X, and 200-320 us while a mouse sent 8,000 reports a second (the system
// handles every report under the same lock; measured with injected zero moves, scratch\n28\mb\flood.c). A player saw
// 60 fps fall to 40 while moving a high-DPI mouse. The table is cleared when the window loses the focus and filled from
// GetAsyncKeyState when it gets it back (a key held through Alt+Tab reads as held, as before). Under Wine the
// async reads stay. If keys come as WM_KEYDOWN but never as raw input, the reads go back to async (logged).
static int key_src = -1;                    // 1 the window table, 0 GetAsyncKeyState
static volatile uint8_t key_held[256];      // virtual key -> 1 while held (window thread writes, any thread reads)
static unsigned legacy_downs, raw_downs;    // window thread: WM_KEYDOWNs and raw key presses seen
static int key_source(void) {
    if (key_src < 0) {
        const char *e = cfg_get("REKARINA_KEY_STATE");
        key_src = !(e && !strcmp(e, "async")) && !plat_is_wine();
    }
    return key_src;
}
static void keys_clear(void) { memset((void *)key_held, 0, sizeof key_held); }
static void keys_seed(void) {
    for (int vk = 1; vk < 256; vk++) key_held[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
}
// A release the window never saw (a switch to the secure desktop by Ctrl+Alt+Del, the lock screen): every IDLE_TICK_MS
// the keys the table holds are asked once more and dropped when no longer down. Only held keys are asked: none or a
// few calls. Window thread.
static void keys_reconcile(void) {
    for (int vk = 1; vk < 256; vk++)
        if (key_held[vk] && !(GetAsyncKeyState(vk) & 0x8000)) key_held[vk] = 0;
}
// The numeric keypad by scan code (no E0 prefix): its digit with Num Lock on, its navigation key with it off, as
// GetAsyncKeyState reports them. A release clears both, so a Num Lock change while a key is held leaves nothing held.
static int numpad_vk(int sc, int num) {
    static const uint8_t dig[0x54] = {[0x47] = VK_NUMPAD7, [0x48] = VK_NUMPAD8, [0x49] = VK_NUMPAD9, [0x4B] = VK_NUMPAD4,
                                      [0x4C] = VK_NUMPAD5, [0x4D] = VK_NUMPAD6, [0x4F] = VK_NUMPAD1, [0x50] = VK_NUMPAD2,
                                      [0x51] = VK_NUMPAD3, [0x52] = VK_NUMPAD0, [0x53] = VK_DECIMAL};
    static const uint8_t nav[0x54] = {[0x47] = VK_HOME, [0x48] = VK_UP, [0x49] = VK_PRIOR, [0x4B] = VK_LEFT,
                                      [0x4C] = VK_CLEAR, [0x4D] = VK_RIGHT, [0x4F] = VK_END, [0x50] = VK_DOWN,
                                      [0x51] = VK_NEXT, [0x52] = VK_INSERT, [0x53] = VK_DELETE};
    if (sc < 0x47 || sc > 0x53 || !dig[sc]) return 0;
    return num ? dig[sc] : nav[sc];
}

// A raw keyboard report: the left and right Shift, Ctrl and Alt by their scan code and E0 prefix (VKey says only
// VK_SHIFT, VK_CONTROL, VK_MENU); the shift that an E0 prefix carries is the fake one Windows adds around the
// navigation keys with Num Lock on, not a key. Window thread.
static void key_raw(const RAWKEYBOARD *k) {
    int vk = k->VKey, up = (k->Flags & RI_KEY_BREAK) != 0, e0 = (k->Flags & RI_KEY_E0) != 0;
    if (vk <= 0 || vk >= 255 || (k->Flags & RI_KEY_E1)) return;   // E1: the Pause key's sequence, no bindable key
    if (!e0 && numpad_vk(k->MakeCode, 1)) {
        if (up) key_held[numpad_vk(k->MakeCode, 1)] = key_held[numpad_vk(k->MakeCode, 0)] = 0;
        else key_held[numpad_vk(k->MakeCode, GetKeyState(VK_NUMLOCK) & 1)] = 1, raw_downs++;
        return;
    }
    if (vk == VK_SHIFT) {
        if (e0) return;
        vk = k->MakeCode == 0x36 ? VK_RSHIFT : VK_LSHIFT;
    } else if (vk == VK_CONTROL) vk = e0 ? VK_RCONTROL : VK_LCONTROL;
    else if (vk == VK_MENU) vk = e0 ? VK_RMENU : VK_LMENU;
    key_held[vk] = (uint8_t)!up;
    if (!up) raw_downs++;
}
// The mouse buttons of a raw mouse report (the physical buttons, as GetAsyncKeyState reads them).
static void buttons_raw(USHORT f) {
    static const struct { USHORT down, up; int vk; } b[] = {
        {RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_1_UP, VK_LBUTTON}, {RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_2_UP, VK_RBUTTON},
        {RI_MOUSE_BUTTON_3_DOWN, RI_MOUSE_BUTTON_3_UP, VK_MBUTTON}, {RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, VK_XBUTTON1},
        {RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, VK_XBUTTON2},
    };
    for (size_t i = 0; i < sizeof b / sizeof *b; i++) {
        if (f & b[i].down) key_held[b[i].vk] = 1;
        if (f & b[i].up) key_held[b[i].vk] = 0;
    }
}

// Bits: CUR_REL, Esc or activation by a click on the title bar or border: until a client click; CUR_ESC, set with CUR_REL
// by Esc (not when it was already set): closing the menu gives the capture back. One word, changed by one CAS.
enum { CUR_REL = 1, CUR_ESC = 2 };
static volatile LONG cur_rel;
static void cur_rel_update(LONG (*f)(LONG)) {
    LONG o, n;
    do { o = cur_rel; n = f(o); } while (n != o && InterlockedCompareExchange(&cur_rel, n, o) != o);
}
static LONG rel_esc(LONG o) { return o & CUR_REL ? o : CUR_REL | CUR_ESC; }
static LONG rel_title(LONG o) { (void)o; return CUR_REL; }
static LONG rel_clear(LONG o) { (void)o; return 0; }
static LONG rel_menu_closed(LONG o) { return o & CUR_ESC ? 0 : o; }
static volatile LONG cur_suspend;          // F11 or a modal size or move loop under way
static SRWLOCK cur_lock = SRWLOCK_INIT;    // serialises cursor_update (window thread, input_block callers)
// Hide the cursor and confine it to the client area while the window is focused, not suspended, not behind a text entry
// or the menu, and the mouse camera is on; release it otherwise. Safe from any thread.
static void cursor_update(HWND h) {
    AcquireSRWLockExclusive(&cur_lock);
    int want = h && cur_active && !(cur_rel & CUR_REL) && !cur_suspend && input_cursor_allowed() &&
               GetForegroundWindow() == h && !IsIconic(h);
    RECT r;
    POINT tl = {0, 0};
    // The client area may have moved or changed size: cursor_take measures its first motion from the new middle.
    InterlockedExchange(&cur_centred, 0);
    if (want && GetClientRect(h, &r) && ClientToScreen(h, &tl)) {
        RECT clip = {tl.x, tl.y, tl.x + r.right, tl.y + r.bottom};
        ClipCursor(&clip);
        if (!cur_captured) { InterlockedExchange(&mouse_dx, 0); InterlockedExchange(&mouse_dy, 0); }
        InterlockedExchange(&cur_captured, 1);
    } else {
        if (cur_captured) ClipCursor(NULL);
        InterlockedExchange(&cur_captured, 0);
    }
    ReleaseSRWLockExclusive(&cur_lock);
}

int input_cursor_released(void) { return (cur_rel & CUR_REL) != 0; }

void input_cursor_suspend(int on) {
    InterlockedExchange(&cur_suspend, on != 0);
    cursor_update(gfx_window_handle());
}

// The idle cursor (REKARINA_CURSOR_HIDE seconds, default 3, 0 never; live): a cursor that is not captured (the menu is
// open, Esc released it, the mouse camera is off) and rests over the client area that long is hidden until it moves,
// so a player on a gamepad does not keep an arrow in the middle of the picture. Window thread.
enum { IDLE_TIMER = 0x52, IDLE_TICK_MS = 250 };
static ULONGLONG idle_since;   // GetTickCount64 of the last move in the client area
static LPARAM idle_pos = -1;   // its position (WM_MOUSEMOVE's lParam): a message without a move does not count
static int idle_hidden;

static int idle_due(void) {
    int s = cfg_int("REKARINA_CURSOR_HIDE");
    return s > 0 && GetTickCount64() - idle_since >= (ULONGLONG)s * 1000;
}

// Window procedure hook (gfx_window_win.c calls it first). Returns 1 with *res set when the message is fully handled.
int input_window_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res) {
    switch (m) {
    case WM_CREATE: {
        RAWINPUTDEVICE rid = {.usUsagePage = 1, .usUsage = 2, .dwFlags = 0, .hwndTarget = h};   // generic mouse
        if (!RegisterRawInputDevices(&rid, 1, sizeof rid)) rt_log("input: raw mouse registration failed (%lu)", GetLastError());
        if (key_source()) {
            RAWINPUTDEVICE kb = {.usUsagePage = 1, .usUsage = 6, .dwFlags = 0, .hwndTarget = h};   // keyboard
            if (RegisterRawInputDevices(&kb, 1, sizeof kb)) rt_log("input: key state from the window thread (raw input)");
            else key_src = 0, rt_log("input: raw keyboard registration failed (%lu): keys read by GetAsyncKeyState", GetLastError());
        }
        idle_since = GetTickCount64();
        SetTimer(h, IDLE_TIMER, IDLE_TICK_MS, NULL);
        break;
    }
    case WM_MOUSEMOVE:
        if (l != idle_pos) {
            idle_pos = l;
            idle_since = GetTickCount64();
            // WM_SETCURSOR came before this move and kept it hidden: the arrow back now, not at the next move
            if (idle_hidden && !cur_captured) SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
            idle_hidden = 0;
        }
        break;
    case WM_TIMER:
        if (w != IDLE_TIMER) break;
        if (key_src > 0) keys_reconcile();
        if (!idle_hidden && !cur_captured && idle_due()) {
            POINT p;
            int over = 0;
            if (GetCursorPos(&p) && WindowFromPoint(p) == h && ScreenToClient(h, &p)) {
                RECT r;
                over = GetClientRect(h, &r) && PtInRect(&r, p);
            }
            static int logged;   // the first few decisions, for a check from the log
            if (logged < 4 && (over || !logged))
                logged++, rt_log("input: idle cursor: %d s without a move, %s", cfg_int("REKARINA_CURSOR_HIDE"),
                                 over ? "hidden" : "the pointer is outside the window (left alone)");
            if (over) {
                idle_hidden = 1;
                SetCursor(NULL);
            }
        }
        *res = 0;
        return 1;
    case WM_INPUT: {
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)l, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) == (UINT)-1) break;
        if (ri.header.dwType == RIM_TYPEKEYBOARD) {
            if (key_src > 0) key_raw(&ri.data.keyboard);
            break;
        }
        if (ri.header.dwType != RIM_TYPEMOUSE) break;
        if (key_src > 0 && ri.data.mouse.usButtonFlags) buttons_raw(ri.data.mouse.usButtonFlags);
        if (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL)   // (the wheel's turn, 120 a notch: oot_menu_mouse.c)
            InterlockedAdd(&mouse_wheel, (SHORT)ri.data.mouse.usButtonData);
        if (!(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            LONG x = ri.data.mouse.lLastX, y = ri.data.mouse.lLastY;
            InterlockedAdd(&mouse_travel, (x < 0 ? -x : x) + (y < 0 ? -y : y));
            if (cur_captured && mouse_raw()) {
                InterlockedAdd(&mouse_dx, x);
                InterlockedAdd(&mouse_dy, y);
            }
            mouse_rate_note();
        }
        break;   // DefWindowProc must see WM_INPUT for cleanup
    }
    case WM_SETCURSOR:
        if ((cur_captured || idle_hidden) && LOWORD(l) == HTCLIENT) { SetCursor(NULL); *res = TRUE; return 1; }
        break;
    case WM_SYSCOMMAND:   // Alt pressed alone would enter the window menu loop, which stalls the game: Alt is a game key
        if ((w & 0xFFF0) == SC_KEYMENU && l == 0) { *res = 0; return 1; }
        break;
    case WM_KEYDOWN:   // Esc is unbound in the game layout: it releases the cursor and opens the menu (menu_window_msg)
        if (w == VK_ESCAPE && !(cur_rel & CUR_REL)) { cur_rel_update(rel_esc); cursor_update(h); }
        // keys that come as messages but never as raw input (some remapping tool or a compatibility layer): the table
        // would stay empty, so the reads go back to GetAsyncKeyState
        if (key_src > 0 && !(l & (1 << 30)) && ++legacy_downs >= 4 && !raw_downs) {
            key_src = 0;
            rt_log("input: %u key presses came without raw input: keys read by GetAsyncKeyState from now on", legacy_downs);
        }
        break;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:   // client area only; poll_merged drops the click
        if (cur_rel & CUR_REL) { cur_rel_update(rel_clear); cursor_update(h); }
        break;
    case WM_MOUSEACTIVATE:   // sent before WM_ACTIVATEAPP: a title bar or border click must not capture
        if (LOWORD(l) != HTCLIENT) cur_rel_update(rel_title);
        break;
    case WM_ACTIVATEAPP:
        if (!w) cur_rel_update(rel_clear);   // Alt+Tab back in captures again
        if (key_src > 0) { if (w) keys_seed(); else keys_clear(); }
        InterlockedExchange(&cur_active, w != 0);
        cursor_update(h);
        break;
    case WM_SETFOCUS: case WM_KILLFOCUS:
        if (key_src > 0) { if (m == WM_SETFOCUS) keys_seed(); else keys_clear(); }
        cursor_update(h);
        break;
    case WM_SIZE: case WM_MOVE:
        cursor_update(h);
        break;
    case WM_ENTERSIZEMOVE:
        input_cursor_suspend(1);
        break;
    case WM_EXITSIZEMOVE:
        input_cursor_suspend(0);
        break;
    case WM_CLOSE:
        InterlockedExchange(&cur_active, 0);
        cursor_update(h);
        break;
    }
    return 0;
}

static int key_down(int vk) {
    if (key_src > 0) return key_held[vk & 0xff] != 0;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

int input_flight_key(void) {
    HWND w = gfx_window_handle();
    return w && w == GetForegroundWindow() && key_down(VK_F8);
}

// ---- input_wsys.h
int ikb_foreground(void) {
    HWND w = gfx_window_handle();
    return w && w == GetForegroundWindow();
}

int ikb_down(int key) {
    int vk = key_vk(key);
    return vk && key_down(vk);
}

int ikb_escape(void) { return key_down(VK_ESCAPE); }

int ikb_captured(void) { return cur_captured != 0; }

int ikb_pointer(float *nx, float *ny) {
    HWND h = gfx_window_handle();
    RECT r;
    POINT p;
    if (!h || GetForegroundWindow() != h || !GetClientRect(h, &r) || r.right < 1 || r.bottom < 1 || !GetCursorPos(&p) ||
        !ScreenToClient(h, &p))
        return 0;
    *nx = (float)p.x / (float)r.right, *ny = (float)p.y / (float)r.bottom;
    return p.x >= 0 && p.y >= 0 && p.x < r.right && p.y < r.bottom;
}

void ikb_pointer_set(float nx, float ny) {
    HWND h = gfx_window_handle();
    RECT r;
    if (!h || GetForegroundWindow() != h || !GetClientRect(h, &r)) return;
    POINT p = {(LONG)(nx * r.right), (LONG)(ny * r.bottom)};
    if (ClientToScreen(h, &p)) SetCursorPos(p.x, p.y);
}

uint32_t ikb_mouse_travel(void) { return (uint32_t)mouse_travel; }

// Cursor mode (REKARINA_MOUSE_RAW=0): adds how far the hidden cursor moved from the middle of the client area, the pointer
// speed and acceleration included, and puts it back there, so the edge of the clip rectangle never stops it. The first
// call after a capture or a change of the window only centres it. Only while captured: a released cursor is the player's.
// Under cur_lock, so cursor_update and another sampling thread cannot come between the read and the move.
static void cursor_take(int32_t *dx, int32_t *dy) {
    AcquireSRWLockExclusive(&cur_lock);
    HWND h = gfx_window_handle();
    RECT r;
    POINT c = {0, 0}, p;
    if (cur_captured && h && GetClientRect(h, &r) && ClientToScreen(h, &c) && GetCursorPos(&p)) {
        c.x += r.right / 2, c.y += r.bottom / 2;
        if (cur_centred) *dx += p.x - c.x, *dy += p.y - c.y;
        if (p.x != c.x || p.y != c.y) SetCursorPos(c.x, c.y);
        InterlockedExchange(&cur_centred, 1);
    }
    ReleaseSRWLockExclusive(&cur_lock);
}

// The wheel's whole notches since the last call (up positive); what is left of a notch stays for the next.
int ikb_wheel_take(void) {
    LONG w = InterlockedCompareExchange(&mouse_wheel, 0, 0), n = w / WHEEL_DELTA;
    if (n) InterlockedAdd(&mouse_wheel, -n * WHEEL_DELTA);
    return (int)n;
}

void ikb_mouse_take(int32_t *dx, int32_t *dy) {
    *dx = InterlockedExchange(&mouse_dx, 0);
    *dy = InterlockedExchange(&mouse_dy, 0);
    if (mouse_raw()) InterlockedExchange(&cur_centred, 0);   // the cursor drifted meanwhile: centre it first next time
    else cursor_take(dx, dy);
}

void ikb_cursor_update(void) { cursor_update(gfx_window_handle()); }

void ikb_menu_closed(void) { cur_rel_update(rel_menu_closed); }
