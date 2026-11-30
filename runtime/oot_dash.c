// OoT: the host halves of the patch set dash (recomp/patches-oot-v111.txt says what the game does at its two sites).
// The hero dashes while his input flags, the 64-bit word at *(hero +0x50), hold bit 4. The game's own dash is its A
// button held, and the press that begins that hold is also the button's action, a roll while the hero runs: a dash
// made by holding A for the player (runtime/input.c dash_apply, before this set) began with a roll (players' reports,
// 2026-11-21). With the set, dash_apply only says that the player's dash input wants a dash (input_dash_wanted), and
// the two functions below put bit 4 into the flags right where the hero's updates have loaded them, for the hero the
// player controls.
// No button is pressed for the game, so the game's own dash starts at once, with its speed, animation, camera and
// every rule that ends it, and the game's memory is never written.
//
// Each function is reached by a bl on the patch page at its site (the lifted bl spills the registers and reloads
// x0-x18 and x30 after it): it changes only the register its comment names; x19 is only read.
//
// REKARINA_DASH_LOG=1 logs, for every object of the hero's class, each change of the flags word as the game wrote it,
// of the dash under way (+0x2c bit 20), of the hero's state id and of whether the dash input was given: a run with
// the game's own A held and one with the dash input side by side show the roll and its absence (docs/controls.md,
// "Dash on its own input").
#include <stdint.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "layout.h"
#include "patches.h"
#endif

#if defined(GAME_OOT) && defined(RT_PATCH_PAGE)

// Upstream puts these two at +0xd70 and +0xd60, which the tracked models' hooks hold here (tracked_model_cpu_impl.h
// model_hooks_register): this tree's patch file calls them at +0xe40 and +0xe30.
#define HOST_DASH_MOVE (RT_PATCH_PAGE + 0xe40)     // main+0x4ae798, the movement update's load of the flags
#define HOST_DASH_STANCE (RT_PATCH_PAGE + 0xe30)   // main+0xc07f3c, the stance and camera update's load of them
#define DASH_INPUT 0x10u

// The object both updates run on (x19) has this vtable. An object of the class may stand for a hero the player does
// not control; the actor manager ([[main+0x4c7e0d0]], vtable main+0x4bdfe68) names the player's at +0x470 (vtable
// main+0x4b49698), which names the same actor at +0x18 as the player's hero object does.
#define HERO_CLASS (MOD_MAIN_BASE + 0x4b4dfc0)
#define ACTORS_SLOT (MOD_MAIN_BASE + 0x4c7e0d0)
#define ACTORS_CLASS (MOD_MAIN_BASE + 0x4bdfe68)
#define PLAYER_CLASS (MOD_MAIN_BASE + 0x4b49698)

// Guest reads that give 0 for an address outside the guest's range or not mapped (a stale pointer in a chain).
static uint64_t rd64(uint64_t at) {
    uint64_t v = 0;
    return at >= 0x10000 && at < RT_ADDRESS_LIMIT && !(at & 7) && plat_mem_read(at, &v, 8) ? v : 0;
}
static uint32_t rd32(uint64_t at) {
    uint32_t v = 0;
    return at >= 0x10000 && at < RT_ADDRESS_LIMIT && !(at & 3) && plat_mem_read(at, &v, 4) ? v : 0;
}

// 1: hero is the hero the player controls. Without a manager or its player object to ask (a load), the class decides.
static int player_hero(uint64_t hero) {
    if (rd64(hero) != HERO_CLASS) return 0;
    uint64_t actors = rd64(rd64(ACTORS_SLOT));
    if (rd64(actors) != ACTORS_CLASS) return 1;
    uint64_t player = rd64(actors + 0x470);
    if (rd64(player) != PLAYER_CLASS) return 1;
    return rd64(player + 0x18) == rd64(hero + 0x18);
}

// The hero's state id, as the movement update's dash start test reads it (1 the walk, which a dash starts from; an
// id of 0x11a wraps another, at +0x4c); -1 without a state.
static int32_t hero_state(uint64_t hero) {
    uint64_t s = rd64(rd64(rd64(rd64(hero + 0x18) + 0x270) + 0x188) + 0x1c0);
    if (!s) return -1;
    uint32_t id = rd32(s + 0x28);
    return (int32_t)(id == 0x11a ? rd32(s + 0x4c) : id);
}

static uint64_t given_to;   // the hero the last movement update gave the dash input, 0 for none
static int log_on = -1, said;

// DEBUG-DASHLOG: one line per change, the first two objects of the class each followed on their own, 4000 lines.
static void dash_log(uint64_t hero, int give) {
    static struct { uint64_t hero, flags; uint32_t dashing; int32_t state; int give, player; } last[2];
    static unsigned lines;
    static PlatMutex lock = PLAT_MUTEX_INIT;
    uint64_t flags = rd64(rd64(hero + 0x50));
    uint32_t dashing = rd32(hero + 0x2c) >> 20 & 1;
    int32_t state = hero_state(hero);
    int player = player_hero(hero);
    plat_mutex_lock(&lock);
    int k = last[0].hero == hero || !last[0].hero ? 0 : 1, same = last[k].hero == hero && last[k].flags == flags &&
        last[k].dashing == dashing && last[k].state == state && last[k].give == give && last[k].player == player;
    if (!same && lines < 4000) {
        last[k].hero = hero, last[k].flags = flags, last[k].dashing = dashing, last[k].state = state;
        last[k].give = give, last[k].player = player;
        lines++;
        rt_log("DASHLOG t=%.4f hero=%llx player=%d flags=%016llx dashing=%u state=%d given=%d", plat_now_ns() / 1e9,
               (unsigned long long)hero, player, (unsigned long long)flags, dashing, state, give);
    }
    plat_mutex_unlock(&lock);
}

// set dash, main+0x4ae798 after ldr x10, [x10]: x10 holds the hero's flags for the dash's start and keep tests.
// Writes x10: bit 4 ORed in while the player's dash input wants a dash and x19 is the player's hero.
static void dash_move(Cpu *c) {
    uint64_t hero = c->x[19];
    if (log_on < 0) {
        const char *e = cfg_get("REKARINA_DASH_LOG");
        log_on = e && *e == '1';
    }
    int give = 0;
    if (input_dash_wanted()) {
        give = player_hero(hero);
        if (give) {
            c->x[10] |= DASH_INPUT;
            __atomic_store_n(&given_to, hero, __ATOMIC_RELAXED);
            if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
                rt_log("input: dash: the hero's movement update takes the dash input (set dash, no button held)");
        }
    }
    if (!give && __atomic_load_n(&given_to, __ATOMIC_RELAXED) == hero) __atomic_store_n(&given_to, 0, __ATOMIC_RELAXED);
    if (log_on && rd64(hero) == HERO_CLASS) dash_log(hero, give);
}

// set dash, main+0xc07f3c after ldrb w8, [x8]: w8 holds the low byte of the same flags for the hero's stance and
// camera. Writes x8: bit 4 ORed in while the last movement update of this hero (x19) was given it.
static void dash_stance(Cpu *c) {
    uint64_t hero = c->x[19];
    if (hero && __atomic_load_n(&given_to, __ATOMIC_RELAXED) == hero) c->x[8] |= DASH_INPUT;
}

__attribute__((constructor)) static void oot_dash_register(void) {
    rt_register_host(HOST_DASH_MOVE, dash_move);
    rt_register_host(HOST_DASH_STANCE, dash_stance);
}

#endif
