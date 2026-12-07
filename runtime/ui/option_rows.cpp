// Two-pane settings pages (option_rows.h): rows on the left, the selected or hovered row's description on the right.
//
// Adapted from SavageWindRecomp's runtime/ui/option_rows.mm (https://github.com/Revivedx/SavageWindRecomp @
// 575ad88e02f9a89a9a885d90039d48af33c982f4, MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors,
// Copyright (c) 2026 Peiikai): the row look, the two panes, the left / right stepping and the hold speed-up. The rows
// read and write cfg keys instead of a settings struct, take their text from the menu catalog (menu_text), and show
// the default, "after restart" and environment notes; the text field, radio and on-screen keyboard rows are not ported.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // SetKeyOwner, SetFocusID, NavCursorVisible

#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "platform/platform.h"
#include "ui_text.h"
// host.h pulls in cpu.h, which is C only: the one function needed from it, as declared there.
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

// The 2.0 look, the launcher's (installer/gui_oot.py; its test compares these colours): rows are dark glass strips
// with rounded ends on the night panel, a value sits in a near-black cell, amber marks what is on and what can be
// stepped, and the row under the cursor is lit, with no frame round it.
static const ImU32 kCream = IM_COL32(232, 219, 189, 255);
static const ImU32 kRow = IM_COL32(24, 33, 26, 255), kRowHot = IM_COL32(34, 48, 36, 255);
static const ImU32 kRowEdge = IM_COL32(54, 70, 58, 255);
static const ImU32 kInset = IM_COL32(8, 11, 9, 255);
static const ImU32 kAmberTop = IM_COL32(246, 181, 83, 255);   // a lit chevron
static const ImU32 kAmber = IM_COL32(238, 164, 58, 255);
static const ImU32 kSoft = IM_COL32(207, 200, 174, 255);   // a value at its default, a description
static const ImU32 kEdgeLit = IM_COL32(232, 219, 189, 96);   // the edge of the row under the cursor

static const ImU32 kDim = IM_COL32(201, 166, 106, 255);   // notes beside a label
static const ImU32 kGrey = IM_COL32(111, 108, 92, 255);   // the value not chosen, a fixed row's text

static float g_scale = 1;
static bool g_focus_req, g_take_first;   // opt_focus_first: requested / this page's first row takes it
static char g_focus_key[64];             // opt_focus_key: the row that takes the cursor when it is next drawn
static float g_held_for;                 // seconds the last row's left / right has been held (sliders go faster); 0 none
static float g_bottom;                   // opt_reserve_bottom: kept free under the panes
static bool g_disable_next;              // opt_disable_next: the next row is greyed out with g_disable_note
static const char *g_disable_note;
static const char *g_default_next;       // opt_default_next: the next choice row's default value, NULL the table's
// The row that had the cursor in the last frame and the one that has it in this frame (ImGui ids, 0 none): a press on
// the bar of a slider read at start drags it only on the row that had the cursor before the press (row_text).
static ImGuiID g_cursor_prev, g_cursor_now;

// The description pane: this frame's hovered and selected rows, the page's first row, and the last one shown.
// def: the setting's default as its row names it ("Automatic", "On", "100 %"), "" for a row without one.
struct Desc { char text[UI_DESC_BYTES]; char label[160]; char key[64]; char def[96]; };
static Desc g_hover, g_focus, g_first, g_shown;
static const char *g_row_default;   // the default's name for the row being drawn (row_text), NULL none

// disabled: the note of a row opt_disable_next greyed out, else NULL. note: the row's own note (a longer one is
// left out of the row's strip, so the pane is where it is read), else NULL.
static void desc_set(Desc &d, const char *desc, const char *key, const CfgMeta *m, const char *disabled,
                     const char *label = "", const char *note = NULL) {
    snprintf(d.label, sizeof d.label, "%s", label);
    snprintf(d.key, sizeof d.key, "%s", key ? key : "");
    snprintf(d.def, sizeof d.def, "%s", g_row_default ? g_row_default : "");
    int n = snprintf(d.text, sizeof d.text, "%s", desc);
    if (n < 0 || n >= (int)sizeof d.text) return;
    if (disabled)
        snprintf(d.text + n, sizeof d.text - n, "\n\n%s", disabled);
    else if (cfg_from_env(key))
        snprintf(d.text + n, sizeof d.text - n, "\n\n%s %s", menu_text(UI_MENU_SET_BY_ENV), key);
    else if (note && *note)
        snprintf(d.text + n, sizeof d.text - n, "\n\n%s", note);
    else if (m && !m->live)
        snprintf(d.text + n, sizeof d.text - n, "\n\n%s", menu_text(UI_MENU_AFTER_RESTART));
}

void opt_focus_first(void) { g_focus_req = true; }

void opt_focus_key(const char *key) { snprintf(g_focus_key, sizeof g_focus_key, "%s", key); }

void opt_reserve_bottom(float h) { g_bottom = h; }
float opt_bottom(void) { return g_bottom; }

void opt_disable_next(UiTextId note) { opt_disable_next_text(menu_text(note)); }

void opt_disable_next_text(const char *note) {
    g_disable_next = true;
    g_disable_note = note;
}

void opt_default_next(const char *value) { g_default_next = value; }

void opt_begin(const char *id, float scale) {
    g_scale = scale;
    g_cursor_prev = g_cursor_now;
    g_cursor_now = 0;
    g_take_first = g_focus_req;
    g_focus_req = false;
    if (g_take_first) ImGui::NavMoveRequestCancel();   // this frame's move goes to the first row instead
    g_hover.text[0] = g_focus.text[0] = g_first.text[0] = 0;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    avail.y -= g_bottom;
    ImGui::PushID(id);
    ImGui::BeginChild("##rows", ImVec2(avail.x, avail.y), ImGuiChildFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, floorf(7 * scale)));
    ImGui::Dummy(ImVec2(0, floorf(6 * scale)));   // room for the cursor's glow above the first row
}

void opt_end(void) {
    ImGui::Dummy(ImVec2(0, floorf(6 * g_scale)));
    ImGui::PopStyleVar();
    ImGui::EndChild();
    // the hovered row (mouse) wins, else the selected one (controller), else the last shown, else the first row
    if (g_hover.text[0]) g_shown = g_hover;
    else if (g_focus.text[0]) g_shown = g_focus;
    else if (!g_shown.text[0]) g_shown = g_first;
    ImGui::PopID();
}

const char *opt_focus_row(void) { return g_focus.text[0] ? g_focus.key : ""; }

const char *opt_desc_text(void) { return g_shown.text; }
const char *opt_desc_label(void) { return g_shown.label; }
const char *opt_desc_key(void) { return g_shown.key; }
const char *opt_desc_default(void) { return g_shown.def; }
void opt_desc_clear(void) { g_shown.text[0] = g_shown.label[0] = g_shown.key[0] = g_shown.def[0] = 0; }

// What the cursor is on, in the 2.0 look: lit by a cream veil with a lighter edge, as the launcher lights a plate under
// the pointer; no frame round it (the white frame of the game's menus went with 2.0, the owner's call).
void opt_select_frame(ImDrawList *dl, ImVec2 a, ImVec2 b, float scale) {
    float r = floorf(8 * scale);
    dl->AddRectFilled(a, b, IM_COL32(232, 219, 189, 26), r);
    dl->AddRect(a, b, kEdgeLit, r, 0, fmaxf(1, floorf(1.5f * scale)));
}

// A chevron pointing left (dir -1) or right (+1) with its tip at (x, cy): the steppers' arrows.
static void chevron(ImDrawList *dl, float x, float cy, float s, int dir, ImU32 col, float t) {
    ImVec2 pts[3] = {ImVec2(x - dir * s * 0.62f, cy - s), ImVec2(x, cy), ImVec2(x - dir * s * 0.62f, cy + s)};
    dl->AddPolyline(pts, 3, col, 0, t);
}

// Where a line of text at `size` starts for its letters' middle to be at `mid`. Alegreya Sans's line is its ascent
// (0.75 of the size) and descent; the capitals' middle is at 0.48 of it and the small letters' at 0.56, so a word's
// letters sit at about 0.53, a little below the line's own middle.
static float text_top_at(float mid, float size) { return floorf(mid - size * 0.53f); }

static void text_centred(ImDrawList *dl, float x0, float x1, float y, float h, ImU32 col, const char *t) {
    ImFont *font = ImGui::GetFont();
    float fs = ImGui::GetFontSize(), room = x1 - x0, tw = font->CalcTextSizeA(fs, FLT_MAX, 0, t).x;
    if (tw > room && room > 0) {   // a long value at a smaller size, down to 70 %
        fs = fmaxf(fs * room / tw, fs * 0.7f);
        tw = font->CalcTextSizeA(fs, FLT_MAX, 0, t).x;
    }
    ImVec4 clip(x0, y, x1, y + h);
    dl->AddText(font, fs, ImVec2(tw < room ? floorf(x0 + (room - tw) * 0.5f) : x0, text_top_at(y + h * 0.5f, fs)), col, t, NULL, 0,
                &clip);
}

// What a row shows besides its label.
enum { ROW_TEXT, ROW_STEP, ROW_SWITCH_ON, ROW_SWITCH_OFF, ROW_SLIDER };
struct RowView {
    const char *value;   // right side; "" for none
    bool is_default;     // the value is the setting's default; a changed setting gets the white corner the game draws
    bool arrows;         // a stepper: < value >, the arrows click too
    const char *note;    // beside the label; NULL for none
    int kind = ROW_TEXT; // ROW_SWITCH_*: the two segments On / Off of the game's switches; ROW_STEP: the amber bar;
                         // ROW_SLIDER: the amber bar filled to `fill` of its width, dragged with the mouse
    bool setting = false;   // has a default to compare with: the corner mark applies
    float fill = 0;         // ROW_SLIDER: the value's place in its range, 0..1
    float def_fill = -1;    // ROW_SLIDER: the default's place, a small mark under the bar; -1 none
};

// ROW_SLIDER: where the mouse holds the bar this frame, 0..1 of its width; -1 when it does not. Set by row_text for the
// row it draws, read by opt_slider right after.
static float g_drag = -1;
// The slider row the mouse pressed on its bar (ImGui id), so a drag that leaves the bar keeps moving it; 0 none.
static ImGuiID g_drag_id;
// The bar of the slider row the cursor is on, for the menu's test script (opt_focused_bar); valid from its draw on.
static ImVec2 g_bar[2];
static bool g_bar_valid;
static bool g_drag_ok;   // the press that made the active item may drag its bar (row_text)
static ImVec2 g_row_at[2];   // the row the cursor is on, as last drawn (opt_focused_row)

bool opt_focused_bar(ImVec2 *a, ImVec2 *b) {
    if (!g_bar_valid) return false;
    *a = g_bar[0], *b = g_bar[1];
    return true;
}

bool opt_focused_row(ImVec2 *a, ImVec2 *b) {
    if (!g_cursor_now && !g_cursor_prev) return false;
    *a = g_row_at[0], *b = g_row_at[1];
    return true;
}

// One row: draws it, handles A / click and left / right while selected. Returns 2 (A / click), -1 / +1 (left / right),
// 3 / 4 (move up / down, movable rows only) or 0; always 0 for a row the environment fixes (greyed out, still selectable
// so its description shows). movable: the top / left face buttons, Ctrl+Up / Ctrl+Down and two drawn arrows move it.
static int row_text(const char *key, const char *label, const char *desc, const RowView &v, bool movable) {
    const CfgMeta *m = cfg_meta(key);
    const char *disabled = g_disable_next ? g_disable_note : NULL;
    g_disable_next = false;
    g_drag = -1;
    bool off = disabled || cfg_from_env(key) != 0;
    ImGui::PushID(key);
    ImVec2 p = ImGui::GetCursorScreenPos();
    // h whole pixels: ImGui truncates cursor positions, which rounds a fractional height the other way above the window's
    // top (negative y), so the page grew a pixel per row scrolled out and a row scrolled to the bottom was cut off
    float fs = ImGui::GetFontSize(), w = ImGui::GetContentRegionAvail().x, h = floorf(fs * 1.95f);
    float mx = floorf(12 * g_scale);   // the strip is narrower than the pane: the cursor's glow lies outside it
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));   // the row's own border shows the selection
    bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    // a row without a setting has an ImGui id "##name": the menu script names it without the "##" (a comment there)
    bool to_key = g_focus_key[0] && (!strcmp(key, g_focus_key) || (!strncmp(key, "##", 2) && !strcmp(key + 2, g_focus_key)));
    if (g_take_first || to_key) {
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        // the row the cursor was put on is the one described, not one the resting mouse happens to be over
        ImGui::GetCurrentContext()->NavHighlightItemUnderNav = true;
        if (g_take_first) ImGui::SetScrollY(0);   // the page's top: text and a heading above the first row show
        else ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);   // as a cursor move would (the last row whole)
        g_take_first = false;
        if (to_key) g_focus_key[0] = 0;
    }
    // A row clicked with the mouse keeps the cursor: the keys and the pad then step it and Delete resets it at once,
    // where ImGui would first want a key press to show its cursor again.
    if (clicked && ImGui::IsMouseReleased(0)) {
        ImGui::SetNavCursorVisible(true);
        // DEBUG-MENUCLIENT: the first clicks of a session, where the menu took them (its pixels, the swapchain's)
        static int said;
        if (said < 40) {
            said++;
            ImVec2 mp = ImGui::GetIO().MousePos, r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
            rt_log("menu: a click at %.0f,%.0f took the row %s at %.0f-%.0f", mp.x, mp.y, key, r0.y, r1.y);
        }
    }
    bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    if (foc) g_cursor_now = ImGui::GetItemID(), g_row_at[0] = ImGui::GetItemRectMin(), g_row_at[1] = ImGui::GetItemRectMax();
    int step = clicked && !off ? 2 : 0;
    g_held_for = 0;
    if (foc && !off) {
        // the left stick arrives as the D-pad (menu.cpp pad_events)
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) step = 1;
        static const ImGuiKey steps[] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_LeftArrow,
                                         ImGuiKey_RightArrow};
        for (ImGuiKey k : steps) {
            g_held_for = fmaxf(g_held_for, ImGui::GetKeyData(k)->DownDuration);   // -1 while up
            // left and right belong to the row (navigation would otherwise move sideways into the description pane)
            ImGui::SetKeyOwner(k, ImGui::GetItemID());
        }
        if (movable) {
            bool ctrl = ImGui::GetIO().KeyCtrl;
            if (ImGui::IsKeyPressed(MENU_PAD_X, false) || (ctrl && ImGui::IsKeyPressed(ImGuiKey_UpArrow)))
                step = 3;
            if (ImGui::IsKeyPressed(MENU_PAD_Y, false) || (ctrl && ImGui::IsKeyPressed(ImGuiKey_DownArrow)))
                step = 4;
        }
    }
    if (foc) desc_set(g_focus, desc, key, m, disabled, label, v.note);
    if (hov) desc_set(g_hover, desc, key, m, disabled, label, v.note);
    if (!g_first.text[0]) desc_set(g_first, desc, key, m, disabled, label, v.note);
    // Back to the default: Y (the game's own "Default" button), Delete or Backspace on a setting's row
    if (foc && !off && !movable && m && v.setting &&
        (ImGui::IsKeyPressed(MENU_PAD_Y, false) || ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
         ImGui::IsKeyPressed(ImGuiKey_Backspace, false))) {
        const char *k = key;
        cfg_reset(&k, 1);
        opt_save_soon();
        step = 0;
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *font = ImGui::GetFont();
    float pad = floorf(20 * g_scale), small = fs * 0.72f, in = fmaxf(3, floorf(4 * g_scale));
    float rr = floorf(10 * g_scale), rc = floorf(7 * g_scale), line = fmaxf(1.5f, floorf(2 * g_scale));
    bool lit = hov || foc;
    ImVec2 a(p.x + mx, p.y), b(p.x + w - mx, p.y + h);                  // the strip
    bool boxed = v.value[0] != 0 || v.kind != ROW_TEXT;                 // a value cell at the right
    float vw = boxed ? floorf((b.x - a.x) * 0.41f) : 0;
    ImVec2 va(b.x - vw, a.y), vb(b.x, b.y);                             // the value's part of the strip
    dl->AddRectFilled(a, b, lit ? kRowHot : kRow, rr);
    // the row the keys or the pad are on: a little more light than under the pointer and a lighter edge, so a player
    // on a controller always sees where the cursor is
    if (foc) dl->AddRectFilled(a, b, IM_COL32(232, 219, 189, 18), rr);
    dl->AddRect(a, b, foc ? IM_COL32(232, 219, 189, 150) : lit ? kEdgeLit : kRowEdge, rr, 0, foc ? fmaxf(1, floorf(1.5f * g_scale)) : 1.0f);
    int kind = v.kind == ROW_TEXT && v.arrows && v.value[0] ? ROW_STEP : v.kind;
    float ty = text_top_at(p.y + h * 0.5f, fs);
    float label_right = boxed ? va.x - fs * 0.5f : b.x - pad;
    if (boxed) {
        ImVec2 ia(va.x + in, va.y + in), ib(vb.x - in, vb.y - in);     // the cell, inside the strip
        dl->AddRectFilled(ia, ib, kInset, rc);
        float cy = floorf((ia.y + ib.y) * 0.5f);
        if (kind == ROW_SWITCH_ON || kind == ROW_SWITCH_OFF) {
            // a switch at the cell's right end, amber with its knob at the right when on; its state's word before it.
            // A press anywhere on the row flips it.
            bool on = kind == ROW_SWITCH_ON;
            float th = floorf((ib.y - ia.y) * 0.6f), tw = floorf(th * 1.85f), kr = th * 0.5f - fmaxf(2, floorf(3 * g_scale));
            ImVec2 ta(ib.x - floorf(fs * 0.55f) - tw, floorf(cy - th * 0.5f)), tb(ta.x + tw, ta.y + th);
            dl->AddRectFilled(ta, tb, off ? IM_COL32(58, 60, 52, 255) : on ? kAmber : IM_COL32(232, 219, 189, 30), th * 0.5f);
            if (!on) dl->AddRect(ta, tb, IM_COL32(232, 219, 189, off ? 40 : 90), th * 0.5f, 0, 1.0f);
            dl->AddCircleFilled(ImVec2(on ? tb.x - th * 0.5f : ta.x + th * 0.5f, cy), kr, on ? kInset : off ? kGrey : kSoft, 24);
            // the word in the middle of the whole cell, where every other row has its value (not of the part left
            // of the switch, which put it off the middle)
            // (a word too long for that keeps clear of the switch, centred in the part before it)
            float vw2 = font->CalcTextSizeA(fs, FLT_MAX, 0, v.value).x, gap = floorf(fs * 0.4f);
            if ((ia.x + ib.x + vw2) * 0.5f <= ta.x - gap)
                text_centred(dl, ia.x + in, ib.x - in, ia.y, ib.y - ia.y, off ? kGrey : on ? kCream : kSoft, v.value);
            else
                text_centred(dl, ia.x + in, ta.x - gap, ia.y, ib.y - ia.y, off ? kGrey : on ? kCream : kSoft, v.value);
        } else if (kind == ROW_SLIDER) {
            // A thin amber bar filled from the left to the value's place, a cream knob there, the number at the
            // cell's right end. The mouse sets the value where it presses the cell and drags it; left / right step.
            float x0 = ia.x + floorf(fs * 0.75f), x1 = ib.x - floorf(fs * 3.0f), bh = fmaxf(4, floorf(6 * g_scale));
            float fx = floorf(x0 + (x1 - x0) * fminf(fmaxf(v.fill, 0), 1));
            ImVec2 ba(x0, cy - bh * 0.5f), bb(x1, cy + bh * 0.5f);
            dl->AddRectFilled(ba, bb, IM_COL32(232, 219, 189, 34), bh * 0.5f);
            if (fx > x0) dl->AddRectFilled(ba, ImVec2(fx, bb.y), off ? kGrey : kAmber, bh * 0.5f);
            if (v.def_fill >= 0) {   // the default's place: a small dot under the bar
                float dx = floorf(x0 + (x1 - x0) * fminf(fmaxf(v.def_fill, 0), 1));
                dl->AddCircleFilled(ImVec2(dx, bb.y + bh * 1.3f), fmaxf(1.5f, bh * 0.38f), IM_COL32(232, 219, 189, 130), 12);
            }
            dl->AddCircleFilled(ImVec2(fx, cy), bh * 1.4f, off ? kGrey : kCream, 24);
            text_centred(dl, x1 + fs * 0.35f, ib.x - fs * 0.25f, ia.y, ib.y - ia.y, off ? kGrey : v.is_default ? kSoft : kCream,
                         v.value);
            if (foc) g_bar[0] = ImVec2(x0, ia.y), g_bar[1] = ImVec2(x1, ib.y), g_bar_valid = true;
            ImGuiIO &io = ImGui::GetIO();
            ImGuiID id = ImGui::GetItemID();
            // a setting read at start: the press that selects the row does not move it, a press on the row that had the
            // cursor already does (opt_pick: a stray click must not change such a setting)
            if (ImGui::IsItemActivated()) g_drag_ok = !(m && !m->live) || g_cursor_prev == id;
            if (!off && ImGui::IsItemActive() && io.MouseDown[0] && g_drag_ok) {
                ImVec2 at = io.MouseClickedPos[0];
                if (g_drag_id == id || (at.x >= va.x && at.x <= vb.x && at.y >= va.y && at.y <= vb.y)) {
                    g_drag_id = id;
                    g_drag = (io.MousePos.x - x0) / fmaxf(1, x1 - x0);
                    g_drag = g_drag < 0 ? 0 : g_drag > 1 ? 1 : g_drag;
                }
            } else if (g_drag_id == id) {
                g_drag_id = 0;
            }
            // A mouse click (its release) set the value on the bar already, and on the label it only selects the row:
            // neither steps. A and Enter still step it.
            if (clicked && ImGui::IsMouseReleased(0)) step = 0;
        } else if (kind == ROW_STEP) {   // the value between two amber chevrons; a click on one steps
            float s = fs * 0.24f, lx = ia.x + fs * 0.5f, rx = ib.x - fs * 0.5f;
            ImU32 ac = off ? kGrey : lit ? kAmberTop : kAmber;
            chevron(dl, lx, cy, s, -1, ac, line);
            chevron(dl, rx, cy, s, 1, ac, line);
            text_centred(dl, lx + fs * 0.45f, rx - fs * 0.45f, ia.y, ib.y - ia.y, off ? kGrey : v.is_default ? kSoft : kCream,
                         v.value);
            if (clicked && !off) {
                float mouse = ImGui::GetIO().MousePos.x, zone = fs * 1.4f;
                if (mouse >= ia.x && mouse <= ia.x + zone) step = -1;
                else if (mouse >= ib.x - zone && mouse <= ib.x) step = 1;
            }
        } else {   // text: a button's result, a mod's state
            text_centred(dl, ia.x + in, ib.x - in, ia.y, ib.y - ia.y, off ? kGrey : v.is_default ? kSoft : kCream, v.value);
        }
    } else {   // a row that only runs an action: a chevron at its right end
        float s = fs * 0.24f, cy = floorf((a.y + b.y) * 0.5f), rx = b.x - pad;
        chevron(dl, rx, cy, s, 1, off ? kGrey : kAmber, line);
        label_right = rx - fs * 0.6f;
    }
    if (movable) {   // up and down arrows left of the value; a click on one moves the row
        float aw = fs * 0.42f, gap = fs * 0.5f, cx = label_right - aw, uy = a.y + h * 0.2f, dy = b.y - h * 0.2f;
        ImU32 ac = off ? kGrey : kCream;
        dl->AddTriangleFilled(ImVec2(cx, uy + aw * 0.7f), ImVec2(cx + aw, uy + aw * 0.7f), ImVec2(cx + aw * 0.5f, uy), ac);
        dl->AddTriangleFilled(ImVec2(cx, dy - aw * 0.7f), ImVec2(cx + aw, dy - aw * 0.7f), ImVec2(cx + aw * 0.5f, dy), ac);
        if (clicked && !off) {
            ImVec2 mp = ImGui::GetIO().MousePos;
            if (mp.x >= cx - gap * 0.5f && mp.x <= cx + aw + gap * 0.5f) step = mp.y < (a.y + b.y) * 0.5f ? 3 : 4;
        }
        label_right = cx - gap;
    }
    // the note beside the label: why the row is fixed, "after restart", or the caller's own
    const char *note = disabled        ? disabled
                     : off             ? menu_text(UI_MENU_SET_BY_ENV)
                     : v.note && *v.note ? v.note
                     : m && !m->live ? menu_text(UI_MENU_AFTER_RESTART)
                                     : NULL;
    // The label comes first: a note that would cut it short is left out of the strip (the description pane says the
    // same, and a fixed row is dimmed anyway).
    if (note) {
        float lw = font->CalcTextSizeA(fs, FLT_MAX, 0, label).x, nw = font->CalcTextSizeA(small, FLT_MAX, 0, note).x;
        if (a.x + pad + lw + fs * 0.4f + nw > label_right) note = NULL;
    }
    if (note) {
        float tw = font->CalcTextSizeA(small, FLT_MAX, 0, note).x, room = (label_right - a.x) * 0.5f;
        float nx = fmaxf(label_right - tw, label_right - room);
        ImVec4 nclip(nx, a.y, label_right, b.y);
        dl->AddText(font, small, ImVec2(nx, text_top_at(a.y + h * 0.5f, small)), off ? kGrey : kDim, note, NULL, 0, &nclip);
        label_right = nx - fs * 0.4f;
    }
    ImVec4 clip(a.x, a.y, label_right, b.y);
    dl->AddText(font, fs, ImVec2(a.x + pad, ty), off ? IM_COL32(150, 146, 128, 255) : kCream, label, NULL, 0, &clip);
    if (v.setting && !v.is_default && !off)   // changed from the default: an amber dot before the label
        dl->AddCircleFilled(ImVec2(a.x + floorf(pad * 0.5f), floorf((a.y + b.y) * 0.5f)), fmaxf(2.5f, 3.5f * g_scale), kAmber, 12);
    if (off) dl->AddRectFilled(a, b, IM_COL32(8, 11, 9, 90), rr);
    ImGui::PopID();
    return off ? 0 : step;
}

static int row(const char *key, UiTextId label, UiTextId desc, const RowView &v) {
    return row_text(key, menu_text(label), menu_text(desc), v, false);
}

int opt_text_row(const char *id, const char *label, const char *value, const char *note, const char *desc,
                 bool movable) {
    RowView v = {value ? value : "", false, false, note};
    return row_text(id, label, desc, v, movable);
}

// ---- writing a setting: at once in memory (live settings follow), to rekarina.ini a moment later (opt_save_tick)
// The deadline is read and taken with atomics: the window thread's close path (menu_settings_flush) takes a pending write
// while the frame thread may be ticking it.
static uint64_t g_save_at;   // plat_now_ns deadline of the pending write; 0 none
static bool g_save_logged;

static void apply(const char *key, const char *value) {
    if (*value) {
        cfg_set(key, value);
    } else {   // the automatic choice: the key unset, its line removed from rekarina.ini
        const char *k = key;
        cfg_reset(&k, 1);
    }
    opt_save_soon();
}

void opt_save_soon(void) { __atomic_store_n(&g_save_at, plat_now_ns() + 400000000ull, __ATOMIC_RELEASE); }

int opt_text_choice(const char *id, UiTextId label, const char *value, const char *note, UiTextId desc) {
    return row(id, label, desc, RowView{value, false, true, note, ROW_STEP});
}

int opt_save_pending(void) { return __atomic_load_n(&g_save_at, __ATOMIC_ACQUIRE) != 0; }

int opt_save_tick(int force) {
    uint64_t at = __atomic_load_n(&g_save_at, __ATOMIC_ACQUIRE);
    if (!at || (!force && plat_now_ns() < at)) return at != 0;
    if (!__atomic_compare_exchange_n(&g_save_at, &at, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return __atomic_load_n(&g_save_at, __ATOMIC_ACQUIRE) != 0;   // changed meanwhile: the next tick has it
    if (!cfg_save() && !g_save_logged) {
        g_save_logged = true;
        rt_log("menu: could not write the settings file; the changed settings hold for this session");
    }
    return 0;
}

// ---- the pick list of a setting read at start
// A click or A on the row of a setting that applies at the next start (cfg.c RESTART: the Graphics card, the picture
// height, the upscaler, ...) does not change it: it shows the setting's values over the menu in the frame of the menu's
// confirmations, the value in effect in amber (the chosen value's colour) and with the cursor; a click or A on a value
// takes it, Cancel, B or Esc keep the setting. Left and right on the row step it as on every row. Before, a click took
// the next value at once, and stray clicks did: the click that brought the window back moved the picture height, and a
// click meant for the game moved the Graphics card from Automatic to the first card, a laptop's integrated GPU, where
// the next starts ran (players' logs, 2026-11-22 and 11-23). A slider of such a setting takes a press on its bar only on
// the row that had the cursor before (row_text), and A does not step it.
static char g_pick_key[64];      // the row whose list is open or asked for; "" none
static bool g_pick_ask;          // asked this frame: opened at the row's own ID level when it is drawn
static int g_pick_frame = -10;   // ImGui frame the list was last drawn in

static bool is_restart(const CfgMeta *m) { return m && !m->live; }

static void pick_ask(const char *key) {
    snprintf(g_pick_key, sizeof g_pick_key, "%s", key);
    g_pick_ask = true;
}

bool opt_pick_open(void) { return ImGui::GetFrameCount() - g_pick_frame <= 1; }

// key's list while it is open: the index picked this frame, else -1. cur: the value in effect, -1 none.
static int pick_list(const char *key, const char *label, const char *const *names, int n, int cur) {
    if (!g_pick_key[0] || strcmp(g_pick_key, key)) return -1;
    ImGui::PushID(key);
    if (g_pick_ask) {
        g_pick_ask = false;
        ImGui::OpenPopup("##pick");
        rt_log("menu: the values of %s shown to pick from (%d, the one in effect %s)", key, n, cur >= 0 ? names[cur] : "none");
    }
    int picked = -1;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##pick", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        g_pick_frame = ImGui::GetFrameCount();
        ImGui::TextUnformatted(label);
        ImGui::TextDisabled("%s", menu_text(UI_MENU_AFTER_RESTART));
        ImGui::Spacing();
        const ImGuiStyle &st = ImGui::GetStyle();
        const char *no = menu_text(UI_MENU_RESET_NO);
        float bw = ImGui::CalcTextSize(no).x;
        for (int i = 0; i < n; i++) bw = fmaxf(bw, ImGui::CalcTextSize(names[i]).x);
        bw += st.FramePadding.x * 4;
        // a column as tall as 60 % of the screen holds, then the next one beside it (the game languages are many)
        float line = ImGui::GetFrameHeight() + st.ItemSpacing.y;
        int rows = (int)(ImGui::GetMainViewport()->Size.y * 0.6f / line);
        rows = rows < 1 ? 1 : rows;
        int cols = (n + rows - 1) / rows;
        rows = (n + cols - 1) / cols;
        const ImVec4 amber(0.85f, 0.58f, 0.12f, 1), amber_hot(0.93f, 0.66f, 0.18f, 1);
        for (int r = 0; r < rows; r++)
            for (int c = 0; c < cols; c++) {
                int i = c * rows + r;   // down each column
                if (i >= n) continue;
                if (c) ImGui::SameLine();
                ImGui::PushID(i);
                if (i == cur) {
                    ImGui::PushStyleColor(ImGuiCol_Button, amber);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, amber_hot);
                }
                if (ImGui::Button(names[i], ImVec2(bw, 0))) picked = i;
                if (i == cur) {
                    ImGui::PopStyleColor(2);
                    if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
            }
        ImGui::Spacing();
        bool close = ImGui::Button(no, ImVec2(bw, 0));
        if (cur < 0 && ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            close = true;
        if (picked >= 0 || close) {
            ImGui::CloseCurrentPopup();
            rt_log("menu: %s: %s", key, picked < 0 ? "the list closed, the setting kept"
                                       : picked == cur ? "the value in effect picked again"
                                                       : names[picked]);
            g_pick_key[0] = 0;
            opt_focus_key(key);   // back on the row the list came from
        }
        ImGui::EndPopup();
    } else if (!g_pick_ask) {
        g_pick_key[0] = 0;   // closed from outside (the menu closed and opened again)
    }
    ImGui::PopID();
    return picked;
}

// ---- rows

bool opt_toggle(const char *key, UiTextId label, UiTextId desc, bool inverted) {
    const CfgMeta *m = cfg_meta(key);
    bool set = cfg_bool(key) != 0, def = m && strcmp(m->def, "0") != 0;
    bool on = set != inverted;   // what the row shows
    RowView v = {menu_text(on ? UI_MENU_ON : UI_MENU_OFF), set == def, false, NULL, on ? ROW_SWITCH_ON : ROW_SWITCH_OFF, true};
    g_row_default = m ? menu_text(def != inverted ? UI_MENU_ON : UI_MENU_OFF) : NULL;
    int s = row(key, label, desc, v);   // any step flips it
    g_row_default = NULL;
    if (is_restart(m)) {
        if (s == 2) pick_ask(key), s = 0;
        const char *names[2] = {menu_text(UI_MENU_ON), menu_text(UI_MENU_OFF)};
        int p = pick_list(key, menu_text(label), names, 2, on ? 0 : 1);
        if (p >= 0 && (p == 0) != on) s = 1;
    }
    if (!s) return false;
    apply(key, set ? "0" : "1");
    return true;
}

bool opt_button(const char *id, UiTextId label, UiTextId desc, const char *value) {
    RowView v = {value ? value : "", false, false, NULL};
    return row(id, label, desc, v) == 2;   // A or a click; left and right do nothing
}

bool opt_toggle_text(const char *id, const char *label, const char *desc, bool on, const char *value) {
    // off is the plain state: its value drawn dim, without the "default" mark
    RowView v = {value ? value : menu_text(on ? UI_MENU_ON : UI_MENU_OFF), !on, false, NULL,
                 value ? ROW_TEXT : on ? ROW_SWITCH_ON : ROW_SWITCH_OFF};
    return row_text(id, label, desc, v, false) != 0;   // any step flips it
}

// A group's heading: its name in the menu's small capitals at the left, in the moss green of the 2.0 look, and a
// hairline after it to the panel's edge.
void opt_group_text(const char *title) {
    ImGui::Dummy(ImVec2(0, floorf(6 * g_scale)));
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImFont *font = menu_title_font();
    float fs = floorf(ImGui::GetFontSize() * 0.86f), w = ImGui::GetContentRegionAvail().x, mx = floorf(12 * g_scale);
    float tw = font->CalcTextSizeA(fs, FLT_MAX, 0, title).x, h = floorf(fs * 1.6f), cy = floorf(p.y + h * 0.56f);
    float ty = floorf(cy - fs * 0.55f);   // the small capitals' middle (0.55 of Alegreya SC's line) on the hairline
    float x0 = p.x + mx + floorf(6 * g_scale), x1 = p.x + w - mx, gap = fs * 0.7f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (x0 + tw + gap < x1) dl->AddLine(ImVec2(x0 + tw + gap, cy), ImVec2(x1, cy), IM_COL32(232, 219, 189, 30), 1.0f);
    ImVec4 clip(x0, p.y, x1, p.y + h);
    dl->AddText(font, fs, ImVec2(x0, ty), IM_COL32(167, 192, 140, 255), title, NULL, 0, &clip);
    ImGui::Dummy(ImVec2(w, h));
}

void opt_text_str(const char *text, bool warn) {
    float mx = floorf(12 * g_scale);
    ImGui::Indent(mx);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - mx);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(warn ? IM_COL32(238, 180, 100, 255) : kSoft), "%s", text);
    ImGui::PopTextWrapPos();
    ImGui::Unindent(mx);
}

void opt_group(UiTextId title) { opt_group_text(menu_text(title)); }

void opt_text(UiTextId text, bool warn) { opt_text_str(menu_text(text), warn); }

bool opt_choice_list(const char *key, UiTextId label, const char *const *values, const char *const *names, int n,
                     UiTextId desc, int cur, const char *note) {
    const CfgMeta *m = cfg_meta(key);
    const char *now = cfg_value(key);
    if (cur < 0)
        for (int i = 0; i < n; i++)
            if (!strcmp(values[i], now)) cur = i;
    const char *def_value = g_default_next ? g_default_next : m ? m->def : NULL;
    g_default_next = NULL;
    int def = -1;
    for (int i = 0; def_value && i < n; i++)
        if (!strcmp(values[i], def_value)) def = i;
    RowView v = {cur >= 0 ? names[cur] : now, cur == def, true, note, ROW_STEP, m != NULL};
    g_row_default = def >= 0 ? names[def] : NULL;
    int step = row(key, label, desc, v);
    g_row_default = NULL;
    if (is_restart(m) && n > 0) {   // a click or A shows the values to pick from (opt_pick above)
        if (step == 2) pick_ask(key), step = 0;
        int p = pick_list(key, menu_text(label), names, n, cur);
        if (p >= 0) {
            if (p == cur) return false;
            apply(key, values[p]);
            return true;
        }
    }
    if (!step || n <= 0) return false;
    int nv;
    if (cur < 0) {   // a value not in the list (set by hand, as fps_limit = 75): the next listed number that way
        double v = atof(now);
        nv = 0;
        for (int i = 0; v > 0 && i < n; i++) {
            double e = atof(values[i]);
            if (e <= 0) continue;
            if (step < 0 ? e < v : e > v) {
                nv = i;
                if (step >= 0) break;   // right / A: the first one above; left: the last one below
            }
        }
    } else if (step == 2) {
        nv = (cur + 1) % n;   // A / click: the next value, round to the first
    } else {
        nv = cur + step < 0 ? 0 : cur + step >= n ? n - 1 : cur + step;   // left / right stop at the ends
    }
    if (nv == cur) return false;
    apply(key, values[nv]);
    return true;
}

bool opt_choice(const char *key, UiTextId label, const UiTextId *names, int n, UiTextId desc, const char *note) {
    enum { MAX = 32 };
    const CfgMeta *m = cfg_meta(key);
    const char *values[MAX], *shown[MAX];
    char buf[256];
    int k = 0;
    if (m && !m->def[0]) values[k++] = "";   // the automatic choice
    snprintf(buf, sizeof buf, "%s", m && m->values ? m->values : "");
    for (char *s = buf, *e; *s && k < MAX; s = e) {
        e = strchr(s, '|');
        if (e) *e++ = 0;
        else e = s + strlen(s);
        values[k++] = s;
    }
    if (n > k) n = k;
    for (int i = 0; i < n; i++) shown[i] = menu_text(names[i]);
    return opt_choice_list(key, label, values, shown, n, desc, -1, note);
}

// The place of x on a slider's bar, 0..1, and the value at a place; a logarithmic bar spreads from log_lo (the bottom
// of its log part: lo when lo > 0, else a hundredth of hi) to hi, and keeps the first 2 % for lo itself (0 = off).
static double slider_fill(double x, double lo, double hi, double log_lo, bool log_scale) {
    if (!log_scale) return hi > lo ? (x - lo) / (hi - lo) : 0;
    if (x <= log_lo) return lo < log_lo && x <= lo ? 0 : 0.02;
    return 0.02 + 0.98 * log(x / log_lo) / log(hi / log_lo);
}

static double slider_value(double f, double lo, double hi, double log_lo, bool log_scale) {
    if (!log_scale) return lo + f * (hi - lo);
    if (f < 0.02) return lo;
    return log_lo * pow(hi / log_lo, (f - 0.02) / 0.98);
}

bool opt_slider(const char *key, UiTextId label, float lo, float hi, UiTextId desc, float step_f, const char *fmt,
                const char *note, const char *fallback, bool log_scale) {
    // The step as the decimal the row was written with: a float such as 0.02f is 0.0199999996, so a value on its grid
    // (gamma 1.00 = 50 steps) divided to 50.0000011, past the allowance of the grid snap below, and left landed back
    // on the value it started from: the gamma and walk speed sliders never moved left (right did); a step just above
    // its decimal (0.05f) stuck the same way to the right, the mouse sensitivity from 3.40 up.
    char step_text[32];
    snprintf(step_text, sizeof step_text, "%.6g", (double)step_f);
    const double step = strtod(step_text, NULL);
    // Not from the step: the mouse speed's bar (0..10) keeps its log part from 0.1 whatever its step
    const double log_lo = lo > 0 ? lo : hi / 100;
    const char *set = cfg_get(key);
    const char *src = fallback && !(set && *set) ? fallback : key;   // unset: show the value in effect, the fallback's
    const CfgMeta *m = cfg_meta(src);
    // A key without a table default of its own (the per-stick dead zones) defaults to its fallback: the "default" mark
    // follows the fallback's default, not 0, even once the key is set.
    if (fallback && m && !m->def[0]) m = cfg_meta(fallback);
    double v = cfg_double(src), def = m && m->def[0] ? strtod(m->def, NULL) : lo;
    char shown[48];
    snprintf(shown, sizeof shown, fmt, v);
    RowView rv = {shown, fabs(v - def) < step * 0.01, true, note, ROW_SLIDER, true};
    rv.fill = (float)slider_fill(v, lo, hi, log_lo, log_scale);
    rv.def_fill = hi > lo && def >= lo && def <= hi ? (float)slider_fill(def, lo, hi, log_lo, log_scale) : -1;
    char def_shown[48];
    snprintf(def_shown, sizeof def_shown, fmt, def);
    g_row_default = m ? def_shown : NULL;
    int s = row(key, label, desc, rv);
    g_row_default = NULL;
    if (s == 2 && is_restart(cfg_meta(key))) s = 0;   // read at start: A does not step it (opt_pick above)
    double n;
    if (g_drag >= 0) {   // the mouse on the bar: the value under it, on the step grid
        n = round(slider_value(g_drag, lo, hi, log_lo, log_scale) / step) * step;
    } else {
        if (!s) return false;
        // A tap moves one step, the finest change the row offers. Held, left / right go ten steps at a time after a
        // second over a range of more than 40 steps, a hundred after two and a half seconds over more than 1000 (the
        // peak brightness in nits), so the far end is a few seconds away whatever the step.
        const double span = (hi - lo) / step;
        int steps = s == 2 ? 1 : g_held_for > 2.5f && span > 1000 ? 100 : g_held_for > 1.0f && span > 40 ? 10 : 1;
        // Each move lands on the grid of its own size: off it (a default such as 203, a profile's 0.95, 103 when the
        // speed-up starts) the first move goes to the next grid point that way, then 110, 120, ... rather than 113, 123.
        const double big = step * steps;
        double up = floor(v / big + 1e-6) * big, down = ceil(v / big - 1e-6) * big;
        n = s < 0 ? down - big : up + big;
        if (s == 2 && n > hi + step * 0.01) n = lo;   // A past the top goes round; left / right stop at the ends
    }
    n = n < lo ? lo : n > hi ? hi : n;
    if (fabs(n - v) < step * 0.01) return false;
    char out[32];
    if (step >= 1) snprintf(out, sizeof out, "%d", (int)lround(n));
    else snprintf(out, sizeof out, "%g", round(n / step) * step);
    // Landing on the fallback's value unsets the key (its line leaves rekarina.ini), so the row follows the fallback again.
    apply(key, fallback && fabs(n - cfg_double(fallback)) < step * 0.01 ? "" : out);
    return true;
}

// ---- binding rows (the remapping rows of the Controls tab): a label and three cells, each its own nav item

// Text centred (left-aligned when centred is false) in [x0, x1] on a row from y to y + h, at the font size or smaller so
// a long name ("Нажатие правого стика", "Стрелка вправо") fits; under 65 % it is clipped instead.
static void fit_text(ImDrawList *dl, float x0, float x1, float y, float h, ImU32 col, const char *t, bool centred) {
    ImFont *font = ImGui::GetFont();
    float fs = ImGui::GetFontSize(), room = x1 - x0, tw = font->CalcTextSizeA(fs, FLT_MAX, 0, t).x;
    if (tw > room) {
        fs = fmaxf(fs * room / tw, fs * 0.65f);
        tw = font->CalcTextSizeA(fs, FLT_MAX, 0, t).x;
    }
    float x = centred && tw < room ? x0 + (room - tw) * 0.5f : x0;
    ImVec4 clip(x0, y, x1, y + h);
    dl->AddText(font, fs, ImVec2(floorf(x), text_top_at(y + h * 0.5f, fs)), col, t, NULL, 0, &clip);
}

// The label column and the three cells of a binding row of width w.
static void bind_columns(float x, float w, float cx[3], float *cw) {
    float mx = floorf(12 * g_scale), lw = floorf(w * 0.34f), gap = floorf(8 * g_scale);
    *cw = floorf((w - mx - lw - gap * 4) / 3);
    for (int c = 0; c < 3; c++) cx[c] = x + lw + gap + c * (*cw + gap);
}

void opt_bind_header(UiTextId c0, UiTextId c1, UiTextId c2) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, cx[3], cw, fs = ImGui::GetFontSize() * 0.8f;
    bind_columns(p.x, w, cx, &cw);
    const UiTextId cols[3] = {c0, c1, c2};
    ImFont *font = ImGui::GetFont();
    for (int c = 0; c < 3; c++) {
        const char *t = menu_text(cols[c]);
        float tw = font->CalcTextSizeA(fs, FLT_MAX, 0, t).x;
        ImGui::GetWindowDrawList()->AddText(font, fs, ImVec2(cx[c] + (cw - tw) * 0.5f, p.y), kDim, t);
    }
    ImGui::Dummy(ImVec2(w, fs * 1.2f));
}

int opt_bind_row(const char *key, const char *label, UiTextId desc, const char *const cells[3], const bool enabled[3],
                 const char *note) {
    ImGui::PushID(key);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float fs = ImGui::GetFontSize(), w = ImGui::GetContentRegionAvail().x, h = floorf(fs * 1.9f), cx[3], cw;
    bind_columns(p.x, w, cx, &cw);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float cell_in = floorf(4 * g_scale);   // the cells sit inside the strip
    float pad = 6 * g_scale;
    {   // the strip under the label and the cells
        float mx = floorf(12 * g_scale);
        ImVec2 sa(p.x + mx, p.y), sb(p.x + w - mx, p.y + h);
        float rr = floorf(10 * g_scale);
        dl->AddRectFilled(sa, sb, kRow, rr);
        dl->AddRect(sa, sb, kRowEdge, rr, 0, 1.0f);
    }
    fit_text(dl, p.x + 28 * g_scale, cx[0] - fs * 0.3f, p.y, h, kCream, label, false);
    int result = -1;
    bool row_foc = false, row_hov = false;
    for (int c = 0; c < 3; c++) {
        ImVec2 a(cx[c], p.y + cell_in), b(cx[c] + cw, p.y + h - cell_in);
        const char *t = cells[c] && cells[c][0] ? cells[c] : "-";
        if (!enabled[c]) {   // not a nav item: the cursor skips it
            dl->AddRectFilled(a, b, IM_COL32(8, 11, 9, 150), floorf(7 * g_scale));
            fit_text(dl, a.x + pad, b.x - pad, a.y, b.y - a.y, kGrey, t, true);
            continue;
        }
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(c);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));   // the cell's own border shows the selection
        bool clicked = ImGui::InvisibleButton("##cell", ImVec2(cw, h - cell_in * 2), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        char id[80];
        snprintf(id, sizeof id, "%s#%d", key, c);
        bool to_key = g_focus_key[0] && !strcmp(id, g_focus_key);
        if (g_take_first || to_key) {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::SetNavCursorVisible(true);
            if (g_take_first) ImGui::SetScrollY(0);
            else ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
            g_take_first = false;
            if (to_key) g_focus_key[0] = 0;
        }
        bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
        row_foc |= foc;
        row_hov |= hov;
        if (clicked) result = c;
        if (foc && (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false) ||
                    ImGui::IsKeyPressed(MENU_PAD_X, false)))
            result = 10 + c;
        dl->AddRectFilled(a, b, kInset, floorf(7 * g_scale));
        fit_text(dl, a.x + pad, b.x - pad, a.y, b.y - a.y, kCream, t, true);
        if (hov || foc) opt_select_frame(dl, a, b, g_scale);
        ImGui::PopID();
    }
    char k[64];
    snprintf(k, sizeof k, "REKARINA_%s", key);
    g_row_default = NULL;
    if (row_foc) desc_set(g_focus, menu_text(desc), k, NULL, NULL, label);   // the button's name as the pane's title
    if (row_hov) desc_set(g_hover, menu_text(desc), k, NULL, NULL, label);
    if (!g_first.text[0]) desc_set(g_first, menu_text(desc), k, NULL, NULL, label);
    if (note && (row_foc || row_hov)) {   // e.g. what moved here, after the description
        Desc &d = row_hov ? g_hover : g_focus;
        size_t n = strlen(d.text);
        snprintf(d.text + n, sizeof d.text - n, "\n\n%s", note);
    }
    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(w, h));
    ImGui::PopID();
    return result;
}
