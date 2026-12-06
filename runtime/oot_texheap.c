// The texture heap's compaction (OoT 1.1.1, main build e0f3ccfa): the host half of the patch set texcompact
// (recomp/patches-oot-v111.txt names the site).
//
// The game keeps its textures' storage in one heap. Its texture data manager's per-frame step (main+0x777240) asks the
// heap's compaction thread for a round whenever none is running and the manager's flag bit 1 (+0x3c0, set once at its
// setup) is set; every texture a round moves is finalized and made again at its new address. On the console that is a
// copy. Here each texture made again is a new one to the renderer: its storage looked up, an image made and the moved
// bytes uploaded. In the Market the heap sits at the game's own 5 % free line, so a round came every few frames and each
// moved tens of textures in one frame: the long frames there, even standing still.
//
// With the set the manager may ask for a round only when the last one it asked for began REKARINA_TEX_COMPACT_MS ago
// (1000 by default): the heap is still compacted, less often, and a round itself is the game's, untouched. 0 asks at
// every frame as the game does; a negative value never asks. That the game asked at every frame, and that those rounds
// were the Market's long frames, is from the Longshot project's pull request 1478 (GPL-3.0; read for behaviour, this
// code is ours), whose main is this one.
#include <stdint.h>
#include <stdlib.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "layout.h"
#include "patches.h"
#endif

#if defined(GAME_OOT) && defined(RT_PATCH_PAGE)

#define HOST_TEX_COMPACT (RT_PATCH_PAGE + 0xcb0)   // main+0x777274, after the load of the manager's flags into w8

static int64_t gap_ns = -2;      // -2 unread; -1 never; 0 at every frame; else the least time between two rounds
static int64_t last_ns;          // when the last round was let ask
static int asked;                // a round was let ask (last_ns holds a time)
static long long frames, rounds; // the log's counts
static PlatMutex lock = PLAT_MUTEX_INIT;

static int64_t read_gap(void) {
    const char *e = cfg_env("REKARINA_TEX_COMPACT_MS");
    long ms = 1000;
    if (e && *e) {
        char *end;
        long v = strtol(e, &end, 10);
        if (end != e && !*end) ms = v;
        else rt_log("tex heap: REKARINA_TEX_COMPACT_MS=%s is not a number of milliseconds: 1000", e);
    }
    if (ms < 0) rt_log("tex heap: the game's texture heap is never compacted (REKARINA_TEX_COMPACT_MS=%ld)", ms);
    else if (ms > 0) rt_log("tex heap: the game's texture heap is compacted at most every %ld ms", ms);
    return ms < 0 ? -1 : (int64_t)ms * 1000000;
}

// w8 holds the manager's flags; the game's next instruction (tbz w8, #1) skips the ask when bit 1 is clear, and w8 is
// loaded again before its next read (main+0x777288). The host clears bit 1 when a round is not due.
static void tex_compact(Cpu *c) {
    if (!(c->x[8] & 2)) return;
    plat_mutex_lock(&lock);
    if (gap_ns == -2) gap_ns = read_gap();
    int due;
    if (gap_ns == 0) due = 1;
    else if (gap_ns < 0) due = 0;
    else {
        int64_t now = (int64_t)plat_now_ns();
        due = !asked || now - last_ns >= gap_ns;
        if (due) last_ns = now, asked = 1;
    }
    frames++;
    rounds += due;
    long long f = frames, r = rounds;
    plat_mutex_unlock(&lock);
    if (!due) c->x[8] &= ~(uint64_t)2;
    if (gap_ns != 0 && f % 36000 == 0)
        rt_log("tex heap: %lld compaction rounds let ask in %lld frames without one running", r, f);
}

__attribute__((constructor)) static void oot_texheap_register(void) {
    rt_register_host(HOST_TEX_COMPACT, tex_compact);
}

#endif
