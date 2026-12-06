// A box light taken again from its pool starts neutral (OoT 1.1.1, main build e0f3ccfa): the host half of the patch set
// boxlight (recomp/patches-oot-v111.txt names the site).
//
// The renderer keeps its box lights, the boxes that brighten or dim a part of a room, in a pool. The pool's acquire
// (main+0x31caa90) takes a free object, calls the object's acquire callback (vtable +0x98) and unlocks. A box light
// keeps the parameters of its previous owner across that: rotation, half-extents, the two blend vectors and the dimming
// factor. An owner placed without a parameter resource of its own then has the old owner's box at its own position: a
// ceiling dimmer's 17 x 4 x 17 half-extents and factor 0.1 on a corner light darken a 34 x 8 x 34 region of the floor,
// a dark square with a sharp edge. With the set, after the callback and with the pool's and the light's locks still
// held, the host gives a box light (vtable main+0x4b8a5f8) the constructor's 52 bytes of parameters and sets the dirty
// bit of its transform, so the game's transform update builds its matrices again; an owner with parameters loads them
// after this as before. Identity, ownership and position stay. The cause, the layout and the place are from the Longshot
// project's pull request 2666 (git.magicbean.dev/MagicBeanDev/Longshot, GPL-3.0; read for behaviour, the code is ours),
// whose main is this one. REKARINA_BOX_LIGHT_RESET=0 leaves the parameters for a run.
//
// The function is reached by a bl on the patch page after the site's own instruction (the lifted bl spills the
// registers and reloads x0-x18 and x30 after it) and changes no register.
#ifdef GAME_OOT
#include <stdint.h>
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
#define HOST_BOX_ACQUIRED (RT_PATCH_PAGE + 0xca0)   // main+0x31cab10, after add x0, x20, #0x30: the object in x20

#define BOX_CLASS (MOD_MAIN_BASE + 0x4b8a5f8)   // the box light's vtable
#define PARAMS_AT 580u                          // rotation (3 floats), half-extents (3), blend vectors (2 x 3), factor
#define PARAMS_END 632u
#define HALF_AT 592u                            // the half-extents: 1, 1, 1
#define FACTOR_AT 628u                          // the dimming factor: 1
#define DIRTY_AT 632u                           // bit 0: the transform's matrices are built again

static void box_acquired(Cpu *c) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("REKARINA_BOX_LIGHT_RESET");
        on = !(e && (e[0] == '0' || e[0] == 'n' || e[0] == 'N' || e[0] == 'f' || e[0] == 'F'));
    }
    uint64_t box = c->x[20], cls = 0;
    if (!on || box < 0x10000 || box >= RT_ADDRESS_LIMIT || (box & 7) || !plat_mem_read(box, &cls, 8) || cls != BOX_CLASS)
        return;
    uint8_t *p = (uint8_t *)(uintptr_t)box;
    const float one = 1.0f;
    memset(p + PARAMS_AT, 0, PARAMS_END - PARAMS_AT);
    for (unsigned i = 0; i < 3; i++) memcpy(p + HALF_AT + 4 * i, &one, 4);
    memcpy(p + FACTOR_AT, &one, 4);
    p[DIRTY_AT] |= 1;
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        rt_log("boxlight: box lights taken from their pool start with the constructor's parameters "
               "(REKARINA_BOX_LIGHT_RESET=0 leaves them)");
}

__attribute__((constructor)) static void oot_boxlight_register(void) { rt_register_host(HOST_BOX_ACQUIRED, box_acquired); }
#endif
#endif
