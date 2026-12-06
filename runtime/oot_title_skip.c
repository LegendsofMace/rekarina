// OoT: Skip title screen (REKARINA_SKIP_TITLE, the Game tab's row). A start with a save goes from the game's own setup
// straight to the saved-game load: no title screen, file list or check, and no presses. It does what Longshot's Skip
// title screen mod does (Longshot, game/crates/content/src/ainb/title.rs skip_title and game/crates/game-core/src/
// title.rs pick, read for behaviour); the code is ours.
//
// 1. The save (oot_title_skip_arm, at start, from romfs.c title_skip_overlay): the newest save the file list can load,
//    a slot_00 to slot_05 folder of the account's save folder with a progress.sav that is not empty and a caption.sav,
//    the newest by progress.sav's time. (A slot without caption.sav has no record on the list, so the pick would fail
//    with the title already gone; slot_06 and up are another mode's, which the list's six records do not hold.) None:
//    nothing changes.
// 2. The graph (oot_title_graph_skip, from the same romfs.c function): the title graph, Sequence/NormalTitle.module.ainb,
//    served changed so its save branch goes from the title's setup straight to the load. The graph is found by its
//    shape, never by offsets: the one bool selector fed by SeqQueryIsExistSave (its True child is the title's sequence
//    of three children: the setup, the button wait and the wait's result), the one sequence with
//    TitleToMainWithLoadSave.module among its children (the load that Continue and a save card end in), and the one
//    two-child simultaneous node that hides the title and stops its animation (the title's teardown). Two links change:
//    the wait's to the teardown, the result's to the load. The selector and the setup still run as the game has them.
//    A graph of any other shape is served untouched and the title shows.
// 3. The pick (oot_title_skip_tick, at each pad read on the game's main thread, from oot_warp.c oot_warp_tick): once
//    the title's graph has started (it sets the game data flag UI_Debug_IsOpenedTitle), the save list's own pick of the
//    slot: once the caption manager has loaded its six records, the one of the slot, usable and with its screenshot,
//    is the save, and its slot is written into the game data's CaptionData.SelectedSavePathIndex through the
//    blackboard, as the save list's card does. The game then loads that save its own way. After the pick, or when it
//    cannot be made, romfs.c serves the game's own graph again (oot_title_skip_serving), so a later return to the title
//    shows it.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "platform/platform.h"

#ifdef GAME_OOT

// ---- the game's side (the lifted main; the same build as the rest of oot_warp.c's offsets)
enum {
    CAPTIONS_HOLDER = 0x4e78e38,     // main+: -> the caption manager (the save list's records)
    BLACKBOARD_HOLDER = 0x4e842a8,   // main+: -> the game data's blackboard
    FN_RECORD = 0x33ad490,           // (captions, record **out, index) -> bit 0: a record is there (loaded)
    FN_FIND_STRUCT = 0x9b3eb0,       // (blackboard, handle *out, struct hash) -> bit 0: found
    FN_SET_INT = 0x9b39e0,           // (blackboard, value, handle *, field hash)
    FN_GAME_DATA_BOOL = 0x20d9c0,    // (manager, bool *out, name hash) -> found (oot_warp.c)
    GAME_DATA_SLOT = 0x4c7e180,      // main+: -> holder -> the game data manager (oot_warp.c)
};
#define HASH_TITLE_OPENED 0x3e302b4cu   // murmur3 "UI_Debug_IsOpenedTitle"
#define HASH_CAPTION_DATA 0x46926d32u   // "CaptionData"
#define HASH_SELECTED_SAVE 0xd13d898bu  // "SelectedSavePathIndex"
#define RECORD_SLOT 4                   // a caption record: u32 slot
#define RECORD_SHOT 240                 // u64 screenshot, ~0 when it has none
#define RECORD_STATE 640                // u8; bit 1: usable
#define SLOTS 6                         // the save list's records
#define PICK_WAIT_NS 90000000000ull     // after the title started: the records must load within 90 s

static volatile int32_t live;   // 1 from the changed graph's serving until the pick, or the reason it cannot be made
static int slot = -1;           // the save's slot (oot_title_skip_arm)
static uint64_t opened_ns;      // when the title's start was seen (the pick's 90 s count from it)

static void end(const char *why) {
    rt_log("skip title: %s: the title screen shows", why);
    __atomic_store_n(&live, 0, __ATOMIC_RELEASE);
}

// ---- 1. the save

// The slot to start in, or -1 (logged): the newest loadable one of <profile>/save/<account>/.
int oot_title_skip_arm(void) {
    uint64_t uid[2];
    account_uid(uid);
    char root[1400], p[1500];
    snprintf(root, sizeof root, "%s/save/%016llx%016llx", rt_config()->profile, (unsigned long long)uid[1],
             (unsigned long long)uid[0]);
    int best = -1;
    int64_t best_t = 0;
    for (int k = 0; k < SLOTS; k++) {
        int64_t made, written;
        snprintf(p, sizeof p, "%s/slot_%02d/caption.sav", root, k);
        if (plat_file_size(p) <= 0) continue;
        snprintf(p, sizeof p, "%s/slot_%02d/progress.sav", root, k);
        if (plat_file_size(p) <= 0 || !plat_file_times(p, &made, &written)) continue;
        if (best < 0 || written > best_t) best = k, best_t = written;
    }
    if (best < 0) {
        rt_log("skip title: no save the file list can load (slot_00 to slot_05 with progress.sav and caption.sav in "
               "%s): the title screen shows", root);
        return -1;
    }
    slot = best;
    rt_log("skip title: starting in slot_%02d (%s/slot_%02d), past the title screen", best, root, best);
    return best;
}

// ---- 2. the graph

// The script graph's layout (version 0x408): a header of 0x74 bytes, 0x18 a command, 0x3C a node, a node's body of
// 0xA4 bytes before its link table. Every read is bounded: the bytes are the game's and nothing in them is trusted.
enum { HEADER = 0x74, COMMAND = 0x18, NODE = 0x3c, BODY = 0xa4 };
enum { SEQUENTIAL = 2, SIMULTANEOUS = 3, RESULT = 5, BOOL_SELECTOR = 7 };   // node kinds (u16 at +0)
enum { LINK_INPUT = 0, LINK_CHILD = 2, LINK_RESULT_INPUT = 4 };            // link groups (the body's pairs at +0x90)
#define MAX_LINKS 16

typedef struct { const uint8_t *b; size_t n; uint32_t nodes; size_t node_base, strings; } Graph;
typedef struct { size_t at; uint32_t target; const char *name; } Link;

static int u16_at(const Graph *g, size_t at, uint32_t *v) {
    if (at > g->n || g->n - at < 2) return 0;
    *v = g->b[at] | (uint32_t)g->b[at + 1] << 8;
    return 1;
}
static int u32_at(const Graph *g, size_t at, uint32_t *v) {
    if (at > g->n || g->n - at < 4) return 0;
    *v = g->b[at] | (uint32_t)g->b[at + 1] << 8 | (uint32_t)g->b[at + 2] << 16 | (uint32_t)g->b[at + 3] << 24;
    return 1;
}
// A string of the string table: NULL unless it ends inside the file.
static const char *string_at(const Graph *g, uint32_t off) {
    size_t at = g->strings + off;
    if (at < g->strings || at >= g->n || !memchr(g->b + at, 0, g->n - at)) return NULL;
    return (const char *)g->b + at;
}
static size_t node_at(const Graph *g, uint32_t node) { return g->node_base + (size_t)node * NODE; }
static int kind(const Graph *g, uint32_t node) {
    uint32_t k;
    return u16_at(g, node_at(g, node), &k) ? (int)k : -1;
}
static int named(const Graph *g, uint32_t node, const char *name) {
    uint32_t off;
    const char *s = u32_at(g, node_at(g, node) + 8, &off) ? string_at(g, off) : NULL;
    return s && !strcmp(s, name);
}
// The links of one group of a node, in order (a bad entry ends them): their count.
static int links(const Graph *g, uint32_t node, int group, Link *out) {
    uint32_t body;
    if (!u32_at(g, node_at(g, node) + 20, &body) || body > g->n || g->n - body < BODY) return 0;
    unsigned count = g->b[body + 0x90 + 2 * group], first = g->b[body + 0x91 + 2 * group];
    int k = 0;
    for (unsigned i = 0; i < count && k < MAX_LINKS; i++) {
        uint32_t at, target, name;
        if (!u32_at(g, body + BODY + 4 * (size_t)(first + i), &at) || !u32_at(g, at, &target) ||
            !u32_at(g, (size_t)at + 4, &name) || target >= g->nodes)
            break;
        const char *s = string_at(g, name);
        out[k++] = (Link){at, target, s ? s : ""};
    }
    return k;
}
// The True child of a bool selector fed by SeqQueryIsExistSave with one True and one False child, else -1.
static int64_t save_selector(const Graph *g, uint32_t node) {
    Link l[MAX_LINKS];
    if (kind(g, node) != BOOL_SELECTOR) return -1;
    int n = links(g, node, LINK_INPUT, l), fed = 0;
    for (int i = 0; i < n; i++) fed |= named(g, l[i].target, "SeqQueryIsExistSave");
    if (!fed) return -1;
    n = links(g, node, LINK_CHILD, l);
    int yes = 0, no = 0;
    int64_t to = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(l[i].name, "True")) yes++, to = l[i].target;
        else if (!strcmp(l[i].name, "False")) no++;
    return yes == 1 && no == 1 ? to : -1;
}
static int load_sequence(const Graph *g, uint32_t node) {
    Link l[MAX_LINKS];
    if (kind(g, node) != SEQUENTIAL) return 0;
    int n = links(g, node, LINK_CHILD, l);
    for (int i = 0; i < n; i++)
        if (named(g, l[i].target, "TitleToMainWithLoadSave.module")) return 1;
    return 0;
}
static int teardown(const Graph *g, uint32_t node) {
    Link l[MAX_LINKS];
    if (kind(g, node) != SIMULTANEOUS || links(g, node, LINK_CHILD, l) != 2) return 0;
    int vis = 0, stop = 0;
    for (int i = 0; i < 2; i++)
        vis += named(g, l[i].target, "SeqOneShotSetScreenVisible"),
        stop += named(g, l[i].target, "SeqOneShotRequestStopAnimationScreen");
    return vis == 1 && stop == 1;
}
static void put32(uint8_t *b, size_t at, uint32_t v) {
    b[at] = (uint8_t)v, b[at + 1] = (uint8_t)(v >> 8), b[at + 2] = (uint8_t)(v >> 16), b[at + 3] = (uint8_t)(v >> 24);
}

// Changes the title graph b[0..n) in place so its save branch goes straight to the saved-game load: 1 changed, 2 it
// already does (a copy changed before), 0 refused with every byte as it was (*why says why).
int oot_title_graph_skip(uint8_t *b, size_t n, const char **why) {
    Graph g = {b, n, 0, 0, 0};
    uint32_t version, commands, nodes, strings;
    if (n < HEADER || memcmp(b, "AIB ", 4) || !u32_at(&g, 4, &version) || version != 0x408 ||
        !u32_at(&g, 0x0c, &commands) || !u32_at(&g, 0x10, &nodes) || !u32_at(&g, 0x24, &strings) || commands > 64 ||
        nodes > 4096 || HEADER + (size_t)commands * COMMAND + (size_t)nodes * NODE > n || strings >= n) {
        *why = "not a script graph of version 0x408";
        return 0;
    }
    g.nodes = nodes, g.node_base = HEADER + (size_t)commands * COMMAND, g.strings = strings;
    int64_t title = -1, load = -1, down = -1;
    int titles = 0, loads = 0, downs = 0;
    for (uint32_t i = 0; i < nodes; i++) {
        int64_t t = save_selector(&g, i);
        if (t >= 0) titles++, title = t;
        if (load_sequence(&g, i)) loads++, load = i;
        if (teardown(&g, i)) downs++, down = i;
    }
    if (titles != 1 || loads != 1) {
        *why = "not exactly one save selector and one saved-game load";
        return 0;
    }
    Link c[MAX_LINKS], in[MAX_LINKS];
    if (downs != 1 || kind(&g, (uint32_t)title) != SEQUENTIAL || links(&g, (uint32_t)title, LINK_CHILD, c) != 3) {
        *why = "the title's sequence or its teardown did not match";
        return 0;
    }
    const Link *wait = &c[1], *result = &c[2];
    if (wait->target == (uint32_t)down && result->target == (uint32_t)load) return 2;
    if (!named(&g, wait->target, "SeqExecuteWaitScreenButtonInput") || kind(&g, result->target) != RESULT ||
        links(&g, result->target, LINK_RESULT_INPUT, in) != 1 || in[0].target != wait->target || wait->at == result->at) {
        *why = "the title's wait or its result did not match";
        return 0;
    }
    put32(b, wait->at, (uint32_t)down);
    put32(b, result->at, (uint32_t)load);
    return 1;
}

// romfs.c: the changed graph is served from now on (its overlay is in place), or not (why).
void oot_title_skip_served(int ok, const char *why) {
    if (ok) __atomic_store_n(&live, 1, __ATOMIC_RELEASE);
    else end(why);
}

// romfs.c romfs_open: whether the changed graph is still the one to serve.
int oot_title_skip_serving(void) { return __atomic_load_n(&live, __ATOMIC_ACQUIRE); }

// ---- 3. the pick

static uint64_t g64(uint64_t a) {
    uint64_t v = 0;
    return a >= 0x10000 && a < RT_ADDRESS_LIMIT && !(a & 7) && plat_mem_read(a, &v, 8) ? v : 0;
}
static int gread(uint64_t a, void *out, unsigned n) { return a >= 0x10000 && a < RT_ADDRESS_LIMIT && plat_mem_read(a, out, n); }

// Whether the title's graph has started (its first node set UI_Debug_IsOpenedTitle).
static int title_opened(Cpu *c, uint64_t base) {
    uint64_t mgr = g64(g64(base + GAME_DATA_SLOT));
    if (!mgr) return 0;
    Cpu saved = *c;
    uint64_t out = (c->sp - 0x40) & ~0xfull;
    memset((void *)(uintptr_t)out, 0, 8);
    c->sp = out;
    int found = (int)(rt_call(c, base + FN_GAME_DATA_BOOL, 3, mgr, out, (uint64_t)HASH_TITLE_OPENED) & 1);
    int v = *(uint8_t *)(uintptr_t)out & 1;
    *c = saved;
    return found && v;
}

// The save list's pick of the slot: 1 picked, 0 not yet (the records not loaded), -1 it cannot be made (*why).
static int pick(Cpu *c, uint64_t base, const char **why) {
    uint64_t captions = g64(base + CAPTIONS_HOLDER), board = g64(base + BLACKBOARD_HOLDER);
    if (!captions || !board) return 0;
    Cpu saved = *c;
    uint64_t sp = (c->sp - 0x100) & ~0xfull, out = sp + 0x40;   // a frame below the game's stack: the handle, the record
    c->sp = sp;
    int loaded = 0, r = 0;
    for (uint64_t i = 0; i < SLOTS && !r; i++) {
        memset((void *)(uintptr_t)out, 0, 8);
        if (!(rt_call(c, base + FN_RECORD, 3, captions, out, i) & 1)) break;
        loaded = 1;
        uint64_t rec, shot;
        uint32_t s;
        uint8_t state;
        memcpy(&rec, (void *)(uintptr_t)out, 8);
        if (!rec || !gread(rec + RECORD_SLOT, &s, 4) || !gread(rec + RECORD_STATE, &state, 1) ||
            !gread(rec + RECORD_SHOT, &shot, 8) || s != (uint32_t)slot || !(state & 2) || shot == ~0ull)
            continue;
        memset((void *)(uintptr_t)sp, 0, 16);   // the struct's handle
        if (!(rt_call(c, base + FN_FIND_STRUCT, 3, board, sp, (uint64_t)HASH_CAPTION_DATA) & 1)) {
            *why = "the game data has no CaptionData", r = -1;
            break;
        }
        rt_call(c, base + FN_SET_INT, 4, board, (uint64_t)slot, sp, (uint64_t)HASH_SELECTED_SAVE);
        r = 1;
    }
    *c = saved;
    if (!r && loaded) *why = "the save list has no usable record of the slot", r = -1;
    return r;
}

// At each pad read on the game's main thread (oot_warp.c oot_warp_tick), while the changed graph is served.
void oot_title_skip_tick(Cpu *c, uint64_t base) {
    if (!__atomic_load_n(&live, __ATOMIC_ACQUIRE)) return;
    uint64_t now = plat_now_ns();
    if (!opened_ns) {
        if (!title_opened(c, base)) return;
        opened_ns = now;
        if (!rt_dispatch_lookup(base + FN_RECORD) || !rt_dispatch_lookup(base + FN_FIND_STRUCT) ||
            !rt_dispatch_lookup(base + FN_SET_INT)) {
            rt_log("skip title: this game build has not the save list's functions: the game loads the save its list "
                   "last held");
            __atomic_store_n(&live, 0, __ATOMIC_RELEASE);
            return;
        }
        rt_log("skip title: the title has started: picking slot_%02d", slot);
    }
    const char *why = NULL;
    int r = pick(c, base, &why);
    if (r > 0) {
        rt_log("skip title: slot_%02d is picked: the game loads it (%.1f s after the title started)", slot,
               (double)(now - opened_ns) / 1e9);
        __atomic_store_n(&live, 0, __ATOMIC_RELEASE);
    } else if (r < 0) {
        rt_log("skip title: %s: the game loads the save its list last held", why);
        __atomic_store_n(&live, 0, __ATOMIC_RELEASE);
    } else if (now - opened_ns > PICK_WAIT_NS) {
        rt_log("skip title: the save list's records did not load within 90 s of the title's start: the game loads the "
               "save its list last held");
        __atomic_store_n(&live, 0, __ATOMIC_RELEASE);
    }
}
#endif
