// OoT: the host halves of three patch sets that give the player options the game lacks or loses
// (recomp/patches-oot-v111.txt says what the game does at each site):
// - textspeed: the dialogue's letters at 2x, 4x or a page at once (REKARINA_TEXT_SPEED, the Game tab's Text speed), and
//   the same site draws the text larger (REKARINA_TEXT_SIZE, Text size);
// - camspeed: the right stick's camera speed times a factor (REKARINA_STICK_SENS, the Controls tab's Stick camera speed,
//   the row TotK has for its camera pack);
// - voiceopt: the game's own Voice language option applied again after a restart;
// - camcenter: the follow camera no longer turns by itself toward where the hero walks (REKARINA_NO_CAMERA_CENTERING,
//   the Controls tab's Disable camera centering): no host half, switched with the row;
// - damage: the hero takes no, half, twice or four times the game's damage (REKARINA_DAMAGE_TAKEN, the Game tab's Damage
//   taken);
// - cinematic: story cutscenes skipped through the game's own skip (REKARINA_SKIP_CINEMATICS, the Game tab's Skip
//   cutscenes);
// - notekeys: while the instrument waits for notes, the keys of REKARINA_NOTE_KEYS play them and those of
//   REKARINA_NOTE_BENDS bend them (input.c note_layer asks oot_note_wait).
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
#define HOST_TEXT_OPENED (RT_PATCH_PAGE + 0xc40)   // main+0xa6c4b4, a dialog screen's text lookup found its text
#define HOST_CAMERA_SPEED (RT_PATCH_PAGE + 0xd50)  // the four loads of the stick camera's turn speeds
#define HOST_VOICE_OPTION (RT_PATCH_PAGE + 0xdb0)  // main+0xa7ca98, the voice resource's "was the option written?"
#define HOST_DAMAGE (RT_PATCH_PAGE + 0xcd0)        // main+0x49dcf4, before the damage's compare-and-swap of a life
#define HOST_CINEMATIC (RT_PATCH_PAGE + 0xcc0)     // main+0x3b4bf5c, before the event manager's skip test of a node
#define HOST_NOTE_WAIT (RT_PATCH_PAGE + 0xc30)     // main+0x2889298, the note-wait action's tick has loaded its flags

uint64_t oot_hero_actor(void);     // oot_warp.c
const char *prep_map_now(void);    // prep.c: "-" before the first map

static float bits_float(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t float_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

// The factors the sites multiply by, as float bits (read by the game's threads; written by oot_options_live).
static volatile uint32_t text_k = 0x3f800000u, camera_k = 0x3f800000u, size_k = 0x3f800000u;

static uint64_t rd64(uint64_t at);

// ---- set textspeed

// Text size, at the same site: the pane's letter animation (x19) points to the pane's wrapper (+0x28), which holds the
// pane (+0x08) and the scale its text is drawn at (+0x28 and +0x38, floats, the game's own set when the pane is set
// up). With letters to show (w9 not 0) both become the game's value times the size. The game's values are kept apart
// from the ones written here (a value read back that is the one written last is still the game's), so a pane the game
// sets up again takes its new value, and the game's come back when the row returns to 100 % (text_size_restore).
// Which fields and where was found by the Longshot project (game/mods/text, rules.toml, GPL-3.0; read for behaviour),
// whose main is this one.
#define ANIM_WRAPPER 0x28u
#define WRAP_PANE 0x08u
#define WRAP_SCALE_A 0x28u
#define WRAP_SCALE_B 0x38u
#define SIZE_SLOTS 16
static PlatMutex size_lock = PLAT_MUTEX_INIT;
static struct {
    uint64_t wrap, used;   // the wrapper (0: a free slot); the step it was last seen at
    float game[2], put[2];
} SZ[SIZE_SLOTS];
static uint64_t size_steps;

static int scale_ok(float v) { return v > 0.01f && v < 100.0f; }

// The game's values back into a wrapper that still holds ours. Caller holds size_lock.
static void size_give_back(int i) {
    static const uint32_t at[2] = {WRAP_SCALE_A, WRAP_SCALE_B};
    for (int j = 0; j < 2; j++) {
        float cur;
        if (plat_mem_read(SZ[i].wrap + at[j], &cur, 4) && cur == SZ[i].put[j])
            memcpy((void *)(uintptr_t)(SZ[i].wrap + at[j]), &SZ[i].game[j], 4);
    }
    SZ[i].wrap = 0;
}

static void text_size(uint64_t anim) {
    float k = bits_float(__atomic_load_n(&size_k, __ATOMIC_RELAXED));
    uint64_t wrap = rd64(anim + ANIM_WRAPPER);
    if (!wrap || !rd64(wrap + WRAP_PANE)) return;
    float cur[2];
    if (!plat_mem_read(wrap + WRAP_SCALE_A, &cur[0], 4) || !plat_mem_read(wrap + WRAP_SCALE_B, &cur[1], 4)) return;
    plat_mutex_lock(&size_lock);
    int i = 0, old = 0;
    for (; i < SIZE_SLOTS && SZ[i].wrap != wrap; i++)
        if (SZ[i].used < SZ[old].used) old = i;
    if (i == SIZE_SLOTS) {   // a wrapper not seen yet: a free slot, else the one seen longest ago given back
        if (k == 1.0f) { plat_mutex_unlock(&size_lock); return; }
        for (i = 0; i < SIZE_SLOTS && SZ[i].wrap; i++) {}
        if (i == SIZE_SLOTS) size_give_back(i = old);
        SZ[i].wrap = wrap, SZ[i].game[0] = cur[0], SZ[i].game[1] = cur[1], SZ[i].put[0] = SZ[i].put[1] = -1.0f;
    }
    SZ[i].used = ++size_steps;
    for (int j = 0; j < 2; j++)
        if (cur[j] != SZ[i].put[j]) SZ[i].game[j] = cur[j];   // the game's, new
    if (k == 1.0f || !scale_ok(SZ[i].game[0]) || !scale_ok(SZ[i].game[1])) {
        size_give_back(i);
    } else {
        static const uint32_t at[2] = {WRAP_SCALE_A, WRAP_SCALE_B};
        for (int j = 0; j < 2; j++) {
            float v = SZ[i].game[j] * k;
            if (cur[j] != v) memcpy((void *)(uintptr_t)(wrap + at[j]), &v, 4);
            SZ[i].put[j] = v;
        }
    }
    plat_mutex_unlock(&size_lock);
}

// The row back at 100 %: every wrapper that still holds a scale written here gets the game's (oot_options_live).
static void text_size_restore(void) {
    plat_mutex_lock(&size_lock);
    for (int i = 0; i < SIZE_SLOTS; i++)
        if (SZ[i].wrap) size_give_back(i);
    plat_mutex_unlock(&size_lock);
}

// main+0xafe1b4 after ldrh w9, [x19, #0x6e]: s0 holds the time the pane's letters and pauses move by, w9 the pane's
// letter count. Writes s0, and the pane's text scale (above).
static volatile int32_t text_aloud;   // the last text opened is a full-screen one read aloud (text_opened)
static void text_speed(Cpu *c) {
    float t = bits_float((uint32_t)c->v[0]);
    if (!__atomic_load_n(&text_aloud, __ATOMIC_RELAXED)) t *= bits_float(__atomic_load_n(&text_k, __ATOMIC_RELAXED));
    c->v[0] = float_bits(t);   // a scalar write clears the rest, as on the guest
    if ((uint16_t)c->x[9]) text_size(c->x[19]);
}

// At the end of five temples the game shows a character's last words alone on a white screen, read aloud, and closes
// that screen a fixed while after its last letter; faster letters brought the close forward and cut the voice off (at a
// page at once, after about 3 s of about 9.5). Those texts keep the game's pace: their message files are the five
// "EventFlowMsg/Dm_Awake_<name>_Get" (kept here in rot13, as the repository names no game content). Every other text,
// the award box just before included, keeps the chosen speed. The finding, the files and the lookup site are the
// Longshot project's (game-core narration.rs and sites.toml text.opened, read for what the game does).
// main+0xa6c4b4, on the found path after the dialog screen's text lookup (main+0xa6b060 answered 0): x20 points at the
// message file's name pointer. Reads only.
static const char aloud_file[] = "RiragSybjZft/Qz_Njnxr_", aloud_end[] = "_Trg";
static int rot13_eq(const char *s, const char *r, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = r[i];
        if ((c >= 'a' && c <= 'z')) c = (char)('a' + (c - 'a' + 13) % 26);
        else if (c >= 'A' && c <= 'Z') c = (char)('A' + (c - 'A' + 13) % 26);
        if (s[i] != c) return 0;
    }
    return 1;
}
static void text_opened(Cpu *c) {
    uint64_t at = 0;
    char name[64];
    size_t n = 0;
    if (c->x[20] >= 0x10000 && c->x[20] < RT_ADDRESS_LIMIT && !(c->x[20] & 7) && plat_mem_read(c->x[20], &at, 8) &&
        at >= 0x10000 && at < RT_ADDRESS_LIMIT)
        while (n < sizeof name - 1) {   // a page at a time: a name that ends just before an unmapped page is read too
            size_t k = 0x1000 - ((at + n) & 0xfff);
            if (k > sizeof name - 1 - n) k = sizeof name - 1 - n;
            if (!plat_mem_read(at + n, name + n, (unsigned)k)) break;
            void *z = memchr(name + n, 0, k);
            n = z ? (size_t)((char *)z - name) : n + k;
            if (z) break;
        }
    name[n] = 0;
    size_t p = sizeof aloud_file - 1, e = sizeof aloud_end - 1;
    int aloud = n > p + e && rot13_eq(name, aloud_file, p) && rot13_eq(name + n - e, aloud_end, e);
    __atomic_store_n(&text_aloud, aloud, __ATOMIC_RELAXED);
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

// ---- set damage

static volatile int32_t damage_pct = 100;   // REKARINA_DAMAGE_TAKEN (oot_options_live)

// The player's record: the vtable at +0 (other actors share it) and its resource record at +16, whose name at +88 is
// "Player" and nothing more; its life record's pointer at +0x1c10, the life field 8 bytes into it. Where they are is
// from the Longshot project (game/crates/game-core/src/layout/session.rs, heart_protection.rs; read for behaviour).
#define PLAYER_VTABLE 0x4b4c460ull   // main+
#define PLAYER_RESOURCE 16
#define RESOURCE_NAME 88
#define ACTOR_LIFE 0x1c10
#define LIFE_VALUE_AT 8
static int damage_read(uint64_t at, void *v, unsigned n) {
    return at >= 0x10000 && at < RT_ADDRESS_LIMIT && !(at & (n - 1)) && plat_mem_read(at, v, n);
}
static int is_player(uint64_t actor, uint64_t field) {
    const RtLoaded *m = ldr_module(0);
    uint64_t vt = 0, res = 0, life = 0;
    char name[8];
    if (!m || !damage_read(actor, &vt, 8) || vt != m->base + PLAYER_VTABLE) return 0;
    if (!damage_read(actor + ACTOR_LIFE, &life, 8) || !life || field != life + LIFE_VALUE_AT) return 0;
    if (!damage_read(actor + PLAYER_RESOURCE, &res, 8) || !damage_read(res + RESOURCE_NAME, name, 8)) return 0;
    return !memcmp(name, "Player", 7);
}

// main+0x49dcf4 after mov w11, w10: the life loaded in w10, the hit in w9, the new life in w12, the actor in x19. For
// the hero's damage, the new life is the life less the hit scaled (half rounds up, so the least hit still hurts; at 0
// the life stays, while the hit still throws the hero back), never below 0. Writes w12.
static void damage_taken(Cpu *c) {
    int32_t pct = __atomic_load_n(&damage_pct, __ATOMIC_RELAXED), hit = (int32_t)(uint32_t)c->x[9];
    int32_t life = (int32_t)(uint32_t)c->x[10];
    if (pct == 100 || hit <= 0 || life <= 0) return;
    // the hero's own life: x19 the player's record, x13 its life field
    if (!is_player(c->x[19], c->x[13])) return;
    int64_t scaled = pct == 50 ? (hit + 1) / 2 : (int64_t)hit * pct / 100;
    int64_t next = life - scaled;
    static volatile int32_t said;   // the first hits logged: a log shows the row at work
    if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 3)
        rt_log("options: the hero hit for %d at life %d: life %lld (the game's %d)", (int)hit, (int)life,
               (long long)(next < 0 ? 0 : next), (int)(uint32_t)c->x[12]);
    c->x[12] = (uint32_t)(next < 0 ? 0 : next);
}

// ---- set cinematic

#define CINE_GRACE_NS 750000000ll   // an event plays this long before it is skipped: the fade into it ends first
int oot_note_wait(int *kind);   // below, set notekeys

// main+0x3b4bf5c, after the load of w8 and before tbnz w8, #2: the event's player in x23, its node's flags in w8. For a story cutscene seen for
// CINE_GRACE_NS (the same player and name), with the hero there (none on the title, whose demos play), sets bit 2 of
// w8: the game's own skip. Writes w8.
static void skip_cinematics(Cpu *c) {
    static PlatMutex lock = PLAT_MUTEX_INIT;
    static uint64_t seen_player, seen_hash, logged_hash;
    static int64_t seen_ns;
    uint64_t player = c->x[23], at = 0;
    if (!player || !damage_read(player + 8, &at, 8) || !at) return;
    char name[65];
    size_t n = 64, room = 4096 - (size_t)(at & 4095);
    if (n > room) n = room;   // a read stops at the page's end, where the next page may be unmapped
    if (at < 0x10000 || at >= RT_ADDRESS_LIMIT || !plat_mem_read(at, name, n)) return;
    name[n] = 0;
    name[strnlen(name, n)] = 0;
    // Story cutscenes only. The game's Dm_SY_ events are its own systems run as events: the map changes
    // (Dm_SY_BancChange*), the instrument and its songs (Dm_SY_Ocarina*), chests (Dm_SY_Treasurebox*), item, shop and
    // bottle hand-overs (Dm_SY_Get*, Dm_SY_ShopGet, Dm_SY_*Bottle*, Dm_SY_DrinkPoe), all 24 of them in the dump;
    // skipped 0.75 s in, the instrument closed before a note could be played and chests did not open (a tester, rc.31).
    // A song being taught (Dm_MelodyGet_*) asks the hero to play it back inside the event, so it plays too, as does any
    // event while the instrument waits for notes.
    if (strncmp(name, "Dm_", 3) || !strncmp(name, "Dm_SY_", 6) || !strncmp(name, "Dm_MelodyGet_", 13)) return;
    if (oot_note_wait(NULL)) return;
    if (!oot_hero_actor() || !strcmp(prep_map_now(), "-")) return;
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *s = name; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    int64_t now = (int64_t)plat_now_ns();
    int skip = 0, say = 0;
    plat_mutex_lock(&lock);
    if (player != seen_player || h != seen_hash) seen_player = player, seen_hash = h, seen_ns = now;
    if (now - seen_ns >= CINE_GRACE_NS) {
        skip = 1;
        if (h != logged_hash) logged_hash = h, say = 1;
    }
    plat_mutex_unlock(&lock);
    if (!skip) return;
    c->x[8] |= 4;
    if (say) rt_log("options: cutscene %s skipped", name);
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

// ---- set notekeys

// The note-wait action's tick (x0 the action, w8 its flags byte): a running tick (bit 1) of a note kind (the patch
// file lists them; 13, a dialogue's, keeps the game's buttons) stamps the time. Changes no register.
static volatile uint64_t note_ns;
static volatile uint32_t note_kind_now;
static int note_dbg = -1;   // DEBUG-NOTEWAIT: REKARINA_NOTE_WAIT_LOG=1 logs each change of the tick's flags and kind, and
                            // of what oot_note_wait answers, with the time
static void note_wait(Cpu *c) {
    if (note_dbg < 0) {   // a debug switch without a row in the settings table: cfg_get, not cfg_bool
        const char *e = cfg_get("REKARINA_NOTE_WAIT_LOG");
        note_dbg = e && *e && strcmp(e, "0") != 0;
    }
    if (note_dbg) {
        static uint32_t last = ~0u;
        static uint64_t n;
        uint32_t now = (uint32_t)(c->x[8] & 0xff) | rd32(c->x[0] + 0x20) << 8;
        n++;
        if (now != last)
            rt_log("NOTEWAIT tick %llu at %.3f s: flags %#x kind %u (action %#llx)", (unsigned long long)n,
                   plat_now_ns() / 1e9, now & 0xff, now >> 8, (unsigned long long)c->x[0]),
                last = now;
    }
    if (!(c->x[8] & 2)) return;
    uint32_t kind = rd32(c->x[0] + 0x20);
    if (kind != 1 && kind != 2 && kind != 3 && kind != 7 && kind != 10 && kind != 11) return;
    static int said;
    if (!said) said = 1, rt_log("options: the instrument waits for notes (kind %u): the note keys play them while it does", kind);
    __atomic_store_n(&note_kind_now, kind, __ATOMIC_RELAXED);
    __atomic_store_n(&note_ns, plat_now_ns(), __ATOMIC_RELEASE);
}

// 1 while the instrument waits for notes (a running tick within 250 ms; the tick runs every frame); *kind its kind.
int oot_note_wait(int *kind) {
    uint64_t t = __atomic_load_n(&note_ns, __ATOMIC_ACQUIRE);
    if (kind) *kind = (int)__atomic_load_n(&note_kind_now, __ATOMIC_RELAXED);
    uint64_t now = plat_now_ns();
    int on = t && now - t < 250000000ull;
    if (note_dbg > 0) {
        static int was = -1;
        if (on != was) rt_log("NOTEWAIT asked at %.3f s: %s (the last stamp %.1f ms before)", now / 1e9, on ? "waits" : "not waiting",
                              t ? (now - t) / 1e6 : -1.0), was = on;
    }
    return on;
}

// ---- the rows

// REKARINA_TEXT_SPEED: normal (the game's), 2, 4 or instant (a page at once: one frame per pause).
static float text_factor(const char *v) {
    if (!strcmp(v, "2")) return 2.0f;
    if (!strcmp(v, "4")) return 4.0f;
    if (!strcmp(v, "instant")) return 1000.0f;
    return 1.0f;
}

// REKARINA_DAMAGE_TAKEN: 50, 100 (the game's), 200 or 400 percent.
static int32_t damage_value(int pct) { return pct == 0 || pct == 50 || pct == 200 || pct == 400 ? pct : 100; }

// REKARINA_TEXT_SIZE: 100 (the game's), 110, 125, 150 or 175 percent.
static float size_factor(int pct) { return pct == 110 || pct == 125 || pct == 150 || pct == 175 ? pct / 100.0f : 1.0f; }

// On a settings change (gfx_present.c window_settings_live), the first time at the first present: the factors to the
// sites, each set on only while its row is not the game's own.
void oot_options_live(void) {
    static int text_set = -2, cam_set = -2, center_set = -2, center_shown = 0, damage_set = -2, damage_shown = 100;
    static int cine_set = -2, cine_shown = 0;
    if (cine_set == -2) cine_set = rt_patch_set("cinematic");
    int cine = cfg_bool("REKARINA_SKIP_CINEMATICS");
    if (cine != cine_shown && cine_set >= 0) {
        cine_shown = cine;
        rt_patch_switch(cine_set, cine);
        rt_log("options: cutscenes %s (set cinematic %s)", cine ? "skipped" : "played", cine ? "on" : "off");
    }
    if (damage_set == -2) damage_set = rt_patch_set("damage");
    int32_t dmg = damage_value(cfg_int("REKARINA_DAMAGE_TAKEN"));
    if (dmg != damage_shown && damage_set >= 0) {
        damage_shown = dmg;
        __atomic_store_n(&damage_pct, dmg, __ATOMIC_RELAXED);   // before the switch: a site that sees it on reads it
        rt_patch_switch(damage_set, dmg != 100);
        rt_log("options: the hero takes %d%% of the game's damage (set damage %s)", (int)dmg, dmg != 100 ? "on" : "off");
    }
    static float text_shown = 1.0f, cam_shown = 1.0f, size_shown = 1.0f;
    if (text_set == -2)
        text_set = rt_patch_set("textspeed"), cam_set = rt_patch_set("camspeed"), center_set = rt_patch_set("camcenter");
    int center_off = cfg_bool("REKARINA_NO_CAMERA_CENTERING");
    if (center_off != center_shown && center_set >= 0) {
        center_shown = center_off;
        rt_patch_switch(center_set, center_off);
        rt_log("options: camera centering %s (set camcenter %s)", center_off ? "off" : "the game's", center_off ? "on" : "off");
    }
    float t = text_factor(cfg_value("REKARINA_TEXT_SPEED")), z = size_factor(cfg_int("REKARINA_TEXT_SIZE"));
    if ((t != text_shown || z != size_shown) && text_set >= 0) {
        int sized = z != size_shown;
        text_shown = t, size_shown = z;
        __atomic_store_n(&text_k, float_bits(t), __ATOMIC_RELAXED);   // before the switch: a site that sees it on reads t
        __atomic_store_n(&size_k, float_bits(z), __ATOMIC_RELAXED);
        __atomic_store_n(&text_aloud, 0, __ATOMIC_RELAXED);   // texts opened while the set was off were not seen
        rt_patch_switch(text_set, t != 1.0f || z != 1.0f);
        if (z == 1.0f) text_size_restore();
        rt_log("options: text speed %s, text size %.0f%% (set textspeed %s)%s", cfg_value("REKARINA_TEXT_SPEED"), z * 100,
               t != 1.0f || z != 1.0f ? "on" : "off", sized ? ": the size from the next letters a pane shows" : "");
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
    rt_register_host(HOST_TEXT_OPENED, text_opened);
    rt_register_host(HOST_CAMERA_SPEED, camera_speed);
    rt_register_host(HOST_VOICE_OPTION, voice_option);
    rt_register_host(HOST_DAMAGE, damage_taken);
    rt_register_host(HOST_CINEMATIC, skip_cinematics);
    rt_register_host(HOST_NOTE_WAIT, note_wait);
}

#else

void oot_options_live(void) {}
float oot_camera_speed(void) { return 1.0f; }

#endif
