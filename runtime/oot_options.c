// OoT: the host halves of three patch sets that give the player options the game lacks or loses
// (recomp/patches-oot-v111.txt says what the game does at each site):
// - textspeed: the dialogue's letters at 2x, 4x or a page at once (REKARINA_TEXT_SPEED, the Game tab's Text speed);
// - camspeed: the right stick's camera speed times a factor (REKARINA_STICK_SENS, the Controls tab's Stick camera speed,
//   the row TotK has for its camera pack);
// - voiceopt: the game's own Voice language option applied again after a restart.
// The first two sets are off in the patch file and switched here while their row is not the game's own value
// (oot_options_live, on a settings change, as resolution.c res_fov_live does for the field of view), so with the rows
// at their defaults the game runs its own code at those sites.
//
// Each function is reached by a bl on the patch page at its site (the lifted bl spills the registers and reloads
// x0-x18 and x30 after it): it changes only the register its comment names.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "layout.h"
#include "patches.h"
#endif

#if defined(GAME_OOT) && defined(RT_PATCH_PAGE)

#define HOST_TEXT_SPEED (RT_PATCH_PAGE + 0xd40)    // main+0xafe1b4, the letters' block of a text pane's step
#define HOST_CAMERA_SPEED (RT_PATCH_PAGE + 0xd50)  // the four loads of the stick camera's turn speeds
#define HOST_VOICE_OPTION (RT_PATCH_PAGE + 0xdb0)  // main+0xa7ca98, the voice resource's "was the option written?"

static float bits_float(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t float_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

// The factors the sites multiply by, as float bits (read by the game's threads; written by oot_options_live).
static volatile uint32_t text_k = 0x3f800000u, camera_k = 0x3f800000u;

// ---- set textspeed

// main+0xafe1b4 after ldrh w9, [x19, #0x6e]: s0 holds the time the pane's letters and pauses move by. Writes s0.
static void text_speed(Cpu *c) {
    float t = bits_float((uint32_t)c->v[0]) * bits_float(__atomic_load_n(&text_k, __ATOMIC_RELAXED));
    c->v[0] = float_bits(t);   // a scalar write clears the rest, as on the guest
}

// ---- set camspeed

// After ldr s0, [x0] at each of the four sites: s0 holds a turn speed of the stick camera. Writes s0.
static void camera_speed(Cpu *c) {
    float s = bits_float((uint32_t)c->v[0]) * bits_float(__atomic_load_n(&camera_k, __ATOMIC_RELAXED));
    c->v[0] = float_bits(s);
}

// The factor in effect, 1 while the set is off: the mouse camera's stick emulation divides by it (camera_speed.c
// cam_speed_applied), so the mouse keeps its own speed.
static volatile int32_t camera_on;
float oot_camera_speed(void) {
    return __atomic_load_n(&camera_on, __ATOMIC_RELAXED) ? bits_float(__atomic_load_n(&camera_k, __ATOMIC_RELAXED)) : 1.0f;
}

// ---- set voiceopt

// Guest reads that give 0 for an address outside the guest's range or not mapped (a stale pointer in a chain).
static uint64_t rd64(uint64_t at) {
    uint64_t v = 0;
    return at >= 0x10000 && at < RT_ADDRESS_LIMIT && !(at & 7) && plat_mem_read(at, &v, 8) ? v : 0;
}
static uint32_t rd32(uint64_t at) {
    uint32_t v = 0;
    return at >= 0x10000 && at < RT_ADDRESS_LIMIT && !(at & 3) && plat_mem_read(at, &v, 4) ? v : 0;
}

// GameDataMgr's enum values, as the voice resource's update reads its option (main+0xa7cd30): +0x260 a table of
// {u32 hash, u32 entry} of +0x26c slots, found by hash modulo the slots and walked on, a hash of 0 ending the walk;
// +0x258 the entries of 0x38 bytes (+0x250 of them; an index past them reads the first), the value's hash at +0x1c.
#define VOICE_OPTION 0xa2dcdc9du   // OptionData.VoiceLanguage, as the game's code names it by hash
#define MGR_ENUM_COUNT 0x250
#define MGR_ENUM_ENTRIES 0x258
#define MGR_ENUM_TABLE 0x260
#define MGR_ENUM_SLOTS 0x26c
#define ENUM_ENTRY 0x38
#define ENUM_VALUE 0x1c

// The option's value (its choice's hash) into *value; 0 when the manager has no such option.
static int voice_value(uint64_t mgr, uint32_t *value) {
    uint64_t table = mgr ? rd64(mgr + MGR_ENUM_TABLE) : 0;
    uint32_t slots = table ? rd32(mgr + MGR_ENUM_SLOTS) : 0;
    if (!slots) return 0;
    for (uint32_t k = 0, at = VOICE_OPTION % slots; k < slots; k++, at = at + 1 < slots ? at + 1 : 0) {
        uint32_t h = rd32(table + 8ull * at);
        if (!h) return 0;
        if (h != VOICE_OPTION) continue;
        uint32_t entry = rd32(table + 8ull * at + 4);
        if (entry >= rd32(mgr + MGR_ENUM_COUNT)) entry = 0;
        uint64_t entries = rd64(mgr + MGR_ENUM_ENTRIES);
        if (!entries) return 0;
        *value = rd32(entries + (uint64_t)ENUM_ENTRY * entry + ENUM_VALUE);
        return 1;
    }
    return 0;
}

void f_7000a7d1c0(Cpu *c);   // lifted: whether GameDataMgr (x0) wrote the value of hash w1 since its last pass (bit 0 of w0)

// main+0xa7ca98 in place of bl main+0xa7d1c0: the game's answer, and yes when the Voice language option's value is not
// the one of the update before (the saved options were read into it without a write), and yes at the first question.
// Writes x0 (and what the game's function writes).
static void voice_option(Cpu *c) {
    static uint32_t seen;
    static int known, told;
    uint64_t mgr = c->x[0];
    int ours = (uint32_t)c->x[1] == VOICE_OPTION;
    f_7000a7d1c0(c);
    uint32_t value;
    if (!ours) return;
    if (!voice_value(mgr, &value)) {
        if (!known && !told++) rt_log("voice: the voice resource asks for its option, which the manager does not hold yet");
        return;
    }
    // The first question, too, is answered yes: the saved options may already stand in the option by then (here the
    // start is quicker than the console's), and the game then applies them, or the default once more.
    if ((!known || value != seen) && !(c->x[0] & 1)) {
        c->x[0] |= 1;
        if (told++ < 8)
            rt_log("voice: the game's Voice language option %s (%#x%s): applied (set voiceopt)",
                   known ? "changed without a write" : "is applied at the voice resource's first question", value,
                   known ? ", the saved options were read" : "");
    }
    seen = value, known = 1;
}

// ---- the rows

// REKARINA_TEXT_SPEED: normal (the game's), 2, 4 or instant (a page at once: one frame per pause).
static float text_factor(const char *v) {
    if (!strcmp(v, "2")) return 2.0f;
    if (!strcmp(v, "4")) return 4.0f;
    if (!strcmp(v, "instant")) return 1000.0f;
    return 1.0f;
}

// On a settings change (gfx_present.c window_settings_live), the first time at the first present: the factors to the
// sites, each set on only while its row is not the game's own.
void oot_options_live(void) {
    static int text_set = -2, cam_set = -2;
    static float text_shown = 1.0f, cam_shown = 1.0f;
    if (text_set == -2) text_set = rt_patch_set("textspeed"), cam_set = rt_patch_set("camspeed");
    float t = text_factor(cfg_value("REKARINA_TEXT_SPEED"));
    if (t != text_shown && text_set >= 0) {
        text_shown = t;
        __atomic_store_n(&text_k, float_bits(t), __ATOMIC_RELAXED);   // before the switch: a site that sees it on reads t
        rt_patch_switch(text_set, t != 1.0f);
        rt_log("options: text speed %s (set textspeed %s)", cfg_value("REKARINA_TEXT_SPEED"), t != 1.0f ? "on" : "off");
    }
    double k = cfg_double("REKARINA_STICK_SENS");
    float kf = k >= 0.1 && k <= 3 ? (float)k : 1.0f;
    if (kf != cam_shown && cam_set >= 0) {
        cam_shown = kf;
        __atomic_store_n(&camera_k, float_bits(kf), __ATOMIC_RELAXED);
        rt_patch_switch(cam_set, kf != 1.0f);
        __atomic_store_n(&camera_on, kf != 1.0f, __ATOMIC_RELAXED);
        rt_log("options: the right stick's camera speed %.2f times the game's (set camspeed %s)", kf, kf != 1.0f ? "on" : "off");
    }
}

__attribute__((constructor)) static void oot_options_register(void) {
    rt_register_host(HOST_TEXT_SPEED, text_speed);
    rt_register_host(HOST_CAMERA_SPEED, camera_speed);
    rt_register_host(HOST_VOICE_OPTION, voice_option);
}

#else

void oot_options_live(void) {}
float oot_camera_speed(void) { return 1.0f; }

#endif
