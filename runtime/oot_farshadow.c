// The far shadow map of the towns (OoT 1.1.1, main build e0f3ccfa): the host halves of the patch set farshadow
// (recomp/patches-oot-v111.txt names the sites and says what the game does at each).
//
// The renderer's local depth shadow object (renderer +0xba8, vtable main+0x4b8a3e8) draws the shadows of buildings,
// terrain and trunks in the towns from two static depth maps. It makes them when a map's renderer is set up, draws the
// scene's static depth into both at the map's arrival and reads them for as long as the map is on screen: a fine map of
// 12288 x 12288 D16 (288 MiB) and a coarse one of 4096 x 4096 (32 MiB). On a card of 4 GB one map is already past the
// video memory budget, and the fine map's 288 MiB was the request at which three rc.3 runs ended and an rc.4 run lost
// its device (docs/oot-notes.md, "the far shadow map's size").
//
// REKARINA_FAR_SHADOW (read at each map's setup, so a change applies from the next map on): auto (the default) 6144 on
// a card with under 7 GiB of its own video memory (cards of 4 and 6 GB) and on an integrated GPU, the game's 12288 on
// the others; game; 6144 (72 MiB, a quarter); 4096 (32 MiB). The size goes in where the game picks it (far_size), so
// the map's texture, its memory, the render target's size and the viewport the bake draws with follow from the game's
// own code. The readers' filter radius is the object's radius in texels times 1 / 12288, a constant: far_texel_frame and
// far_texel_pass put 1 / the map's size in its place for an object whose fine map this set made smaller, so the radius
// stays the same number of texels, as the game would draw it at that size: the far shadows are a little softer. The
// coarse map keeps its size. Nothing is written to the game's memory.
//
// Each function is reached by a bl on the patch page at its site (the lifted bl spills the registers and reloads x0-x18
// and x30 after it) and changes only the register its comment names.
#ifdef GAME_OOT
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "layout.h"
#include "patches.h"
#endif

#if defined(RT_PATCH_PAGE)
#define HOST_FAR_SIZE (RT_PATCH_PAGE + 0xdc0)          // main+0xc30c2c: the fine map's description, w3 and w4
#define HOST_FAR_TEXEL_FRAME (RT_PATCH_PAGE + 0xdd0)   // main+0x478530: s1 = 1 / 12288, the object in x8
#define HOST_FAR_TEXEL_PASS (RT_PATCH_PAGE + 0xde0)    // main+0x31c5ba4: s0 = 1 / 12288, the object in x21

#define GAME_SIZE 12288u
#define FAR_CLASS (MOD_MAIN_BASE + 0x4b8a3e8)   // the local depth shadow object's vtable
#define FINE_SIZE_AT 0x4f0u                     // the fine map's render target (object +8) keeps its size at its +0x4e8
#define INV_GAME 0x38aaaaabu                    // 1 / 12288 as the game's constant (main+0x3e40944) holds it

double vk_mem_card_gib(void);   // vk_memory.c: the card's own video memory, 0 on an integrated GPU, -1 before the device

static uint64_t g64(uint64_t a) {
    uint64_t v = 0;
    return a >= 0x10000 && a < RT_ADDRESS_LIMIT && !(a & 7) && plat_mem_read(a, &v, 8) ? v : 0;
}
static uint32_t g32(uint64_t a) {
    uint32_t v = 0;
    return a >= 0x10000 && a < RT_ADDRESS_LIMIT && !(a & 3) && plat_mem_read(a, &v, 4) ? v : 0;
}

// A size this set gives the fine map; the game's is GAME_SIZE.
static int ours(uint32_t n) { return n == 6144 || n == 4096; }

// The fine map's size REKARINA_FAR_SHADOW asks for now, 0 for the game's. One log line whenever the choice changes.
static PlatMutex pick_lock = PLAT_MUTEX_INIT;
static uint32_t picked = ~0u;   // the last choice logged (~0u: none yet)

static uint32_t far_pick(void) {
    const char *e = cfg_value("REKARINA_FAR_SHADOW");
    uint32_t n = 0;
    double gib = -1;
    char why[96] = "";
    if (!strcmp(e, "auto")) {
        gib = vk_mem_card_gib();
        if (gib < 0) return 0;   // no device yet: the game's, decided again at the next map's setup
        n = gib < 7.0 ? 6144 : 0;
        snprintf(why, sizeof why, " (automatic: %.1f GiB of video memory%s)", gib, gib == 0 ? ", or an integrated GPU" : "");
    } else if (strcmp(e, "game")) {
        n = (uint32_t)atoi(e);
        if (!ours(n)) {
            snprintf(why, sizeof why, " (REKARINA_FAR_SHADOW=%.40s is not auto, game, 6144 or 4096)", e);
            n = 0;
        }
    }
    plat_mutex_lock(&pick_lock);
    if (picked != n) {
        picked = n;
        uint32_t eff = n ? n : GAME_SIZE;
        rt_log("farshadow: the far shadow map at %u texels a side, %u MiB%s%s", eff,
               (unsigned)((uint64_t)eff * eff * 2 >> 20), n ? "" : " (the game's)", why);
    }
    plat_mutex_unlock(&pick_lock);
    return n;
}

// set farshadow, main+0xc30c2c after mov w4, #0x3000: w3 and w4 hold the fine map's width and height for the texture
// description main+0x9c9140 fills, x20 the object. Writes x3 and x4: the chosen size, for the local depth shadow
// object only and only while both hold the game's 12288.
static void far_size(Cpu *c) {
    if ((uint32_t)c->x[3] != GAME_SIZE || (uint32_t)c->x[4] != GAME_SIZE) return;
    if (g64(c->x[20]) != FAR_CLASS) return;
    uint32_t n = far_pick();
    if (n) c->x[3] = n, c->x[4] = n;
}

// The object's fine map size when this set made it smaller, else 0 (the game's map, the object without static maps,
// whose target keeps its constructor's 256, or not the object at all).
static uint32_t made_smaller(uint64_t obj) {
    if (g64(obj) != FAR_CLASS) return 0;
    uint32_t n = g32(obj + FINE_SIZE_AT);
    return ours(n) ? n : 0;
}

// Replaces the game's 1 / 12288 just loaded into s<v> with 1 / the fine map's size (a scalar write clears the rest of
// the register, as the load does). site: 0 the frame setup, 1 the fine map's pass, for the first use's log line.
static void texel(Cpu *c, int v, uint64_t obj, int site) {
    static const char *const where[2] = {"the renderer's frame setup, main+0x478530", "the fine map's pass, main+0x31c5ba4"};
    static int said[2];
    uint32_t n = made_smaller(obj);
    if (!n || (uint32_t)c->v[v] != INV_GAME) return;
    float f = 1.0f / (float)n;
    uint32_t b;
    memcpy(&b, &f, 4);
    c->v[v] = b;
    if (!__atomic_exchange_n(&said[site], 1, __ATOMIC_RELAXED))
        rt_log("farshadow: the readers' filter radius follows the %u map (%s)", n, where[site]);
}

// set farshadow, main+0x478530 after ldr s1, [x9, #0x944] (the renderer's frame setup, x8 the object it loaded from
// renderer +0xba8 for the store before): writes s1.
static void far_texel_frame(Cpu *c) { texel(c, 1, c->x[8], 0); }

// set farshadow, main+0x31c5ba4 after ldr s0, [x8, #0x944] (the pass that binds the fine map, x21 the object): writes s0.
static void far_texel_pass(Cpu *c) { texel(c, 0, c->x[21], 1); }

__attribute__((constructor)) static void oot_farshadow_register(void) {
    rt_register_host(HOST_FAR_SIZE, far_size);
    rt_register_host(HOST_FAR_TEXEL_FRAME, far_texel_frame);
    rt_register_host(HOST_FAR_TEXEL_PASS, far_texel_pass);
}
#endif
#endif
