// The HUD at the picture's edges (REKARINA_HUD_EDGES, on by default). The UI is drawn into the middle 16:9 of a
// picture of another shape (widescreen.c, set wide_hud: its full-screen projection squeezed across, or from top and
// bottom for a narrower picture), so the hearts, the minimap and the button prompts sat where a 16:9 screen has its
// edges, well inside the picture's. Here the HUD's layouts in the common UI archive move them out: each group that
// sits at a side moves out by the width (or height) the squeeze leaves, in the layouts' 3840x2160 units, each drawn
// pane that spans a layout grows by as much, and the animation keys that place a moved pane move with it. The menus
// and the map screen keep their 16:9 in the middle. romfs.c common_ui_overlay calls hud_edges_build at start, for
// the picture of the start, on the archive it serves.
//
// The rules follow a community mod for ultrawide screens (ozwaldorf/oot_ultrawide_ui), read for its behaviour: none
// of its code is here (THIRD_PARTY_NOTICES.md). That mod widens the UI's root and stretches it back; here the UI is
// already kept in its 16:9 shape (wide_hud), so the groups move and nothing is scaled. Which group moves, per layout
// of the HUD list, from the root down (visit), along the axis the picture grew (x for a wider picture, y for a
// narrower one):
// - a drawn pane that spans the layout grows, and its children are looked at the same way
// - a child whose reach (its own rectangle and its children's, through part layouts, drawn sizes over CAP left out:
//   glows, backdrops and hit areas) lies off the layout, or is a long strip off the middle, stays
// - a child that reaches both edges is looked into; one across the middle that touches one edge moves whole when it
//   is small (a bar from the middle to an edge), else it is looked into; one about the middle is looked into
// - the rest are side groups: the children on one side move together when the side's reach comes near the edge or
//   its middle is far out (SIDE), else each of them is looked into.
// The minimap is in the map screen's layout (MapMenu_00), whose map screen must stay: its minimap branches move, and
// the map icons' layer, which animation keys place per map mode (0 for the map screen, the minimap's place for the
// minimap), moves at the keys out at a side only.
//
// The layout format (LayoutResData, a .buil in the archive's SARC), offsets from the .buil's start: "UIL\0" header;
// at +0x20 from it the panes (names, records, hashes: pointers to tables of 8-byte pointers, then the count), at +0xc0
// the parts (record: +0 the part layout's name, +0x40 its pane), at +0x140 the animations. A pane record: +0x10 scale
// x, y, +0x18 rotation, +0x1c translation x, y (y up, the layout's middle 0), +0x28 the parent (0xffffffff: none),
// +0x2c width, height, +0x38 flags: bits 12-13 the origin across (0 left, 1 middle, 2 right), bits 14-15 down (0 top,
// 1 middle, 2 bottom). An animation's info: +0 the name, +8 the targets, +0x18 the curves, +0x38 the constants. A
// target: the key (7f b1 b2 [b3]: pane ((b2 & 7) << 4) | (b1 >> 3), property (b2 >> 5, b3): (3, 1) translation, (1, 2)
// size), +8 the first curve (0xffff: none, the values are constants taken in the targets' order), +12 flags (bits 16+
// the type, 0xd or 0xe for a float track; a curve target's components in the low bits, a constant target's count in
// bits 8-15); one curve or constant per component, consecutive. A curve: the key header (+0x10 the key count) and the
// value header (+8 the values, 8 bytes a key, the value first).
#ifdef GAME_OOT
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"

static const char *const hud_layouts[] = {
    "PlayerStatus_00", "ActionGuide_00", "ActionGuideTips_00", "ActionGuideTutorial_00", "CtrlGuide_00", "DoCommand_00",
    "EnemyInfo_00", "HorseGauge_00", "Location_00", "MiniGameTimer_00", "NumDisplay_00", "NumDisplayMiniGame_00",
    "PickUpWin_00", "SimpleInfo_00", "SaveLoadIcon_00", "ChallengeAttention_00", "ReadyGo_00", "MiniGameFinish_00",
    "MessageInGame_00", "EventSkip_00", "DemoNickname_00"};
// the map screen's layout: its minimap groups move whole (at the bottom right), the icons' layer at its side keys
#define MAP_LAYOUT "MapMenu_00"
static const char *const map_panes[] = {"N_VRS_00", "N_MiniMapCap_00", "N_EventEndIn_01", "N_MiniMap_00"};
static const char *const map_key_panes[] = {"N_MapIcon_00", "N_PatternDungeonMini_01"};

// Per axis: half the layout, within TOL of both edges spans it, within NEAR of an edge is at it, a group whose middle
// is SIDE out sits at a side, drawn sizes of CAP or more do not count in a reach, an animation key SIDE_KEY out places
// its pane at a side. Across the values measured on the HUD's layouts; down the same shares of the height.
typedef struct { double half, tol, near, side, cap, side_key; } Axis;
static const Axis axes[2] = {{1920, 40, 150, 1100, 960, 1000}, {1080, 40, 150, 620, 540, 500}};
#define MAX_DEPTH 48

typedef struct {
    const char *name, *part;   // in the archive's bytes; part: the part layout's name or NULL
    uint64_t rec;               // the record's offset in the layout
    float s[2], t[2], size[2];
    int anchor[2], kid, next;   // first child, next sibling (-1: none), in the panes' order
} Pane;

typedef struct {
    const uint8_t *b;   // the layout's bytes as the game shipped them (read)
    uint8_t *w;         // the same bytes in the archive being served (written)
    uint64_t n, uil;
    int count;
    Pane *p;
} Layout;

typedef struct { const char *name; uint64_t start, end; } Node;   // a .buil of the archive (offsets in the SARC)

typedef struct {
    const uint8_t *orig;   // the archive as it came
    uint8_t *d;            // the archive served
    Node *nodes;
    int nnodes, a;         // a: 0 across, 1 down
    double extra, f;       // how far a side group moves, how many times a spanning pane grows
    struct { const char *name; int state; double lo, hi; } memo[256];   // part layouts' reach (state 1 busy, 2 done)
    int nmemo;
    struct { int pane, op; double v; } *acts;   // op: 0 move, 1 grow, 2 move the side keys
    int nacts, cap_acts;
} Plan;

static int u64_at(const Layout *L, uint64_t off, uint64_t *v) {
    if (off > L->n || L->n - off < 8) return 0;
    memcpy(v, L->b + off, 8);
    return 1;
}
static int u32_at(const Layout *L, uint64_t off, uint32_t *v) {
    if (off > L->n || L->n - off < 4) return 0;
    memcpy(v, L->b + off, 4);
    return 1;
}
static const char *str_at(const Layout *L, uint64_t off) {
    if (off >= L->n || !memchr(L->b + off, 0, (size_t)(L->n - off))) return NULL;
    return (const char *)L->b + off;
}

// The panes of the .buil at [start, end) of the archive; 0 when it is not of the known shape.
static int layout_read(Layout *L, const Plan *P, uint64_t start, uint64_t end) {
    memset(L, 0, sizeof *L);
    L->b = P->orig + start, L->w = P->d + start, L->n = end - start;
    const uint8_t *u = NULL;
    for (uint64_t i = 0; i + 4 <= L->n; i++)
        if (!memcmp(L->b + i, "UIL", 4)) { u = L->b + i; break; }
    if (!u) return 0;
    L->uil = (uint64_t)(u - L->b);
    uint64_t names, recs;
    uint32_t count;
    if (!u64_at(L, L->uil + 0x20, &names) || !u64_at(L, L->uil + 0x28, &recs) || !u32_at(L, L->uil + 0x38, &count) ||
        !count || count > 4096)
        return 0;
    L->p = calloc(count, sizeof *L->p);
    if (!L->p) return 0;
    L->count = (int)count;
    int *last = malloc(count * sizeof *last);
    if (!last) return 0;
    for (int i = 0; i < L->count; i++) {
        Pane *p = &L->p[i];
        uint64_t no, r;
        uint32_t parent, flags;
        if (!u64_at(L, names + 8 * (uint64_t)i, &no) || !(p->name = str_at(L, no)) ||
            !u64_at(L, recs + 8 * (uint64_t)i, &r) || r > L->n || L->n - r < 0x44 || !u32_at(L, r + 0x28, &parent) ||
            !u32_at(L, r + 0x38, &flags) || (parent != 0xffffffffu && (parent >= count || (int)parent == i))) {
            free(last);
            return 0;
        }
        p->rec = r;
        memcpy(p->s, L->b + r + 0x10, 8), memcpy(p->t, L->b + r + 0x1c, 8), memcpy(p->size, L->b + r + 0x2c, 8);
        p->anchor[0] = (int)(flags >> 12 & 3), p->anchor[1] = (int)(flags >> 14 & 3);
        p->kid = p->next = last[i] = -1;
        if (parent != 0xffffffffu) {   // children in the panes' order
            Pane *q = &L->p[parent];
            if (q->kid < 0) q->kid = i;
            else L->p[last[parent]].next = i;
            last[parent] = i;
        }
    }
    free(last);
    uint64_t precs;
    uint32_t pn;
    if (u64_at(L, L->uil + 0xc8, &precs) && u32_at(L, L->uil + 0xd8, &pn))
        for (uint32_t i = 0; i < pn && i < 4096; i++) {
            uint64_t r, lo;
            uint32_t pi;
            if (u64_at(L, precs + 8 * (uint64_t)i, &r) && u64_at(L, r, &lo) && u32_at(L, r + 0x40, &pi) &&
                pi < count)
                L->p[pi].part = str_at(L, lo);
        }
    return 1;
}

static int drawn(const Pane *p, int a) {
    return strncmp(p->name, "N_", 2) && strcmp(p->name, "RootPane") && !p->part && p->size[a] > 0;
}

// The span a pane covers along axis a, its origin at x and its scale k.
static void rect(const Pane *p, int a, double x, double k, double *lo, double *hi) {
    double w = fabs(k) * p->size[a];
    *lo = x - w * (a ? 2 - p->anchor[1] : p->anchor[0]) / 2.0;
    *hi = *lo + w;
}

static int reach_layout(Plan *P, const char *name, double *lo, double *hi);

// A pane's reach along the axis: its rectangle and its children's (a part pane: its layout's), sizes from CAP left out.
static void reach(Plan *P, const Layout *L, int i, double x, double k, double *lo, double *hi, int depth) {
    const Pane *p = &L->p[i];
    int a = P->a;
    double e0, e1;
    if (p->part && reach_layout(P, p->part, &e0, &e1)) {
        if (k > 0) *lo = x + k * e0, *hi = x + k * e1;
        else *lo = x + k * e1, *hi = x + k * e0;
        return;
    }
    *lo = *hi = x;
    if (drawn(p, a) && fabs(k) * p->size[a] < axes[a].cap) rect(p, a, x, k, lo, hi);
    if (depth > MAX_DEPTH) return;
    for (int c = p->kid; c >= 0; c = L->p[c].next) {
        double c0, c1;
        reach(P, L, c, x + k * L->p[c].t[a], k * L->p[c].s[a], &c0, &c1, depth + 1);
        if (c0 < *lo) *lo = c0;
        if (c1 > *hi) *hi = c1;
    }
}

static int find_node(const Plan *P, const char *name) {
    size_t n = strlen(name);
    for (int k = 0; k < P->nnodes; k++)
        if (!strncmp(P->nodes[k].name, name, n) && !strcmp(P->nodes[k].name + n, ".buil")) return k;
    return -1;
}

// A part layout's reach from its root, of its first copy, as shipped; 0 when there is none (or it is being measured).
static int reach_layout(Plan *P, const char *name, double *lo, double *hi) {
    int m = 0;
    while (m < P->nmemo && strcmp(P->memo[m].name, name)) m++;
    if (m < P->nmemo) {
        *lo = P->memo[m].lo, *hi = P->memo[m].hi;
        return P->memo[m].state == 2;
    }
    if (P->nmemo == (int)(sizeof P->memo / sizeof P->memo[0])) return 0;
    P->nmemo++;
    P->memo[m].name = name, P->memo[m].state = 1, P->memo[m].lo = P->memo[m].hi = 0;
    int k = find_node(P, name);
    Layout L;
    if (k >= 0 && layout_read(&L, P, P->nodes[k].start, P->nodes[k].end)) {
        reach(P, &L, 0, 0.0, 1.0, &P->memo[m].lo, &P->memo[m].hi, 0);
        P->memo[m].state = 2;
    }
    free(k >= 0 ? L.p : NULL);
    *lo = P->memo[m].lo, *hi = P->memo[m].hi;
    return P->memo[m].state == 2;
}

static void act(Plan *P, int pane, int op, double v) {
    if (P->nacts == P->cap_acts) {
        int cap = P->cap_acts ? P->cap_acts * 2 : 32;
        void *n = realloc(P->acts, (size_t)cap * sizeof *P->acts);
        if (!n) return;
        P->acts = n, P->cap_acts = cap;
    }
    P->acts[P->nacts].pane = pane, P->acts[P->nacts].op = op, P->acts[P->nacts].v = v;
    P->nacts++;
}

typedef struct { int i; double x, k, lo, hi; } Member;

// The children of pane pi (its origin at x, its scale k): what grows, what moves, what is looked into.
static void visit(Plan *P, const Layout *L, int pi, double x, double k, int depth) {
    if (depth > MAX_DEPTH) return;
    int a = P->a;
    const Axis *ax = &axes[a];
    double E = ax->half;
    Member *side[2] = {malloc((size_t)L->count * sizeof(Member)), malloc((size_t)L->count * sizeof(Member))};
    int ns[2] = {0, 0};
    for (int c = L->p[pi].kid; c >= 0 && side[0] && side[1]; c = L->p[c].next) {
        const Pane *p = &L->p[c];
        double cx = x + k * p->t[a], ck = k * p->s[a], lo, hi;
        if (drawn(p, a)) {
            rect(p, a, cx, ck, &lo, &hi);
            if (lo <= -E + ax->tol && hi >= E - ax->tol) {   // spans the layout
                act(P, c, 1, 0);
                visit(P, L, c, cx, ck, depth + 1);
                continue;
            }
        }
        reach(P, L, c, cx, ck, &lo, &hi, 0);
        if (lo >= E || hi <= -E || (hi - lo > 2.5 * E && fabs(cx) > 1)) continue;   // off the layout, a strip
        if (lo < -E - ax->near) lo = -E - ax->near;
        if (hi > E + ax->near) hi = E + ax->near;
        if (lo <= -E + ax->tol && hi >= E - ax->tol) {
            visit(P, L, c, cx, ck, depth + 1);
            continue;
        }
        if (lo < 0 && hi > 0 && fmin(-lo, hi) > 0.25 * (hi - lo)) {   // across the middle
            int low = lo <= -E + ax->near, high = hi >= E - ax->near;
            if (low != high && (p->kid < 0 || hi - lo < E) && fabs(k) > 1e-6) act(P, c, 0, (high ? 1 : -1) * P->extra / k);
            else visit(P, L, c, cx, ck, depth + 1);
            continue;
        }
        if ((lo < 0 && hi > 0 && fabs(lo + hi) / 2 < ax->near) || (p->kid >= 0 && fabs(cx) < 1 && lo < 0 && hi > 0)) {
            visit(P, L, c, cx, ck, depth + 1);
            continue;
        }
        int s = lo + hi >= 0;
        side[s][ns[s]++] = (Member){c, cx, ck, lo, hi};
    }
    for (int s = 0; s < 2 && side[0] && side[1]; s++) {
        if (!ns[s]) continue;
        double lo = side[s][0].lo, hi = side[s][0].hi;
        for (int m = 1; m < ns[s]; m++) lo = fmin(lo, side[s][m].lo), hi = fmax(hi, side[s][m].hi);
        double outer = s ? hi : -lo;
        if ((outer >= E - ax->near || fabs(lo + hi) / 2 >= ax->side) && fabs(k) > 1e-6)
            for (int m = 0; m < ns[s]; m++) act(P, side[s][m].i, 0, (s ? 1 : -1) * P->extra / k);
        else
            for (int m = 0; m < ns[s]; m++) visit(P, L, side[s][m].i, side[s][m].x, side[s][m].k, depth + 1);
    }
    free(side[0]);
    free(side[1]);
}

// Every float an animation of the layout sets for property prop (1 translation, 2 size) of pane `pane`, component a:
// fn(offset in the layout); the count.
static int track_floats(const Layout *L, int pane, int prop, int a, void (*fn)(const Layout *, uint64_t, void *),
                        void *ctx) {
    uint64_t arecs;
    uint32_t an;
    int n = 0;
    if (!u64_at(L, L->uil + 0x148, &arecs) || !u32_at(L, L->uil + 0x158, &an)) return 0;
    for (uint32_t i = 0; i < an && i < 4096; i++) {
        uint64_t rec, info, tp, cp, consts;
        uint32_t tn, cn, ci = 0;
        if (!u64_at(L, arecs + 8 * (uint64_t)i, &rec) || !u64_at(L, rec, &info) || !u64_at(L, info + 8, &tp) ||
            !u32_at(L, info + 0x10, &tn) || !u64_at(L, info + 0x18, &cp) || !u32_at(L, info + 0x20, &cn) ||
            !u64_at(L, info + 0x38, &consts))
            continue;
        for (uint32_t j = 0; j < tn && j < 65536; j++) {
            uint64_t t, kp;
            uint32_t curve, flags;
            if (!u64_at(L, tp + 8 * (uint64_t)j, &t) || !u64_at(L, t, &kp) || !u32_at(L, t + 8, &curve) ||
                !u32_at(L, t + 12, &flags))
                break;
            curve &= 0xffff;
            uint32_t first = ci, ncomp = curve == 0xffff ? flags >> 8 & 0xff : flags & 0xff;
            if (curve == 0xffff) ci += ncomp;   // constants are taken in the targets' order, whatever they drive
            else if (!ncomp) ncomp = 1;
            const char *k = str_at(L, kp);
            size_t kl = k ? strlen(k) : 0;
            if (kl < 3 || (uint8_t)k[0] != 0x7f) continue;
            int b1 = (uint8_t)k[1], b2 = (uint8_t)k[2], b3 = kl > 3 ? (uint8_t)k[3] : 0;
            int p = (b2 >> 5) == 3 && b3 == 1 ? 1 : (b2 >> 5) == 1 && b3 == 2 ? 2 : 0;
            if (p != prop || ((flags >> 16) != 0xd && (flags >> 16) != 0xe)) continue;
            if (((b2 & 7) << 4 | b1 >> 3) != pane || (uint32_t)a >= ncomp) continue;
            if (curve == 0xffff) {
                fn(L, consts + 4 * (uint64_t)(first + a), ctx), n++;
                continue;
            }
            uint64_t c, kh, vh, vals;
            uint32_t nkeys;
            if (curve + a >= cn || !u64_at(L, cp + 8 * (uint64_t)(curve + a), &c) || !u64_at(L, c, &kh) ||
                !u64_at(L, c + 8, &vh) || !u32_at(L, kh + 0x10, &nkeys) || !u64_at(L, vh + 8, &vals))
                continue;
            for (uint32_t m = 0; m < nkeys && m < 65536; m++) fn(L, vals + 8 * (uint64_t)m, ctx), n++;
        }
    }
    return n;
}

typedef struct { int op; double v, f, side_key; int moved; } KeyEdit;

static void key_edit(const Layout *L, uint64_t off, void *ctx) {
    KeyEdit *e = ctx;
    if (off > L->n || L->n - off < 4) return;
    float x;
    memcpy(&x, L->w + off, 4);
    if (e->op == 2 && fabs(x) < e->side_key) return;   // a key of the middle (the map screen's) stays
    x = e->op == 1 ? (float)(x * e->f) : e->op == 2 ? (float)(x + copysign(fabs(e->v), x)) : (float)(x + e->v);
    memcpy(L->w + off, &x, 4);
    e->moved++;
}

// The plan's moves on the layout: its records and the animation keys of the panes moved.
static int apply(const Plan *P, const Layout *L) {
    int a = P->a, keys = 0;
    for (int m = 0; m < P->nacts; m++) {
        const Pane *p = &L->p[P->acts[m].pane];
        KeyEdit e = {P->acts[m].op, P->acts[m].v, P->f, axes[a].side_key, 0};
        if (e.op == 0) {   // the record's translation
            float t;
            memcpy(&t, L->w + p->rec + 0x1c + 4 * a, 4);
            t = (float)(t + e.v);
            memcpy(L->w + p->rec + 0x1c + 4 * a, &t, 4);
        } else if (e.op == 1) {   // the record's size
            float s;
            memcpy(&s, L->w + p->rec + 0x2c + 4 * a, 4);
            s = (float)(s * P->f);
            memcpy(L->w + p->rec + 0x2c + 4 * a, &s, 4);
        }
        track_floats(L, P->acts[m].pane, e.op == 1 ? 2 : 1, a, key_edit, &e);
        keys += e.moved;
    }
    return keys;
}

static int in_list(const char *name, const char *const *list, int n) {
    for (int i = 0; i < n; i++)
        if (!strcmp(name, list[i])) return 1;
    return 0;
}

// The HUD's layouts of the common UI archive orig (a SARC, n bytes, the layouts as shipped) moved out for a picture fx
// times wider or fy times taller than 16:9, written into d (a copy of it). The number of layouts changed (each of the
// archive's copies of a layout counts); *moves and *keys: the panes and animation keys moved. Logs the moves of the
// first copy of each layout.
int hud_edges_build(const uint8_t *orig, uint8_t *d, size_t n, double fx, double fy, int *moves, int *keys) {
    *moves = *keys = 0;
    if (n < 0x14 || memcmp(orig, "SARC", 4) || (fx <= 1.001 && fy <= 1.001)) return 0;
    Plan *P = calloc(1, sizeof *P);
    if (!P) return 0;
    P->orig = orig, P->d = d;
    P->a = fx > 1.001 ? 0 : 1;
    P->f = P->a ? fy : fx;
    P->extra = axes[P->a].half * (P->f - 1);
    uint32_t hdr = (uint32_t)(orig[4] | orig[5] << 8), data, count = 0;
    memcpy(&data, orig + 0xc, 4);
    if (hdr + 8 <= n) count = (uint32_t)(orig[hdr + 6] | orig[hdr + 7] << 8);
    size_t sfnt = (size_t)hdr + 0xc + 0x10 * (size_t)count;
    P->nodes = calloc(count ? count : 1, sizeof *P->nodes);
    for (uint32_t k = 0; P->nodes && k < count && sfnt + 8 <= n; k++) {
        const uint8_t *node = orig + hdr + 0xc + 0x10 * (size_t)k;
        uint32_t attr, start, end;
        memcpy(&attr, node + 4, 4), memcpy(&start, node + 8, 4), memcpy(&end, node + 12, 4);
        size_t at = sfnt + 8 + (size_t)(attr & 0xffffff) * 4;
        if (at >= n || !memchr(orig + at, 0, n - at) || end < start || (uint64_t)data + end > n) continue;
        const char *name = (const char *)orig + at, *leaf = strrchr(name, '/');
        P->nodes[P->nnodes++] = (Node){leaf ? leaf + 1 : name, (uint64_t)data + start, (uint64_t)data + end};
    }
    int changed = 0, nhud = (int)(sizeof hud_layouts / sizeof *hud_layouts);
    char logged[32][32];
    int nlogged = 0;
    for (int k = 0; k < P->nnodes; k++) {
        char name[64];
        size_t len = strlen(P->nodes[k].name);
        if (len < 6 || len - 5 >= sizeof name || strcmp(P->nodes[k].name + len - 5, ".buil")) continue;
        memcpy(name, P->nodes[k].name, len - 5), name[len - 5] = 0;
        int map = !strcmp(name, MAP_LAYOUT);
        if (!map && !in_list(name, hud_layouts, nhud)) continue;
        Layout L;
        if (!layout_read(&L, P, P->nodes[k].start, P->nodes[k].end) || L.count > 128) {
            // a pane index of more than 7 bits is not in the animation keys' form read here (track_floats)
            rt_log("hud edges: %s is not of the known shape; it stays in the middle", name);
            free(L.p);
            continue;
        }
        P->nacts = 0;
        if (map) {   // the minimap's groups toward its corner (bottom right), the icons' layer at its side keys
            for (int i = 0; i < L.count; i++)
                if (in_list(L.p[i].name, map_panes, 4)) act(P, i, 0, P->a ? -P->extra : P->extra);
                else if (in_list(L.p[i].name, map_key_panes, 2)) act(P, i, 2, P->extra);
        } else {
            visit(P, &L, 0, 0.0, 1.0, 0);
        }
        int kmoved = apply(P, &L);
        *keys += kmoved, *moves += P->nacts, changed += P->nacts > 0;
        int seen = 0;
        for (int m = 0; m < nlogged; m++) seen |= !strcmp(logged[m], name);
        if (!seen && P->nacts && nlogged < 32) {   // the first copy's moves: which pane, how far, or how many times
            char line[900];
            int at = snprintf(line, sizeof line, "hud edges: %s:", name);
            for (int m = 0; m < P->nacts && at < (int)sizeof line - 64; m++) {
                const char *pn = L.p[P->acts[m].pane].name;
                at += P->acts[m].op == 1 ? snprintf(line + at, sizeof line - at, " %s x%.3f", pn, P->f)
                      : P->acts[m].op == 2
                          ? snprintf(line + at, sizeof line - at, " %s keys out by %.0f", pn, fabs(P->acts[m].v))
                      : snprintf(line + at, sizeof line - at, " %s %+.0f", pn, P->acts[m].v);
            }
            rt_log("%s (%d animation keys)", line, kmoved);
            snprintf(logged[nlogged++], sizeof logged[0], "%s", name);
        }
        free(L.p);
    }
    free(P->acts);
    free(P->nodes);
    free(P);
    return changed;
}
#endif
