// The controller's speaker (pad_speaker.h), OoT. What it does, as the Longshot recompiler's controller speaker does it
// (its host/audio_source.c and host/pad_speaker.c, read for the behaviour; written anew here):
//
// Which sound a voice plays. The game keeps its sounds in BARS archives, one per actor or scene part
// (Sound/Resource/<archive>.bars.zs, each one zstd frame made with one of the game's dictionaries): a table of
// {metadata (AMTA, with the sound's name), wave (BWAV)} pairs. A BWAV is a header (a checksum of its own at +8, its
// channels' table from +0x10, 0x4c bytes a channel, the offset of the channel's samples at +0x34 of it) and the
// samples, all of them or their first part when the rest is streamed. The game plays a sound by handing the audio
// renderer a wave buffer that points at those samples, inside the archive it holds in memory; so the BWAV's header
// lies a known distance in front of the wave buffer and its checksum names the sound. At the start a worker reads the
// archives a route wants from the player's own dump (load_main) and keeps each wanted sound's checksum with its route;
// no sound of the game is in these sources beyond the archive and sound names the routes match. For each new buffer a
// voice plays the render thread looks for a header in front of it (pad_speaker_route_of).
//
// Where it plays. The routes are the kinds of sound the Sound page lists (ROUTES), each Off, Controller only, or
// Controller + TV. audio_mixer.c mixes a routed voice into a mono frame for the pad, at the loudness the game gives it
// toward its destination (a sound placed in the world keeps its distance; a single speaker cannot say left or right),
// and leaves it out of the game's mix when the controller alone plays it. That frame goes into a ring here; the pad's
// own sound card (a cabled DualSense has four channels: the first two its speaker or headphone jack, the last two its
// voice coils) pulls the ring through RenHDrum's stream (rumble_rh.c usb_pull), which already plays the vibration on
// the coils. The speaker is opened by RenHDrum's speaker block, the same one the DualSense's extras use, with the
// preamp's gain ours (rumble_rh.c rh_extras). Over Bluetooth, with the extras on and RenHDrum 0.7 or later, the
// Bluetooth thread pulls the same ring into RenHDrum's game audio, which sends it in each report 0x36 the pad gets
// (rumble_rh.c bt_speaker_push). Without either (another pad, Vibration not on Automatic, no RenHDrum) nothing is
// routed and every sound stays in the game's mix.
//
// The small speaker cannot play bass and the game's sounds leave the mixer well under full scale: the pad's copy goes
// through a high-pass at 250 Hz and a look-ahead limiter (a peak over 0.89 turns the whole sound down for a moment,
// the waveform itself is never bent), with the Speaker volume at twice the mixer's level for 100 %. The two clocks
// (the PC's output paces the mixer, the pad's sound card pulls on its own) are kept together by reading the ring a hair
// faster or slower, at most 0.4 %, around a 20 ms fill; a stall past 60 ms more is cut back at once.
//
// REKARINA_PAD_SPEAKER (0|1, default 1), REKARINA_PAD_SPEAKER_VOLUME (0..200 %), REKARINA_PAD_SPEAKER_<ROUTE>
// (off|pad|both), REKARINA_PAD_SPEAKER_GAIN (the preamp, 0..7, default 4, ini only), REKARINA_PAD_SPEAKER_TRACE=1
// (each routed sound logged when a voice starts it).
#ifdef GAME_OOT
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zstd.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "pad_speaker.h"
#include "platform/platform.h"

uint8_t *oot_unzs(const uint8_t *in, size_t n, size_t *out_n, const char *keeps);   // oot_place_names.c

// ---- the routes: the kinds of sound, by the game's archive and sound names ("*" any run, "?" one character, "|"
// between alternatives, matched whole). A sound's name is found as the last name-like run in its metadata, which may
// carry other bytes in front of it, so the sound patterns start with "*". Where two match, the first has it.
enum { R_VOICE = 1, R_TARGET, R_COMPANION, R_MUSIC, R_PICKUP, R_HEALTH, R_ITEMS, R_CUES, R_MENU, R_COUNT = R_MENU };
static const char *const KEYS[R_COUNT + 1] = {
    NULL, "REKARINA_PAD_SPEAKER_VOICE", "REKARINA_PAD_SPEAKER_TARGET", "REKARINA_PAD_SPEAKER_COMPANION",
    "REKARINA_PAD_SPEAKER_MUSIC", "REKARINA_PAD_SPEAKER_PICKUP", "REKARINA_PAD_SPEAKER_HEALTH",
    "REKARINA_PAD_SPEAKER_ITEMS", "REKARINA_PAD_SPEAKER_CUES", "REKARINA_PAD_SPEAKER_MENU"};
#define COMPANION "Npc_Navi|Dm_Npc_Navi"
#define INTERFACE "UI_Static*"
static const struct { int route; const char *archive, *sound; } ROUTES[] = {
    {R_VOICE, "NV_*_Custom_Navi*", "*"},                       // the companion's calls, in every language
    {R_TARGET, COMPANION, "*SE_Navi_Lock*"},                    // locking on and off a target
    {R_COMPANION, COMPANION, "*SE_Navi_*"},                     // the companion's flight and moods
    {R_MUSIC, "Ocarina", "*"},                                  // the instrument's notes
    {R_PICKUP, "Obj_Rupee*|Obj_Heart*|DropItem|Obj_Token_Gold|Obj_MagicJar_*", "*"},
    {R_PICKUP, INTERFACE, "*SE_UI_PickUp_*|*SE_Sys_HeartRecover*|*SE_Sys_KeySmallGet*|*SE_Sys_BossKeyGet*"
                          "|*SE_Sys_PieceofHeart*|*SE_Sys_PeaceOfHeart*|*SE_Sys_HeartMax_Up*|*SE_Sys_MagicRecover*"},
    {R_HEALTH, "Player", "*SE_Sys_HeartAlert*"},                // the alarm while the hearts run low
    {R_ITEMS, "Weapon_FishingRod|Weapon_Lure|Weapon_SinkingLure", "*"},
    {R_ITEMS, "Animal_Fish_*", "*Bite*|*Hooking*"},             // a fish biting or hooked, not its splashes
    {R_ITEMS, "Weapon_Bottle_*", "*"},
    {R_ITEMS, "Item_*|Weapon_Range_*", "*"},                    // bombs, the boomerang, the slingshot, the bow, the hook
    {R_CUES, "Armor_Child_AgonyStone", "*"},                    // the hint stone's pulse
    {R_CUES, "Fairy|RevivalFairy", "*"},
    {R_MENU, INTERFACE, "*SE_Sys_*|*SE_UI_*"},                  // menus, cursors and messages
};
enum { NROUTES = sizeof ROUTES / sizeof *ROUTES };

// s matched whole by one pattern p[0..pn) ('*', '?')
static int glob1(const char *p, size_t pn, const char *s) {
    size_t i = 0;
    const char *star = NULL, *back = NULL;
    size_t star_i = 0;
    while (*s) {
        if (i < pn && (p[i] == '?' || p[i] == *s)) { i++, s++; continue; }
        if (i < pn && p[i] == '*') { star = p, star_i = ++i, back = s; continue; }
        if (!star) return 0;
        i = star_i, s = ++back;
    }
    while (i < pn && p[i] == '*') i++;
    return i == pn;
}
static int match(const char *alts, const char *s) {   // any of the '|'-separated patterns
    for (const char *p = alts;;) {
        const char *bar = strchr(p, '|');
        size_t n = bar ? (size_t)(bar - p) : strlen(p);
        if (glob1(p, n, s)) return 1;
        if (!bar) return 0;
        p = bar + 1;
    }
}
static int archive_wanted(const char *archive) {
    for (int i = 0; i < NROUTES; i++)
        if (match(ROUTES[i].archive, archive)) return 1;
    return 0;
}
static int route_of_names(const char *archive, const char *sound) {
    for (int i = 0; i < NROUTES; i++)
        if (match(ROUTES[i].archive, archive) && match(ROUTES[i].sound, sound)) return ROUTES[i].route;
    return 0;
}

// ---- the table: a BWAV's checksum -> its route (open addressing; some 1400 sounds)
enum { SLOTS = 4096 };
typedef struct { uint32_t crc[SLOTS]; uint8_t route[SLOTS]; int count, full, per[R_COUNT + 1]; } Table;
static Table *_Atomic table;   // set once by the worker; never freed while the game runs
static atomic_int started;

static uint32_t slot_of(uint32_t crc) { return (crc * 2654435761u) >> 20; }
static void table_put(Table *t, uint32_t crc, int route) {   // a second sound of the same checksum keeps the first's
    for (uint32_t at = slot_of(crc), n = 0; n < SLOTS; n++, at = (at + 1) & (SLOTS - 1)) {
        if (t->route[at] && t->crc[at] == crc) return;
        if (t->route[at]) continue;
        if (t->count >= SLOTS / 2) break;
        t->crc[at] = crc, t->route[at] = (uint8_t)route, t->count++, t->per[route]++;
        return;
    }
    t->full++;
}
static int table_get(const Table *t, uint32_t crc) {
    for (uint32_t at = slot_of(crc), n = 0; n < SLOTS; n++, at = (at + 1) & (SLOTS - 1)) {
        if (!t->route[at]) return 0;
        if (t->crc[at] == crc) return t->route[at];
    }
    return 0;
}

static uint32_t u32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t u16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

enum {
    BWAV_HEAD = 0x10, BWAV_CRC = 8, BWAV_CHANNELS = 0x0e, BWAV_CHANNEL = 0x4c, BWAV_MAX_CH = 8, BWAV_SAMPLES = 0x34,
    BWAV_ALIGN = 0x40, BWAV_FAR = 0x10000,   // how far in front of its samples a later channel's header can lie
    BWAV_NEAR = (BWAV_HEAD + BWAV_MAX_CH * BWAV_CHANNEL + BWAV_ALIGN - 1) / BWAV_ALIGN * BWAV_ALIGN   // a first channel's
};
// n bytes at b start a little-endian BWAV of 1 to 8 channels with room for their table
static int is_bwav(const uint8_t *b, size_t n) {
    if (n < BWAV_HEAD || memcmp(b, "BWAV", 4) || u16le(b + 4) != 0xfeff) return 0;
    unsigned ch = u16le(b + BWAV_CHANNELS);
    return ch >= 1 && ch <= BWAV_MAX_CH && n >= BWAV_HEAD + (size_t)ch * BWAV_CHANNEL;
}

// The sound's name in its metadata block: the last run of 4 or more name characters
static void sound_name(const uint8_t *amta, size_t n, char *out, size_t cap) {
    size_t best = 0, best_len = 0, run = 0;
    for (size_t i = 4; i <= n; i++) {
        int c = i < n ? amta[i] : 0;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            run++;
            continue;
        }
        if (run >= 4) best = i - run, best_len = run;
        run = 0;
    }
    if (best_len >= cap) best_len = cap - 1;
    memcpy(out, amta + best, best_len);
    out[best_len] = 0;
}

// One archive's routed sounds into t. bars[0..n): the archive decompressed. -1 when it is not one (nothing added).
static int add_archive(Table *t, const char *archive, const uint8_t *bars, size_t n) {
    if (n < 0x10 || memcmp(bars, "BARS", 4) || u16le(bars + 8) != 0xfeff) return -1;
    uint32_t count = u32le(bars + 0xc);
    if (count > (n - 0x10) / 12) return -1;
    const uint8_t *pairs = bars + 0x10 + 4 * (size_t)count;
    for (uint32_t i = 0; i < count; i++) {   // the whole table checked before anything is added
        uint32_t amta = u32le(pairs + 8 * (size_t)i), bwav = u32le(pairs + 8 * (size_t)i + 4);
        if (amta > n - 12 || memcmp(bars + amta, "AMTA", 4)) return -1;
        if (bwav != 0xffffffffu && (bwav > n - BWAV_HEAD || !is_bwav(bars + bwav, n - bwav))) return -1;
    }
    int added = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t amta = u32le(pairs + 8 * (size_t)i), bwav = u32le(pairs + 8 * (size_t)i + 4);
        if (bwav == 0xffffffffu) continue;   // a sound with no wave of its own
        size_t size = u32le(bars + amta + 8);   // the block's own size, bounded by the next block
        if (size < 12 || size > n - amta) size = n - amta;
        for (uint32_t j = 0; j < count; j++) {
            uint32_t other[2] = {u32le(pairs + 8 * (size_t)j), u32le(pairs + 8 * (size_t)j + 4)};
            for (int k = 0; k < 2; k++)
                if (other[k] > amta && other[k] - amta < size) size = other[k] - amta;
        }
        char name[128];
        sound_name(bars + amta, size, name, sizeof name);
        int route = route_of_names(archive, name);
        if (!route) continue;
        table_put(t, u32le(bars + bwav + BWAV_CRC), route);
        added++;
    }
    return added;
}

// ---- the worker: the wanted archives of Sound/Resource read once, each with the dictionary its frame names
enum { DICTS = 16 };
static void load_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    uint64_t t0 = plat_now_ns();
    Table *t = calloc(1, sizeof *t);
    if (!t) return;
    struct { unsigned id; ZSTD_DDict *d; } dicts[DICTS];
    int nd = 0;
    size_t pn = 0, packn = 0;
    uint8_t *packz = romfs_read_whole("Pack/ZsDic.pack.zs", &pn, "the controller speaker's sounds");
    uint8_t *pack = packz ? oot_unzs(packz, pn, &packn, "the controller speaker's sounds") : NULL;
    free(packz);
    if (pack && packn > 0x14 && !memcmp(pack, "SARC", 4)) {   // every dictionary of the SARC, by its id
        uint32_t hdr = u16le(pack + 4), data = u32le(pack + 0xc), count = u16le(pack + hdr + 6);
        for (uint32_t i = 0; i < count && nd < DICTS; i++) {
            const uint8_t *node = pack + hdr + 0xc + 0x10 * i;
            uint32_t start = u32le(node + 8), end = u32le(node + 12);
            if (data + (size_t)end > packn || start >= end) continue;
            unsigned id = ZSTD_getDictID_fromDict(pack + data + start, end - start);
            ZSTD_DDict *d = id ? ZSTD_createDDict(pack + data + start, end - start) : NULL;
            if (d) dicts[nd].id = id, dicts[nd++].d = d;
        }
    }
    free(pack);
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    int files = 0, failed = 0, wanted = 0;
    size_t bytes = 0;
    static const char dir[] = "Sound/Resource/";
    for (uint64_t i = 0, n = romfs_file_count(); dc && i < n; i++) {
        const char *path = romfs_entry(i, NULL, NULL);
        if (!path || strncmp(path, dir, sizeof dir - 1)) continue;
        const char *name = path + sizeof dir - 1;
        size_t len = strlen(name);
        char archive[160];
        if (strchr(name, '/') || len <= 8 || len - 8 >= sizeof archive || strcmp(name + len - 8, ".bars.zs")) continue;
        memcpy(archive, name, len - 8);
        archive[len - 8] = 0;
        if (!archive_wanted(archive)) continue;
        wanted++;
        size_t zn = 0;
        uint8_t *z = romfs_read_whole(path, &zn, "one archive of the controller speaker's sounds");   // (an overlay first)
        unsigned long long raw = z ? ZSTD_getFrameContentSize(z, zn) : ZSTD_CONTENTSIZE_ERROR;
        uint8_t *bars = raw != ZSTD_CONTENTSIZE_ERROR && raw != ZSTD_CONTENTSIZE_UNKNOWN && raw < (64u << 20)
                            ? malloc((size_t)raw) : NULL;
        size_t got = (size_t)-1;
        if (bars) {
            unsigned id = ZSTD_getDictID_fromFrame(z, zn);
            if (!id) got = ZSTD_decompressDCtx(dc, bars, (size_t)raw, z, zn);
            for (int k = 0; id && k < nd; k++)
                if (dicts[k].id == id) got = ZSTD_decompress_usingDDict(dc, bars, (size_t)raw, z, zn, dicts[k].d);
        }
        if (!bars || ZSTD_isError(got) || got != raw || add_archive(t, archive, bars, got) < 0) {
            if (failed++ < 4) rt_log("pad speaker: %s is not read as a sound archive: its sounds stay on the TV", path);
        } else {
            files++, bytes += got;
        }
        free(bars);
        free(z);
    }
    if (dc) ZSTD_freeDCtx(dc);
    for (int k = 0; k < nd; k++) ZSTD_freeDDict(dicts[k].d);
    char per[256];
    int at = 0;
    for (int r = 1; r <= R_COUNT && at < (int)sizeof per; r++)
        at += snprintf(per + at, sizeof per - (size_t)at, "%s%d", r > 1 ? " " : "", t->per[r]);
    rt_log("pad speaker: %d sounds routed from %d of %d archives (%zu KiB, %.0f ms; per route %s)%s", t->count, files,
           wanted, bytes >> 10, (plat_now_ns() - t0) / 1e6, per, t->full ? "; the table is full, some are left out" : "");
    atomic_store_explicit(&table, t, memory_order_release);
}

void pad_speaker_start(void) {
    if (atomic_exchange(&started, 1)) return;
    if (!cfg_bool("REKARINA_PAD_SPEAKER")) {   // (off at the start: nothing read; turned on later, it reads then)
        atomic_store(&started, 0);
        return;
    }
    if (!plat_thread_spawn(load_main, NULL, "pad speaker archives", 0)) atomic_store(&started, 0);
}

// ---- the modes (cfg, read again when it changes) ----
static atomic_int modes[R_COUNT + 1], volume_pct = 100, gain_set = 4, any_on;
static atomic_uint modes_version = ~0u;
static void modes_read(void) {
    unsigned v = cfg_version();
    if (atomic_load_explicit(&modes_version, memory_order_acquire) == v) return;
    int any = 0, on = cfg_bool("REKARINA_PAD_SPEAKER");
    for (int r = 1; r <= R_COUNT; r++) {
        const char *s = cfg_value(KEYS[r]);
        int m = !strcmp(s, "pad") ? PAD_SPK_PAD : !strcmp(s, "both") ? PAD_SPK_BOTH : PAD_SPK_OFF;
        atomic_store_explicit(&modes[r], on ? m : PAD_SPK_OFF, memory_order_relaxed);
        any |= on && m != PAD_SPK_OFF;
    }
    int vol = cfg_int("REKARINA_PAD_SPEAKER_VOLUME"), g = cfg_int("REKARINA_PAD_SPEAKER_GAIN");
    atomic_store_explicit(&volume_pct, vol < 0 ? 0 : vol > 200 ? 200 : vol, memory_order_relaxed);
    atomic_store_explicit(&gain_set, g < 0 ? 0 : g > 7 ? 7 : g, memory_order_relaxed);
    atomic_store_explicit(&any_on, any, memory_order_relaxed);
    atomic_store_explicit(&modes_version, v, memory_order_release);
}

int pad_speaker_mode(int route) {
    if (route < 1 || route > R_COUNT) return PAD_SPK_OFF;
    return atomic_load_explicit(&modes[route], memory_order_relaxed);
}

int pad_speaker_wanted(int *gain) {
    modes_read();
    if (gain) *gain = atomic_load_explicit(&gain_set, memory_order_relaxed);
    if (atomic_load_explicit(&any_on, memory_order_relaxed) && !atomic_load(&started)) pad_speaker_start();
    return atomic_load_explicit(&any_on, memory_order_relaxed);
}

static atomic_int carrying;   // the pad's stream carries the speaker's channels (rumble_rh.c)
static atomic_int primed;     // the pull waits for the fill's target before it plays

static _Atomic uint32_t ring_w, ring_r;
void pad_speaker_carry(int on, const char *pad) {
    if (atomic_load(&carrying) == on) return;
    if (on) {   // (neither end runs while nothing is carried: the ring starts empty)
        atomic_store(&ring_r, atomic_load(&ring_w));
        atomic_store(&primed, 0);
    }
    atomic_store(&carrying, on);
    rt_log("pad speaker: %s %s", on ? "the game's sounds go to the speaker of" : "no more sounds for the speaker of",
           pad ? pad : "the pad");
}

int pad_speaker_live(void) {
    modes_read();
    return atomic_load_explicit(&carrying, memory_order_acquire) && atomic_load_explicit(&any_on, memory_order_relaxed) &&
           atomic_load_explicit(&table, memory_order_acquire) != NULL;
}

int pad_speaker_playing(void) { return atomic_load_explicit(&carrying, memory_order_acquire); }

// ---- which sound a buffer starts (render thread) ----
// 1 when [a, a+n) is guest memory the host may read without a fault of its own (memory.c mem_guest_readable)
static int readable(uint64_t a, uint64_t n) { return a && n && mem_guest_readable(a, n); }

// A header `back` bytes in front of data whose channel table names exactly that distance: data is that channel's
// start. The nearest header decides (another wave's: these samples are no channel's start).
static size_t find_back(uint64_t data, size_t before, uint32_t *crc) {
    for (size_t back = BWAV_ALIGN * 2; back <= before; back += BWAV_ALIGN) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)(data - back);
        if (!is_bwav(b, back)) continue;
        unsigned ch = u16le(b + BWAV_CHANNELS);
        for (unsigned c = 0; c < ch; c++)
            if (u32le(b + BWAV_HEAD + c * BWAV_CHANNEL + BWAV_SAMPLES) == back) {
                *crc = u32le(b + BWAV_CRC);
                return back;
            }
        return 0;
    }
    return 0;
}

// What the searches found, by the samples' address: every channel start of a header found (a wave's later channels
// lie behind the first one's samples, up to megabytes from the header), and (back 0) places where the far search found
// none. An entry is taken only while its header (magic and checksum) is still there: the memory may hold another
// wave by then.
enum { KNOWN = 512 };
static struct { uint64_t data; uint32_t back, crc; } known[KNOWN];
static unsigned known_slot(uint64_t data) { return (unsigned)(((data >> 6) * 0x9E3779B97F4A7C15ull) >> 55) & (KNOWN - 1); }
static void known_channels(uint64_t data, size_t back, uint32_t crc) {
    const uint8_t *h = (const uint8_t *)(uintptr_t)(data - back);
    unsigned ch = u16le(h + BWAV_CHANNELS);
    for (unsigned c = 0; c < ch; c++) {
        uint32_t off = u32le(h + BWAV_HEAD + c * BWAV_CHANNEL + BWAV_SAMPLES);
        if (off < BWAV_ALIGN * 2) continue;
        uint64_t start = data - back + off;
        unsigned s = known_slot(start);
        known[s].data = start, known[s].back = off, known[s].crc = crc;
    }
}

static int trace_on(void) {
    static int on = -1;
    if (on < 0) on = cfg_get("REKARINA_PAD_SPEAKER_TRACE") && atoi(cfg_get("REKARINA_PAD_SPEAKER_TRACE")) > 0;
    return on;
}

int pad_speaker_route_of(uint64_t data, int near) {
    const Table *t = atomic_load_explicit(&table, memory_order_acquire);
    if (!t || !data) return -1;
    unsigned s = known_slot(data);
    uint32_t crc = 0;
    size_t back = 0;
    if (known[s].data == data && known[s].back) {   // seen before: only its header read again
        uint64_t at = data - known[s].back;
        const uint8_t *h = (const uint8_t *)(uintptr_t)at;
        if (data > known[s].back && readable(at, known[s].back < BWAV_NEAR ? known[s].back : BWAV_NEAR) &&
            is_bwav(h, known[s].back < BWAV_NEAR ? known[s].back : BWAV_NEAR) &&
            u32le(h + BWAV_CRC) == known[s].crc)
            crc = known[s].crc, back = known[s].back;
        else
            known[s].data = 0;
    }
    if (!back) {   // a first channel: right behind its header
        size_t before = BWAV_NEAR;
        while (before >= BWAV_ALIGN * 2 && (data < before || !readable(data - before, before))) before -= BWAV_ALIGN;
        if (before >= BWAV_ALIGN * 2) back = find_back(data, before, &crc);
    }
    if (!back && !near && !(known[s].data == data && !known[s].back)) {   // a later channel's header, as far as it can be
        size_t before = BWAV_FAR;
        while (before >= BWAV_ALIGN * 2 && (data < before || !readable(data - before, before))) before >>= 1;
        if (before >= BWAV_ALIGN * 2) back = find_back(data, before, &crc);
        if (!back) known[s].data = data, known[s].back = 0;   // none here: not searched that far again
    }
    if (!back) return -1;
    known_channels(data, back, crc);
    int route = table_get(t, crc);
    if (route && trace_on()) rt_log("pad speaker: a voice plays %08x: route %d", crc, route);
    return route;
}

// ---- the pad's copy, shaped for the small speaker (render thread) ----
#define PAD_RATE 48000
#define BOOST 2.0f
#define LIMIT 0.89f
enum { LOOK = 64, RING = 16384 };   // look-ahead samples (1.3 ms); the ring (a power of two, 341 ms)
static struct {
    float b0, b1, b2, a1, a2, x1, x2, y1, y2;   // the high-pass at 250 Hz (two poles)
    float env, gain, rel, att, look[LOOK];
    int at, ready;
    double phase;   // resampling from the mixer's rate
    float last;
} sh;
static void shape_init(void) {
    const double w0 = 2.0 * 3.14159265358979323846 * 250.0 / PAD_RATE, c = cos(w0), alpha = sin(w0) / (2.0 * 0.70710678);
    const double a0 = 1.0 + alpha;
    memset(&sh, 0, sizeof sh);
    sh.b0 = (float)((1.0 + c) / 2.0 / a0), sh.b1 = (float)(-(1.0 + c) / a0), sh.b2 = sh.b0;
    sh.a1 = (float)(-2.0 * c / a0), sh.a2 = (float)((1.0 - alpha) / a0);
    sh.gain = 1.0f;
    sh.rel = (float)exp(-1.0 / (0.100 * PAD_RATE));          // the gain comes back over 100 ms
    sh.att = (float)(1.0 - exp(-1.0 / (0.0005 * PAD_RATE)));  // and falls in 0.5 ms
    sh.ready = 1;
}
static float shape(float x) {
    float y = sh.b0 * x + sh.b1 * sh.x1 + sh.b2 * sh.x2 - sh.a1 * sh.y1 - sh.a2 * sh.y2;
    sh.x2 = sh.x1, sh.x1 = x, sh.y2 = sh.y1, sh.y1 = y;
    float a = fabsf(y);
    sh.env = a > sh.env ? a : sh.env * sh.rel;   // the loudest lately, falling slowly
    float want = sh.env > LIMIT ? LIMIT / sh.env : 1.0f;
    sh.gain = want < sh.gain ? sh.gain + (want - sh.gain) * sh.att : want;
    float out = sh.look[sh.at] * sh.gain;   // the sample seen LOOK samples ago, at the gain its peak asked for
    sh.look[sh.at] = y, sh.at = (sh.at + 1) % LOOK;
    if (out != out) out = 0;
    return out > 1.0f ? 1.0f : out < -1.0f ? -1.0f : out;
}

static float ring[RING];
static atomic_uint underruns, trims;

void pad_speaker_write(const float *mono, int frames, int rate, float gain) {
    if (!atomic_load_explicit(&carrying, memory_order_acquire) || frames <= 0 || rate <= 0) return;
    if (!sh.ready) shape_init();
    gain *= (float)atomic_load_explicit(&volume_pct, memory_order_relaxed) / 100.0f * BOOST;
    uint32_t w = atomic_load_explicit(&ring_w, memory_order_relaxed), r = atomic_load_explicit(&ring_r, memory_order_acquire);
    const double step = (double)rate / PAD_RATE;   // source samples per pad sample (1 at 48 kHz)
    for (int i = 0; i < frames;) {   // linear between the frame's samples, from the last one of the frame before
        float a = i ? mono[i - 1] : sh.last, b = mono[i];
        while (sh.phase < 1.0) {
            if (w - r >= RING) break;   // full (the pad stopped pulling): the rest of the frame is dropped
            ring[w & (RING - 1)] = shape((a + (b - a) * (float)sh.phase) * gain);
            w++;
            sh.phase += step;
        }
        if (sh.phase < 1.0) break;
        sh.phase -= 1.0, i++;
    }
    sh.last = mono[frames - 1];
    atomic_store_explicit(&ring_w, w, memory_order_release);
}

// ---- the pad's stream (its sound card thread) ----
static double read_frac, fill_avg = -1;
void pad_speaker_fill(float *out4, int frames) {
    if (!atomic_load_explicit(&carrying, memory_order_acquire)) return;
    const uint32_t goal = PAD_RATE * 20 / 1000, w = atomic_load_explicit(&ring_w, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&ring_r, memory_order_relaxed), fill = w - r;
    if (!atomic_load_explicit(&primed, memory_order_relaxed)) {
        if (fill < goal) return;   // silence until the mixer is ahead by the target
        atomic_store_explicit(&primed, 1, memory_order_relaxed);
        read_frac = 0, fill_avg = fill;
    } else if (fill > goal + PAD_RATE * 60 / 1000) {   // a stall: back to the target at once
        r = w - goal, fill = goal, fill_avg = goal, read_frac = 0;
        atomic_fetch_add_explicit(&trims, 1, memory_order_relaxed);
    }
    fill_avg += (fill - fill_avg) * 0.05;
    double step = 1.0 + (fill_avg - goal) * (0.004 / (PAD_RATE * 10 / 1000));   // 0.4 % for 10 ms off the target
    step = step < 0.996 ? 0.996 : step > 1.004 ? 1.004 : step;
    double pos = read_frac;
    int i = 0;
    for (; i < frames && w - r >= 2; i++) {
        float a = ring[r & (RING - 1)], b = ring[(r + 1) & (RING - 1)], v = a + (b - a) * (float)pos;
        for (int c = 0; c < 2; c++) {   // added to what the stream has there (the speaker's taps), never over it
            float x = out4[i * 4 + c] + v;
            out4[i * 4 + c] = x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x;
        }
        pos += step;
        while (pos >= 1.0) pos -= 1.0, r++;
    }
    read_frac = pos;
    atomic_store_explicit(&ring_r, r, memory_order_release);
    if (i < frames) {   // ran dry: silence, and a fresh start once the mixer is ahead again
        atomic_store_explicit(&primed, 0, memory_order_relaxed);
        if (i > 0) atomic_fetch_add_explicit(&underruns, 1, memory_order_relaxed);
    }
}

#else   // TotK: no routes
#include <stddef.h>
#include "pad_speaker.h"
void pad_speaker_start(void) {}
int pad_speaker_live(void) { return 0; }
int pad_speaker_route_of(uint64_t data, int near) { (void)data, (void)near; return -1; }
int pad_speaker_mode(int route) { (void)route; return PAD_SPK_OFF; }
void pad_speaker_write(const float *mono, int frames, int rate, float gain) { (void)mono, (void)frames, (void)rate, (void)gain; }
void pad_speaker_fill(float *out4, int frames) { (void)out4, (void)frames; }
int pad_speaker_wanted(int *gain) { if (gain) *gain = 0; return 0; }
void pad_speaker_carry(int on, const char *pad) { (void)on, (void)pad; }
int pad_speaker_playing(void) { return 0; }
#endif
