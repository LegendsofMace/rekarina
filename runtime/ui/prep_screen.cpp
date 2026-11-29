// The entry step's progress picture (prep.h): what the window shows while the game prepares its shaders and
// pipelines before play (boot.c prep_wait, gfx_present.c gfx_present_prep_frame). Drawn by Dear ImGui in the menu's
// fonts through ui/menu.cpp (menu_overlay_frame while prep_screen_active), in the 2.0 look of the launcher and the menu
// (installer/gui_oot.py, ui/menu.cpp): the name at the top left in the headings' small capitals, and in the middle one
// panel of dark glass with rounded corners and a fine cream edge, holding the step's name, its count with the time
// left in amber, a thin amber bar with rounded ends, the time so far, and under a hairline why the wait. The launcher's
// own running step reads the same way (its bottom panel: the count, "about N minutes left" in amber, the time spent).
#include <math.h>
#include <stdio.h>

#include "imgui.h"
#include "ui/option_rows.h"   // menu_title_font
#include "ui/prep_screen.h"

extern "C" {
#include "prep.h"
#include "ui_text.h"
}

// the 2.0 palette (ui/menu.cpp kMenu*, the launcher's colours)
static const ImU32 kCream = IM_COL32(232, 219, 189, 255), kDim = IM_COL32(207, 200, 174, 255);
static const ImU32 kLabel = IM_COL32(157, 154, 132, 255), kAmber = IM_COL32(238, 164, 58, 255);
static const ImU32 kAmberHot = IM_COL32(246, 181, 83, 255), kGlass = IM_COL32(10, 14, 11, 214);
static const ImU32 kRule = IM_COL32(232, 219, 189, 30), kTrack = IM_COL32(232, 219, 189, 26);

// the top of a line of text whose middle is at mid (the headings' small capitals sit a little higher, as in the menu)
static float mid_top(float mid, float size, bool small_caps = false) { return floorf(mid - size * (small_caps ? 0.55f : 0.53f)); }

// The time left: the step's own estimate (prep.c prep_progress_left: each part at its own pace, the textures beside
// the builds), else the count's rate over the last RATE_S seconds of the steady part (PREP_PHASE_PIPELINES): the mesh
// jobs come first and are few and long, and a rate taken over them would say ten times too much.
static void time_left(int phase, int64_t done, int64_t total, double secs, char *left, size_t n) {
    enum { RATE_N = 64 };
    const double RATE_S = 10.0;
    static double st[RATE_N];
    static int64_t sd[RATE_N];
    static int sn, sh;
    left[0] = 0;
    double whole = phase != PREP_PHASE_DONE && phase != PREP_PHASE_NONE ? prep_progress_left() : -1;
    double rest = -1;
    if (whole >= 0 && secs >= 3.0) rest = whole;
    else if (phase == PREP_PHASE_PIPELINES) {
        if (!sn || secs - st[(sh + RATE_N - 1) % RATE_N] >= 0.5) {
            st[sh] = secs, sd[sh] = done, sh = (sh + 1) % RATE_N;
            if (sn < RATE_N) sn++;
        }
        int o = (sh + RATE_N - sn) % RATE_N;   // the oldest sample within RATE_S
        while (sn > 1 && secs - st[o] > RATE_S) o = (o + 1) % RATE_N, sn--;
        double dt = secs - st[o];
        int64_t dd = done - sd[o];
        if (dt >= 5.0 && dd > 0) rest = (double)(total - done) * dt / (double)dd;
    }
    if (rest >= 60) snprintf(left, n, menu_text(UI_PREP_LEFT_MIN), (int)(rest / 60 + 0.5));
    else if (rest >= 5) snprintf(left, n, "%s", menu_text(UI_PREP_LEFT_LT1));
}

// a count with spaces between the thousands (12 345), which reads the same in every language (a plain space: the
// menu's fonts have no thin one)
static void grouped(int64_t v, char *out, size_t n) {
    char d[32];
    int len = snprintf(d, sizeof d, "%lld", (long long)(v < 0 ? 0 : v));
    size_t o = 0;
    for (int i = 0; i < len && o + 4 < n; i++) {
        if (i && (len - i) % 3 == 0) out[o++] = ' ';
        out[o++] = d[i];
    }
    out[o] = 0;
}

void prep_screen_draw(float w, float h, float scale) {
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *font = ImGui::GetFont(), *title_font = menu_title_font();
    const float fs = ImGui::GetFontSize(), em = 26.0f * scale;
    int64_t done = 0, total = 0;
    double secs = 0;
    int phase = prep_progress(&done, &total, &secs);
    char left[96];
    time_left(phase, done, total, secs, left, sizeof left);
    float frac = total > 0 ? (float)done / (float)total : 0.0f;
    if (frac > 1) frac = 1;

    // the ground: the menu's near-black green, a shade lighter at the top
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(w, h), IM_COL32(16, 22, 17, 255), IM_COL32(16, 22, 17, 255),
                                IM_COL32(6, 8, 7, 255), IM_COL32(6, 8, 7, 255));

    // the name at the top left, as the launcher's header has it
    float nfs = fs * 1.15f;
    dl->AddText(title_font, nfs, ImVec2(floorf(1.6f * em), mid_top(1.9f * em, nfs, true)), kCream, "Rekarina");

    // the panel: as wide as reads well, in the middle
    float pw = w * 0.56f < 40.0f * em ? w * 0.56f : 40.0f * em;
    if (pw < 22.0f * em && w > 24.0f * em) pw = 22.0f * em;
    float pad = 1.5f * em, inner = pw - 2 * pad;
    const char *title = menu_text(UI_PREP_TITLE), *note = menu_text(UI_PREP_NOTE);
    float tfs = fs * 1.3f;
    ImVec2 ns = font->CalcTextSizeA(fs, 1e9f, inner, note);
    float bar_h = floorf(0.3f * em) < 3 ? 3 : floorf(0.3f * em);
    // title, a gap, the count line, the bar, the time line, the hairline, the note
    float ph = pad + tfs + 1.1f * em + fs + 0.55f * em + bar_h + 0.5f * em + fs + 1.0f * em + 1 + 0.9f * em + ns.y + pad;
    float x0 = floorf((w - pw) * 0.5f), y0 = floorf((h - ph) * 0.5f), x1 = x0 + pw, y1 = y0 + ph;
    float r = floorf(18 * scale);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), kGlass, r);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), kRule, r, 0, 1.0f);

    // the step's name in the headings' small capitals, after the launcher's mark of a running step: an amber ring with
    // a dot in it
    float y = y0 + pad, rr = floorf(0.36f * em);
    ImVec2 rc(x0 + pad + rr, y + tfs * 0.5f);
    dl->AddCircle(rc, rr, kAmber, 0, 1.6f * scale);
    dl->AddCircleFilled(rc, rr * 0.45f, kAmber);
    dl->AddText(title_font, tfs, ImVec2(x0 + pad + 2 * rr + 0.55f * em, y), kCream, title);
    y += tfs + 1.1f * em;

    // the count at the left, the time left in amber at the right
    char a[48], b[48], count[128];
    grouped(done, a, sizeof a);
    grouped(total, b, sizeof b);
    snprintf(count, sizeof count, menu_text(UI_PREP_COUNT), a, b);
    if (total > 0) dl->AddText(font, fs, ImVec2(x0 + pad, y), kCream, count);
    if (left[0]) {
        ImVec2 ls = font->CalcTextSizeA(fs, 1e9f, 0, left);
        dl->AddText(font, fs, ImVec2(x1 - pad - ls.x, y), kAmber, left);
    }
    y += fs + 0.55f * em;

    // the bar: a track the panel's width and the amber part of the count; before there is a count, an amber piece that
    // runs along it
    float bx0 = x0 + pad, bx1 = x1 - pad, br = bar_h * 0.5f;
    dl->AddRectFilled(ImVec2(bx0, y), ImVec2(bx1, y + bar_h), kTrack, br);
    if (total > 0 && frac > 0) {
        float fx = bx0 + (bx1 - bx0) * frac;
        if (fx < bx0 + bar_h) fx = bx0 + bar_h;
        dl->AddRectFilled(ImVec2(bx0, y), ImVec2(fx, y + bar_h), kAmber, br);
        dl->AddCircleFilled(ImVec2(fx - br, y + br), br, kAmberHot);   // the bar's head a touch brighter
    } else if (total <= 0) {
        float span = (bx1 - bx0) * 0.22f, t = (float)fmod(secs * 0.45, 1.0);
        float sx0 = bx0 + (bx1 - bx0 + span) * t - span, sx1 = sx0 + span;
        if (sx0 < bx0) sx0 = bx0;
        if (sx1 > bx1) sx1 = bx1;
        if (sx1 - sx0 > bar_h) dl->AddRectFilled(ImVec2(sx0, y), ImVec2(sx1, y + bar_h), kAmber, br);
    }
    y += bar_h + 0.5f * em;

    // the time so far under the bar's right end: seconds, then minutes and seconds
    char sec[32] = "";
    int s = (int)secs;
    if (s >= 60) snprintf(sec, sizeof sec, "%d:%02d", s / 60, s % 60);
    else if (s >= 1) snprintf(sec, sizeof sec, menu_text(UI_PREP_SECONDS), s);
    if (sec[0]) {
        ImVec2 ss = font->CalcTextSizeA(fs, 1e9f, 0, sec);
        dl->AddText(font, fs, ImVec2(x1 - pad - ss.x, y), kLabel, sec);
    }
    y += fs + 1.0f * em;

    // why the wait, under a hairline
    dl->AddLine(ImVec2(x0 + pad, y), ImVec2(x1 - pad, y), kRule, 1.0f);
    y += 1 + 0.9f * em;
    dl->AddText(font, fs, ImVec2(x0 + pad, y), kDim, note, NULL, inner);
}
