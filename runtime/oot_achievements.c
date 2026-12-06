// The achievements of OoT: the steps of the game's own stat counters (what the console's companion app shows as medals)
// and the foes defeated at least once (the game's hall of defeated foes), read live from the game data.
//
// The game data. The game keeps every value of its progress in one manager (oot_warp.c oot_game_data), one table per
// value type, 0xc0 bytes apart from +0x10, in the order of the types: the booleans first, the 32-bit integers second,
// String64 the ninth, the 32-bit unsigned integers the eleventh, the 64-bit integers the twelfth. A table holds at +0
// its record count, at +8 its records, at +0x10 its key map (8-byte slots {u32 key hash, u32 record index}) and at
// +0x1c the map's slot count. A key's slot is hash % slots, then the next ones, round, until the key or an empty slot
// (hash 0). This is how the game's own getters read them: main+0x837070 the 32-bit integers (records 0x28 bytes apart,
// the value at +0x1c), main+0x1450 the 32-bit unsigned ones (the same shape), main+0xe395f0 the 64-bit ones (records 0x30
// apart, the value at +0x20). A key is the Murmur3 hash (x86, 32 bits, seed 0) of its name. The tables are made once
// when the game starts and keep their place; their values change in place. They are read here on a thread of our own
// by memory reads that cannot fault (plat_mem_read), once a second, while the hero is in play (oot_place_current)
// and no map loads.
//
// The keys of the stats and the steps of each come from the value map of the Boomerang Tracker project (Sable,
// luciethefool; free to use with credit), checked in the game by watching each value rise. Six stats of that list
// have no key yet, and the magic one counts in a unit its steps do not use: they are left out until known. The foes
// are found from the game's own words: every "<foe>_Name" label of its foe messages (ActorMsg/Enemy.msbt) names a
// counter "DefeatedEnemyNum.<foe>" (a mid-boss's counter drops "MiddleBoss_" from its label) that the game keeps
// for each foe; the hall is the ones whose counter is one of its statues' (hall_keys) and in the game data. So no name
// of the game is in these sources: the menu shows the foes' names and captions from the player's own dump, in the
// game's language.
//
// The save file (<profile>/save/<uid>/slot_NN/progress.sav) is the fallback: before the game data is there (the title
// screen) the values shown are the latest written slot's, and what that save already reached is unlocked once at
// start. Its layout: a 0x28-byte header, then 8-byte records {u32 hash, u32 value} grouped by type, a record with
// hash 0 opening a type's group with the type in its value (2 the 32-bit integers, 20 the 32-bit unsigned, 22 the
// 64-bit integers, whose records hold the offset of their 8 bytes in the file); the records end where the first such
// offset points.
//
// What is unlocked goes to <profile>/achievements.txt, one line per step, appended at once ("<id> <seconds since
// 1970>"; ids: "s.<stat key>.<step>", "f.<foe key>", "h.<step>"), never into the game's save. Each unlock is a log line
// and an event for the toast (ach_event_pop). A counter must reach a step in two looks in a row (a second apart)
// before it counts, so a read in the middle of a save's load cannot unlock anything; what a newly loaded save brings
// at once is logged and stored but shown as one event, not as a toast each.
#ifdef GAME_OOT
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "host_sound.h"
#include "oot_achievements.h"
#include "oot_game_art.h"
#include "ov.h"
#include "ui_text.h"
#include "platform/platform.h"

uint64_t oot_game_data(void);                                   // oot_warp.c
int oot_place_current(char *map, size_t n, int *child);         // oot_warp.c: the hero is in play
int oot_map_loading(void);                                      // oot_warp.c
int oot_messages(const char *member, int keep_breaks, void (*fn)(const char *label, const char *text, void *ctx),
                 void *ctx, const char *keeps);                 // oot_place_names.c
const char *oot_messages_archive(void);

// ---- Murmur3 x86 32-bit, seed 0: the game's key of a value's name
static uint32_t rotl32(uint32_t x, int r) { return x << r | x >> (32 - r); }

static uint32_t murmur3(const char *s) {
    const uint8_t *p = (const uint8_t *)s;
    size_t n = strlen(s), i = 0;
    uint32_t h = 0, k;
    for (; i + 4 <= n; i += 4) {
        k = (uint32_t)p[i] | (uint32_t)p[i + 1] << 8 | (uint32_t)p[i + 2] << 16 | (uint32_t)p[i + 3] << 24;
        k *= 0xcc9e2d51u, k = rotl32(k, 15), k *= 0x1b873593u;
        h ^= k, h = rotl32(h, 13), h = h * 5 + 0xe6546b64u;
    }
    k = 0;
    switch (n & 3) {
    case 3: k ^= (uint32_t)p[i + 2] << 16; /* fall through */
    case 2: k ^= (uint32_t)p[i + 1] << 8;  /* fall through */
    case 1: k ^= p[i], k *= 0xcc9e2d51u, k = rotl32(k, 15), k *= 0x1b873593u, h ^= k;
    }
    h ^= (uint32_t)n;
    h ^= h >> 16, h *= 0x85ebca6bu, h ^= h >> 13, h *= 0xc2b2ae35u, h ^= h >> 16;
    return h;
}

// ---- the game data tables
typedef struct { int table; uint32_t stride, at; int bytes, is_signed, save_type; } GdType;
static const GdType GD_INT = {1, 0x28, 0x1c, 4, 1, 2}, GD_UINT = {10, 0x28, 0x1c, 4, 0, 20}, GD_I64 = {11, 0x30, 0x20, 8, 1, 22};

static int rd(uint64_t a, void *out, size_t n) { return a >= 0x10000 && a < RT_ADDRESS_LIMIT && plat_mem_read(a, out, n); }

// The record of key hash in the table of type t, 0 when the key is not there (or the table cannot be read).
static uint64_t gd_record(uint64_t mgr, const GdType *t, uint32_t hash) {
    uint64_t at = mgr + 0x10 + (uint64_t)t->table * 0xc0, recs = 0, map = 0;
    uint32_t count = 0, slots = 0;
    if (!hash || !rd(at, &count, 4) || !rd(at + 8, &recs, 8) || !rd(at + 0x10, &map, 8) || !rd(at + 0x1c, &slots, 4))
        return 0;
    if (!slots || !map || !recs || slots > (1u << 22) || count > (1u << 22)) return 0;
    for (uint32_t i = hash % slots, n = 0; n < slots; n++, i = i + 1 == slots ? 0 : i + 1) {
        uint32_t e[2];
        if (!rd(map + 8ull * i, e, sizeof e) || !e[0]) return 0;
        if (e[0] == hash) return e[1] < count ? recs + (uint64_t)e[1] * t->stride : 0;
    }
    return 0;
}

static int gd_value(uint64_t rec, const GdType *t, int64_t *out) {
    if (!rec) return 0;
    if (t->bytes == 8) return rd(rec + t->at, out, 8);
    uint32_t v;
    if (!rd(rec + t->at, &v, 4)) return 0;
    *out = t->is_signed ? (int64_t)(int32_t)v : (int64_t)v;
    return 1;
}

// One 32-bit integer of the game data by its key hash, by memory reads alone, from any thread (oot_warp.c
// game_pad_light asks it 50 times a second from the gamepad thread): 1 when read.
int oot_game_int_now(uint32_t hash, int *out) {
    uint64_t mgr = oot_game_data();
    int64_t v;
    if (!mgr || !gd_value(gd_record(mgr, &GD_INT, hash), &GD_INT, &v)) return 0;
    *out = (int)v;
    return 1;
}

// ---- the stats: key, type, unit, steps (a 0 step: not known yet, left out), the words for the log, the icon
typedef struct {
    uint32_t key;
    const GdType *type;
    int unit;
    int64_t steps[ACH_STEPS];
    const char *what, *icon;
    int name, desc;   // UiTextId: the stat's name and description in the menu's language
} StatDef;
// The icons are the game's item pictures (UI/Tex/Icon/<name>.bntx.zs), their names kept with every letter moved 13
// places in the alphabet, as oot_warp.c keeps the map names: the sources name nothing of the game. stat_init turns
// them back once.
static StatDef stat_defs[] = {
    {0xE573F564u, &GD_UINT, ACH_UNIT_SECONDS, {36000, 72000, 144000, 216000}, "play time", "Jrncba_Fuvryq_Ulyvna", UI_ACH_S_TIME, UI_ACH_S_TIME_DESC},
    {0xF7CB0EE2u, &GD_I64, ACH_UNIT_COUNT, {100, 300, 500, 1000}, "enemies defeated", "Jrncba_Fjbeq_Xbxvev", UI_ACH_S_ENEMIES, UI_ACH_S_ENEMIES_DESC},
    {0x0B7F5726u, &GD_I64, ACH_UNIT_COUNT, {500, 1000, 1500, 3000}, "money earned", "Bow_Ehcrr_Tbyq", UI_ACH_S_MONEY, UI_ACH_S_MONEY_DESC},
    {0x3EEAFADDu, &GD_I64, ACH_UNIT_METRES, {30000, 50000, 100000, 150000}, "distance travelled", "Nezbe_Nqhyg_UbireObbg", UI_ACH_S_DISTANCE, UI_ACH_S_DISTANCE_DESC},
    {0x1957B8C5u, &GD_I64, ACH_UNIT_COUNT, {200, 300, 500, 700}, "supplies used", "Vgrz_QrxhAhg", UI_ACH_S_SUPPLIES, UI_ACH_S_SUPPLIES_DESC},
    {0x55EEF6BBu, &GD_I64, ACH_UNIT_COUNT, {100, 200, 500, 1000}, "tool uses", "Vgrz_Obbzrenat", UI_ACH_S_TOOLS, UI_ACH_S_TOOLS_DESC},
    {0x4766A777u, &GD_I64, ACH_UNIT_COUNT, {50, 100, 150, 0}, "chests opened", "Vgrz_Qhatrba_Pbzcnff", UI_ACH_S_CHESTS, UI_ACH_S_CHESTS_DESC},
    {0x04735978u, &GD_INT, ACH_UNIT_COUNT, {20, 40, 50, 100}, "tokens held", "Vgrz_Gbxra_Tbyq", UI_ACH_S_TOKENS, UI_ACH_S_TOKENS_DESC},
    {0x64B98A4Eu, &GD_I64, ACH_UNIT_COUNT, {20, 50, 100, 150}, "people met", "Vgrz_MryqnYrggre", UI_ACH_S_PEOPLE, UI_ACH_S_PEOPLE_DESC},
    {0x3F31AD53u, &GD_I64, ACH_UNIT_COUNT, {5, 10, 20, 50}, "minigames played", "Bow_Fubc_GnetrgCevmr_N_01", UI_ACH_S_GAMES, UI_ACH_S_GAMES_DESC},
    {0xCAA00E60u, &GD_I64, ACH_UNIT_COUNT, {5, 10, 20, 50}, "fish caught", "Vgrz_SvfuvatEbq", UI_ACH_S_FISH, UI_ACH_S_FISH_DESC},
    {0x2A24450Au, &GD_I64, ACH_UNIT_COUNT, {100, 300, 500, 1000}, "grass cut", "Jrncba_Fjbeq_Ovttbeba", UI_ACH_S_GRASS, UI_ACH_S_GRASS_DESC},
    {0xCB183657u, &GD_I64, ACH_UNIT_COUNT, {50, 100, 200, 300}, "pots broken", "Vgrz_Unzzre", UI_ACH_S_POTS, UI_ACH_S_POTS_DESC},
    {0xD457EE3Au, &GD_I64, ACH_UNIT_COUNT, {10, 20, 50, 100}, "songs played", "Vgrz_Bpnevan_Gvzr", UI_ACH_S_SONGS, UI_ACH_S_SONGS_DESC},
};
enum { NSTATS = sizeof stat_defs / sizeof *stat_defs, FOES_CAP = 160 };
static const int64_t hall_steps[ACH_STEPS] = {20, 40, 60, 0};   // the last: every foe (the count found)
// the icons of the summary row and of the hall's row (letters moved as the stats' icons)
static char icon_summary[] = "Jrncba_Fuvryq_Ulyvna", icon_hall[] = "Jrncba_Fjbeq_Znfgre";

typedef struct {
    uint64_t rec;        // the record in the game data, 0 not found
    int64_t value, seen; // the value now and at the look before; -1 not read
    unsigned got, pending;   // steps unlocked; steps reached in the last look (unlocked at the second)
    int64_t got_at[ACH_STEPS];
} StatState;

typedef struct {
    uint32_t key;
    char label[64];
    char name[96], caption[512];
    uint64_t rec;
    int32_t count, seen;
    int pending;
    int64_t got_at;
} Foe;

static StatState stats[NSTATS];
static Foe *foes;            // FOES_CAP, sorted by label
static int nfoes, foes_known;   // foes_known: the foe list was made (its keys checked in the game data)
static unsigned hall_got;
static int64_t hall_at[ACH_STEPS];
static PlatMutex lock = PLAT_MUTEX_INIT;   // stats, foes, the hall, the events

// ---- the events for the toast
enum { EVENTS_CAP = 64 };
static AchEvent events[EVENTS_CAP];
static int ev_head, ev_count;

static void event_push(int kind, int index, int step, int64_t value) {
    if (ev_count == EVENTS_CAP) ev_head = (ev_head + 1) % EVENTS_CAP, ev_count--;   // the oldest goes
    events[(ev_head + ev_count++) % EVENTS_CAP] = (AchEvent){kind, index, step, value};
}

int ach_event_count(void) {
    plat_mutex_lock(&lock);
    int n = ev_count;
    plat_mutex_unlock(&lock);
    return n;
}

int ach_event_pop(AchEvent *out) {
    plat_mutex_lock(&lock);
    int ok = ev_count > 0;
    if (ok) *out = events[ev_head], ev_head = (ev_head + 1) % EVENTS_CAP, ev_count--;
    plat_mutex_unlock(&lock);
    return ok;
}

// ---- the store: <profile>/achievements.txt
static char store_path[1200];
static PlatAppend *store;

static int64_t now_s(void) { return (int64_t)time(NULL); }

static void store_line(const char *id, int64_t at) {
    if (!store_path[0]) return;   // (the probe)
    if (!store) store = plat_append_shared(store_path);
    char line[96];
    int n = snprintf(line, sizeof line, "%s %lld\n", id, (long long)at);
    if (!store || !plat_append_write(store, line, (size_t)n)) rt_log("achievements: cannot write %s to %s", id, store_path);
}

// One line of the store into the state; ids it does not know stay in the file.
static void store_apply(const char *id, int64_t at) {
    unsigned key, step;
    if (sscanf(id, "s.%8x.%u", &key, &step) == 2 && step >= 1 && step <= ACH_STEPS) {
        for (int i = 0; i < NSTATS; i++)
            if (stat_defs[i].key == key) stats[i].got |= 1u << (step - 1), stats[i].got_at[step - 1] = at;
    } else if (sscanf(id, "h.%u", &step) == 1 && step >= 1 && step <= ACH_STEPS) {
        hall_got |= 1u << (step - 1), hall_at[step - 1] = at;
    } else if (sscanf(id, "f.%8x", &key) == 1) {
        for (int i = 0; i < nfoes; i++)
            if (foes[i].key == key) foes[i].got_at = at;
    }
}

static void store_load(void) {
    uint64_t n = 0;
    char *t = (char *)plat_file_read(store_path, &n);
    if (!t) return;
    for (char *ln = t; ln && *ln;) {
        char *nl = strchr(ln, '\n');
        if (nl) *nl = 0;
        char id[64];
        long long at;
        if (ln[0] != '#' && sscanf(ln, "%63s %lld", id, &at) == 2) store_apply(id, at);
        ln = nl ? nl + 1 : NULL;
    }
    free(t);
}

// ---- the save fallback: the latest written slot's progress.sav
typedef struct { const uint8_t *d; size_t n; size_t end; } Save;

// The value of key in the save, by its type's group; 1 found.
static int save_value(const Save *s, uint32_t key, int save_type, int64_t *out) {
    int type = -1;
    for (size_t o = 0x28; o + 8 <= s->end; o += 8) {
        uint32_t h, v;
        memcpy(&h, s->d + o, 4), memcpy(&v, s->d + o + 4, 4);
        if (!h) { type = (int)v; continue; }
        if (h != key || type != save_type) continue;
        if (save_type == 22) {
            if ((size_t)v + 8 > s->n) return 0;
            memcpy(out, s->d + v, 8);
        } else {
            *out = save_type == 2 ? (int64_t)(int32_t)v : (int64_t)v;
        }
        return 1;
    }
    return 0;
}

// The end of the records: the first data offset a 64-bit record names (the file's end when none does).
static size_t save_records_end(const uint8_t *d, size_t n) {
    size_t end = n & ~(size_t)7;
    int type = -1;
    for (size_t o = 0x28; o + 8 <= end; o += 8) {
        uint32_t h, v;
        memcpy(&h, d + o, 4), memcpy(&v, d + o + 4, 4);
        if (!h) type = (int)v;
        else if (type == 22 && v >= 0x28 && v < end) end = v & ~(size_t)7;
    }
    return end;
}

static uint8_t *save_latest(uint64_t *n) {
    const char *root = fs_save_root();
    if (!root || !root[0]) return NULL;
    char best[1300] = "", p[1300];
    int64_t best_t = -1;
    for (int k = 0; k < 16; k++) {
        int64_t made, written;
        snprintf(p, sizeof p, "%s/slot_%02d/progress.sav", root, k);
        if (plat_file_exists(p) && plat_file_times(p, &made, &written) && written > best_t) best_t = written, snprintf(best, sizeof best, "%s", p);
    }
    return best[0] ? plat_file_read(best, n) : NULL;
}

// ---- the foes: from the game's foe messages and the game data
// The counters of the hall's 82 statues. The foe messages name 88 counters the game data holds (the second form of a
// foe, a boss's two halves, a foe's young form and others the hall has no statue for), so the hall is this list: the
// 76 counters the Boomerang Tracker value map gives its statues (two statues of one foe share a counter there) and the
// 6 counters, found by their foe's label, of the 5 statues the map leaves open (one of them a foe in three armours).
static const uint32_t hall_keys[] = {
    0x56AA5977u, 0xAE3DDB40u, 0xC9FDD347u, 0xD1B8C5CDu, 0x4A37FB5Du, 0x49B2B9DBu, 0xD6A7672Bu, 0xE4E1E1A1u,
    0xF0AD6EBFu, 0xC5FBBDAAu, 0x8E7FA890u, 0x1381A973u, 0xC102B496u, 0xEE850AD3u, 0xC9175B2Au, 0xA6CE17F2u,
    0xAD0C0B76u, 0x2BF40C25u, 0xF7CEFBF2u, 0xFE25DFF2u, 0xEE50ECB3u, 0x96751A0Du, 0x8829B312u, 0xA839C6A9u,
    0x098213C6u, 0xDCB9F374u, 0x1DA458D0u, 0xF6BBB871u, 0x40E20D5Fu, 0x3874FCC4u, 0xAC49EDDFu, 0x4F344BA7u,
    0xADC31692u, 0xD48AE7E8u, 0xC8660894u, 0x38B6203Fu, 0x04BF3D6Du, 0xB39575EEu, 0x892D68DEu, 0x725379E3u,
    0x88461890u, 0xE62BE826u, 0x2D66B94Du, 0x0882BFEEu, 0x5ED9D3A0u, 0xF21B25E2u, 0x2F78F392u, 0x3FC1CE29u,
    0x1F6CC8ECu, 0xA6CB460Au, 0x9C1A3136u, 0xA3490368u, 0x76EB9D9Eu, 0x5E40B3FBu, 0xBC42404Cu, 0xBB6515FDu,
    0xC08A0BD6u, 0x5DC62B78u, 0xC263500Cu, 0xB14626BFu, 0x55D0A7A2u, 0x4735EF69u, 0x4675978Du, 0x5E1801C3u,
    0xB4396BB4u, 0x6A7C6C29u, 0x95276133u, 0xDEF6E001u, 0x7FA0D226u, 0x16FA66F9u, 0xF061F15Cu, 0xDCCA4695u,
    0x080C4764u, 0x361B83ADu, 0xE349F29Fu, 0x6D834709u, 0x7C087199u, 0x5E838E7Du, 0x122414F6u, 0x41670C47u,
    0xBABAA2D1u, 0x7E07F076u,
};
enum { NHALL = sizeof hall_keys / sizeof *hall_keys };

static int in_hall(uint32_t key) {
    for (int i = 0; i < NHALL; i++)
        if (hall_keys[i] == key) return 1;
    return 0;
}

typedef struct { uint64_t mgr; } FoeCtx;

static Foe *foe_by_label(const char *label) {
    for (int i = 0; i < nfoes; i++)
        if (!strcmp(foes[i].label, label)) return &foes[i];
    return NULL;
}

static void foe_message(const char *label, const char *text, void *ctx) {
    FoeCtx *fc = (FoeCtx *)ctx;
    size_t n = strlen(label);
    const char *suffix = NULL;
    if (n > 5 && !strcmp(label + n - 5, "_Name")) suffix = "_Name";
    else if (n > 11 && !strcmp(label + n - 11, "_Caption_00")) suffix = "_Caption_00";
    if (!suffix || strncmp(label, "Enemy", 5)) return;
    char base[64];
    snprintf(base, sizeof base, "%.*s", (int)(n - strlen(suffix)), label);
    Foe *f = foe_by_label(base);
    if (!f && !strcmp(suffix, "_Name")) {   // a new foe: its counter's key, if the game data has one
        char name[128];
        uint32_t key = 0;
        snprintf(name, sizeof name, "DefeatedEnemyNum.%s", base);
        if (in_hall(murmur3(name)) && gd_record(fc->mgr, &GD_INT, murmur3(name))) key = murmur3(name);
        const char *mid = strstr(base, "_MiddleBoss_");
        if (!key && mid) {   // a mid-boss whose statue counts the plain foe's counter
            snprintf(name, sizeof name, "DefeatedEnemyNum.Enemy_%s", mid + strlen("_MiddleBoss_"));
            if (in_hall(murmur3(name)) && gd_record(fc->mgr, &GD_INT, murmur3(name))) key = murmur3(name);
        }
        if (!key || nfoes >= FOES_CAP) return;
        for (int i = 0; i < nfoes; i++)
            if (foes[i].key == key) return;   // two labels, one counter: the first label's words
        f = &foes[nfoes++];
        memset(f, 0, sizeof *f);
        f->key = key, f->count = f->seen = -1;
        snprintf(f->label, sizeof f->label, "%s", base);
    }
    if (!f) return;
    if (!strcmp(suffix, "_Name")) snprintf(f->name, sizeof f->name, "%s", text);
    else snprintf(f->caption, sizeof f->caption, "%s", text);
}

static int foe_cmp(const void *a, const void *b) { return strcmp(((const Foe *)a)->label, ((const Foe *)b)->label); }

// The foe list from the game's messages, kept for the session. A caption read before its name (the label order of the
// file is a hash order) is matched in a second pass.
static void foes_make(uint64_t mgr) {
    FoeCtx fc = {mgr};
    nfoes = 0;
    int msgs = oot_messages("ActorMsg/Enemy.msbt", 1, foe_message, &fc, "the hall of foes stays empty");
    if (nfoes) oot_messages("ActorMsg/Enemy.msbt", 1, foe_message, &fc, "the hall of foes stays empty");
    qsort(foes, (size_t)nfoes, sizeof *foes, foe_cmp);
    foes_known = 1;
    rt_log("achievements: %d foes of the hall found in the game data, from %d messages of %s", nfoes, msgs,
           oot_messages_archive());
}

// ---- the looks
static int stat_steps(const StatDef *d) {
    int k = 0;
    while (k < ACH_STEPS && d->steps[k] > 0) k++;
    return k;
}

static int hall_count(void) {
    int n = 0;
    for (int i = 0; i < nfoes; i++) n += foes[i].got_at != 0;
    return n;
}

static int hall_threshold(int k) { return hall_steps[k] ? (int)hall_steps[k] : nfoes; }

// One look at the values (vals of the stats, counts of the foes; -1 unknown): unlocks a step reached in this look and
// the one before. retro: what it unlocks came with a newly loaded save (one event for all of it). Under the lock.
static int evaluate(const int64_t *vals, const int32_t *counts, int retro) {
    int unlocked = 0;
    int64_t at = now_s();
    char id[48];
    for (int i = 0; i < NSTATS; i++) {
        StatState *s = &stats[i];
        const StatDef *d = &stat_defs[i];
        if (vals[i] < 0) { s->pending = 0; continue; }
        s->seen = s->value, s->value = vals[i];
        unsigned pending = 0;
        for (int k = 0; k < stat_steps(d); k++) {
            if (s->got & 1u << k || vals[i] < d->steps[k]) continue;
            pending |= 1u << k;
            if (!(s->pending & 1u << k)) continue;   // the first look that reached it: wait for the next one
            s->got |= 1u << k, s->got_at[k] = at, unlocked++;
            snprintf(id, sizeof id, "s.%08x.%d", d->key, k + 1);
            store_line(id, at);
            rt_log("achievements: %s reached step %d of %d (%lld) at %lld%s", d->what, k + 1, stat_steps(d),
                   (long long)d->steps[k], (long long)vals[i], retro ? ", with the loaded save" : "");
            if (!retro) event_push(ACH_EVENT_STEP, i, k, vals[i]);
        }
        s->pending = pending;
    }
    for (int i = 0; counts && i < nfoes; i++) {
        Foe *f = &foes[i];
        if (counts[i] < 0) { f->pending = 0; continue; }
        f->seen = f->count, f->count = counts[i];
        if (f->got_at || counts[i] < 1) { f->pending = 0; continue; }
        if (!f->pending) { f->pending = 1; continue; }
        f->got_at = at, unlocked++;
        snprintf(id, sizeof id, "f.%08x", f->key);
        store_line(id, at);
        rt_log("achievements: a foe of the hall defeated for the first time: %s (%d of %d)%s", f->name[0] ? f->name : f->label,
               hall_count(), nfoes, retro ? ", with the loaded save" : "");
        if (!retro) event_push(ACH_EVENT_FOE, i, 0, counts[i]);
    }
    int have = hall_count();
    for (int k = 0; k < ACH_STEPS && nfoes; k++) {
        if (hall_got & 1u << k || have < hall_threshold(k)) continue;
        hall_got |= 1u << k, hall_at[k] = at, unlocked++;
        snprintf(id, sizeof id, "h.%d", k + 1);
        store_line(id, at);
        rt_log("achievements: the hall reached step %d of %d (%d foes)", k + 1, ACH_STEPS, hall_threshold(k));
        if (!retro) event_push(ACH_EVENT_HALL, 0, k, have);
    }
    return unlocked;
}

// ---- the thread
int ach_on(void) { return cfg_bool("REKARINA_ACHIEVEMENTS"); }

static int rot13(int c) {   // the stored names back: every letter moved 13 places
    if ((c >= 'a' && c <= 'm') || (c >= 'A' && c <= 'M')) return c + 13;
    if ((c >= 'n' && c <= 'z') || (c >= 'N' && c <= 'Z')) return c - 13;
    return c;
}

static void stat_init(void) {
    static int done;
    if (done) return;
    done = 1;
    for (int i = 0; i < NSTATS; i++) {   // the icon names back from their stored letters
        char *d = strdup(stat_defs[i].icon);
        if (!d) rt_fatal("achievements: out of memory");
        for (char *q = d; *q; q++) *q = (char)rot13(*q);
        stat_defs[i].icon = d;
        stats[i].value = stats[i].seen = -1;
    }
    for (char *q = icon_summary; *q; q++) *q = (char)rot13(*q);
    for (char *q = icon_hall; *q; q++) *q = (char)rot13(*q);
}

const char *ach_icon(int which) { return which == ACH_ICON_HALL ? icon_hall : icon_summary; }

// The game's art for the screen and the toast (oot_game_art.c): the textures, the icons of the stats, the hall and the
// summary, the faces. Once, on this thread.
static void art_load(void) {
    const char *names[NSTATS + 2];
    int n = 0;
    for (int i = 0; i < NSTATS; i++) {
        int dup = 0;
        for (int k = 0; k < n; k++) dup |= !strcmp(names[k], stat_defs[i].icon);
        if (!dup) names[n++] = stat_defs[i].icon;
    }
    names[n++] = icon_summary, names[n++] = icon_hall;
    game_art_load(names, n);
}

// The values the latest written save has, unlocked as what came with it (twice: a step needs two looks).
static void save_look(void) {
    uint64_t n = 0;
    uint8_t *d = save_latest(&n);
    if (!d || n < 0x30) { free(d); return; }
    Save s = {d, (size_t)n, save_records_end(d, (size_t)n)};
    int64_t vals[NSTATS];
    int found = 0;
    for (int i = 0; i < NSTATS; i++) {
        vals[i] = -1;
        found += save_value(&s, stat_defs[i].key, stat_defs[i].type->save_type, &vals[i]);
    }
    free(d);
    plat_mutex_lock(&lock);
    int got = evaluate(vals, NULL, 1);
    got += evaluate(vals, NULL, 1);
    plat_mutex_unlock(&lock);
    rt_log("achievements: the latest save holds %d of %d stats; %d unlocked from it", found, NSTATS, got);
}

// ---- the sounds: the game's own stream sounds (Sound/Resource/Stream/<name>.bwav), picked by the owner on
// 2026-11-30, their names kept with every letter moved 13 places like the icons'. A new step plays a short riddle
// jingle, a stat's last step (and the hall's) the heart jingle, a foe defeated the first time the quiet "song played
// right" chime. Decoded once when the store is opened, so a toast only starts a clip (host_sound.c).
enum { SND_STEP, SND_ALL, SND_FOE, NSOUNDS };
static const char *const sound_names[NSOUNDS] = {"OTZ_ErnqEvqqyr_Fznyy", "OTZ_UrnegTrg", "FR_Flf_BpnevanJvaqbj_Fhpprff00"};
static HostClip sounds[NSOUNDS];

static void sounds_load(void) {
    int ok = 0;
    for (int i = 0; i < NSOUNDS; i++) {
        char name[64], rel[128];
        snprintf(name, sizeof name, "%s", sound_names[i]);
        for (char *q = name; *q; q++) *q = (char)rot13(*q);
        snprintf(rel, sizeof rel, "Sound/Resource/Stream/%s.bwav", name);
        size_t n = 0;
        uint8_t *d = romfs_read_whole(rel, &n, "the achievement plays no sound");
        ok += d && host_clip_bwav(d, n, &sounds[i]);
        free(d);
    }
    rt_log("achievements: %d of %d sounds of the game ready", ok, NSOUNDS);
}

// The toast's sound for an event (the menu calls it when the toast appears); nothing while the setting is off.
void ach_sound(const AchEvent *e) {
    if (!cfg_bool("REKARINA_ACHIEVEMENT_SOUND")) return;
    int which = SND_STEP;
    if (e->kind == ACH_EVENT_FOE) which = SND_FOE;
    else if (e->kind == ACH_EVENT_HALL && e->step == ACH_STEPS - 1) which = SND_ALL;
    else if (e->kind == ACH_EVENT_STEP && e->index >= 0 && e->index < NSTATS && e->step == stat_steps(&stat_defs[e->index]) - 1)
        which = SND_ALL;
    if (sounds[which].pcm) host_sound_play(&sounds[which], 1.0f);
}

// REKARINA_ACHIEVEMENT_TEST=<seconds> (a test knob, no menu row): that long after the hero first comes into play, one
// toast of each kind from the real data (a stat's step and its last step, a foe, the hall, a loaded save's count),
// queued as unlocks are but neither stored nor logged as unlocks: the look and the sounds without playing for them.
static void test_toasts(uint64_t now_ms) {
    static uint64_t at;
    static int state;   // 0 not read, 1 waiting, 2 done
    if (state == 2) return;
    if (!state) {
        const char *e = cfg_get("REKARINA_ACHIEVEMENT_TEST");
        state = e && atof(e) > 0 ? 1 : 2;
        if (state == 1) at = now_ms + (uint64_t)(atof(e) * 1000);
        return;
    }
    if (now_ms < at) return;
    state = 2;
    plat_mutex_lock(&lock);
    int best = 1, found = -1;
    for (int i = 0; i < NSTATS; i++)
        if (stats[i].got) best = i;
    event_push(ACH_EVENT_STEP, best, 0, stat_defs[best].steps[0]);
    event_push(ACH_EVENT_STEP, best, stat_steps(&stat_defs[best]) - 1, stat_defs[best].steps[stat_steps(&stat_defs[best]) - 1]);
    for (int i = 0; i < nfoes && found < 0; i++)
        if (foes[i].got_at || foes[i].count > 0) found = i;
    if (nfoes) event_push(ACH_EVENT_FOE, found >= 0 ? found : 0, 0, 1);
    event_push(ACH_EVENT_HALL, 0, 0, 20);
    event_push(ACH_EVENT_LOADED, -1, 0, 5);
    plat_mutex_unlock(&lock);
    rt_log("achievements: test toasts queued (achievement_test): a step and a last step of %s, a foe, the hall, a load",
           stat_defs[best].what);
}

// ---- the foes' words for the menu's font atlas
// The atlas holds only the glyphs it is told of, and for Japanese, Korean and Chinese it is a system font cut to the
// menu's own words: a letter of a foe's name or caption that none of them used was drawn as "?" (2026-12-04: two
// syllables of a Korean foe's name in its toast; XARIM). Every foe's name and caption of the game's message archive (no
// counter check: a superset of the hall), read as soon as the RomFS is up, so the atlas made at the next loading screen
// holds them (ui/menu.cpp fonts_up). Only for those languages: the menu font's base ranges cover the others.
typedef struct {
    char *b;
    size_t n, cap;
    int k;
} Words;
static _Atomic(const char *) foe_words;   // set once, never freed

static void words_add(const char *label, const char *text, void *ctx) {
    Words *w = (Words *)ctx;
    size_t n = strlen(label), t = strlen(text);
    int name = n > 5 && !strcmp(label + n - 5, "_Name"), caption = n > 11 && !strcmp(label + n - 11, "_Caption_00");
    if ((!name && !caption) || strncmp(label, "Enemy", 5)) return;
    if (w->n + t + 2 > w->cap) {
        size_t c = w->cap ? w->cap : 16384;
        while (c < w->n + t + 2) c *= 2;
        char *b = realloc(w->b, c);
        if (!b) return;
        w->b = b, w->cap = c;
    }
    memcpy(w->b + w->n, text, t);
    w->n += t;
    w->b[w->n++] = '\n';
    w->b[w->n] = 0;
    w->k++;
}

static void words_load(void) {
    const char *lang = ov_language();
    if (!lang || (strcmp(lang, "ja") && strcmp(lang, "ko") && strncmp(lang, "zh", 2))) return;
    Words w = {0};
    oot_messages("ActorMsg/Enemy.msbt", 1, words_add, &w, "the menu font keeps the menu's own letters");
    if (w.b) atomic_store(&foe_words, w.b);
    rt_log("achievements: the letters of %d foe names and captions go into the menu font (%zu bytes)", w.k, w.n);
}

const char *ach_foe_words(void) { return atomic_load(&foe_words); }

static void ach_main(void *arg) {
    (void)arg;
    int said_off = 0, saved = 0, was_in_play = 0, loaded_got = 0;
    uint64_t mgr_seen = 0, loaded_until = 0;
    int64_t vals[NSTATS];
    int32_t counts[FOES_CAP];
    int art_done = 0;
    for (;; plat_sleep_ms(1000)) {
        if (!art_done) {   // the sounds and the art as soon as the RomFS is up: before the first map, the menu's first
                           // font atlas can then take the game's faces at the first loading screen (menu.cpp)
            uint64_t n = 0;
            if (romfs_read_part("Pack/ZsDic.pack.zs", 0, NULL, 0, &n) && n)
                art_done = 1, sounds_load(), art_load(), words_load();
        }
        if (!ach_on()) {
            if (!said_off) rt_log("achievements: off (achievements = 0); nothing is read");
            said_off = 1;
            continue;
        }
        if (!store_path[0]) {   // the profile folder is known once the game mounted its storage
            if (!fs_save_root()[0]) continue;
            snprintf(store_path, sizeof store_path, "%s/achievements.txt", rt_config()->profile);
            plat_mutex_lock(&lock);
            store_load();
            plat_mutex_unlock(&lock);
            int got, total;
            ach_totals(&got, &total);
            rt_log("achievements: %d unlocked so far (%s)", got, store_path);
        }
        if (!saved) saved = 1, save_look();
        char map[64];
        int child;
        int in_play = oot_place_current(map, sizeof map, &child) && oot_map_loading() != 1;
        uint64_t mgr = in_play ? oot_game_data() : 0;
        if (!mgr) { was_in_play = 0; continue; }
        // the first looks after a save was loaded (the hero comes into play): what the save brings is one event
        if (!was_in_play) loaded_until = plat_now_ms() + 3000, loaded_got = 0;
        was_in_play = 1;
        int retro = plat_now_ms() < loaded_until;
        test_toasts(plat_now_ms());
        if (mgr != mgr_seen) {   // (once a session: the manager is made at start) the records and the foes
            mgr_seen = mgr;
            int found = 0;
            for (int i = 0; i < NSTATS; i++) found += (stats[i].rec = gd_record(mgr, stat_defs[i].type, stat_defs[i].key)) != 0;
            rt_log("achievements: %d of %d stats found in the game data", found, NSTATS);
            plat_mutex_lock(&lock);
            if (!foes) foes = calloc(FOES_CAP, sizeof *foes);
            if (foes && !foes_known) {
                foes_make(mgr);
                store_load();   // the foes' lines of the store, now that the foes are known
            }
            for (int i = 0; i < nfoes; i++) foes[i].rec = gd_record(mgr, &GD_INT, foes[i].key);
            plat_mutex_unlock(&lock);
        }
        for (int i = 0; i < NSTATS; i++)
            if (!gd_value(stats[i].rec, stat_defs[i].type, &vals[i])) vals[i] = -1;
        int nf;
        plat_mutex_lock(&lock);
        nf = nfoes;
        plat_mutex_unlock(&lock);
        for (int i = 0; i < nf; i++) {
            int64_t v;
            counts[i] = gd_value(foes[i].rec, &GD_INT, &v) ? (int32_t)v : -1;
        }
        plat_mutex_lock(&lock);
        int got = evaluate(vals, counts, retro);
        if (retro) loaded_got += got;
        else if (loaded_got) {   // the loaded save's unlocks are all in: one event for them
            event_push(ACH_EVENT_LOADED, -1, 0, loaded_got);
            rt_log("achievements: %d unlocked with the loaded save", loaded_got);
            loaded_got = 0;
        }
        plat_mutex_unlock(&lock);
    }
}

void ach_init(void) {
    stat_init();
    if (!plat_thread_spawn(ach_main, NULL, "achievements", 0)) rt_log("achievements: cannot start the thread");
}

// ---- what the menu reads
int ach_stat_count(void) { return NSTATS; }

int ach_stat(int i, AchStat *out) {
    if (i < 0 || i >= NSTATS) return 0;
    plat_mutex_lock(&lock);
    const StatDef *d = &stat_defs[i];
    out->what = d->what, out->icon = d->icon, out->unit = d->unit, out->steps = stat_steps(d);
    out->name = d->name, out->desc = d->desc;
    memcpy(out->threshold, d->steps, sizeof out->threshold);
    out->value = stats[i].value, out->got = stats[i].got;
    memcpy(out->got_at, stats[i].got_at, sizeof out->got_at);
    plat_mutex_unlock(&lock);
    return 1;
}

int ach_foe_count(void) {
    plat_mutex_lock(&lock);
    int n = nfoes;
    plat_mutex_unlock(&lock);
    return n;
}

int ach_foe(int i, AchFoe *out) {
    plat_mutex_lock(&lock);
    int ok = i >= 0 && i < nfoes;
    if (ok) {
        const Foe *f = &foes[i];
        snprintf(out->name, sizeof out->name, "%s", f->name);
        snprintf(out->caption, sizeof out->caption, "%s", f->caption);
        out->count = f->count, out->got_at = f->got_at;
    }
    plat_mutex_unlock(&lock);
    return ok;
}

int ach_hall_steps(int64_t threshold[ACH_STEPS], unsigned *got, int64_t got_at[ACH_STEPS]) {
    plat_mutex_lock(&lock);
    for (int k = 0; k < ACH_STEPS; k++) threshold[k] = hall_threshold(k), got_at[k] = hall_at[k];
    *got = hall_got;
    int n = nfoes;
    plat_mutex_unlock(&lock);
    return n;
}

void ach_totals(int *got, int *total) {
    plat_mutex_lock(&lock);
    int g = 0, t = 0;
    for (int i = 0; i < NSTATS; i++) {
        t += stat_steps(&stat_defs[i]);
        for (int k = 0; k < ACH_STEPS; k++) g += (stats[i].got >> k) & 1;
    }
    t += nfoes + (nfoes ? ACH_STEPS : 0);
    g += hall_count();
    for (int k = 0; k < ACH_STEPS; k++) g += (hall_got >> k) & 1;
    plat_mutex_unlock(&lock);
    *got = g, *total = t;
}

// ---- --probe-achievements
int probe_achievements(void) {
    int fails = 0;
#define CHECK(c, what) do { if (!(c)) { fails++; fprintf(stderr, "FAIL achievements: %s\n", what); } } while (0)
    // the hash: two keys oot_warp.c reads by their known hashes
    CHECK(murmur3("PlayerStatus.Life") == 0x31ab5580u, "murmur3 of a known key (life)");
    CHECK(murmur3("Sequence_IsChildhood") == 0xcea220d3u, "murmur3 of a known key (childhood)");
    CHECK(murmur3("") == 0, "murmur3 of nothing");
    // the hall: one counter per statue, none twice
    CHECK(NHALL == 82, "the hall has 82 statues");
    for (int i = 0; i < NHALL; i++)
        for (int j = i + 1; j < NHALL; j++)
            CHECK(hall_keys[i] != hall_keys[j], "a statue's counter listed twice");
    CHECK(in_hall(0x56AA5977u) && !in_hall(0), "the hall's lookup");
    // a made-up save: header, an Int group, a UInt group, an Int64 group pointing into the data area
    uint8_t d[0x28 + 8 * 7 + 8] = {0};
    uint32_t recs[] = {0, 2, 0x04735978u, 0xfffffff6u, 0, 20, 0xE573F564u, 88104, 0, 22, 0xF7CB0EE2u, 0x28 + 8 * 7,
                       0, 30};
    memcpy(d + 0x28, recs, sizeof recs - 8);
    int64_t big = 600;
    memcpy(d + 0x28 + 8 * 7, &big, 8);
    Save s = {d, sizeof d, save_records_end(d, sizeof d)};
    int64_t v = 0;
    CHECK(s.end == 0x28 + 8 * 7, "the records end where the data area starts");
    CHECK(save_value(&s, 0x04735978u, 2, &v) && v == -10, "a signed 32-bit value");
    CHECK(save_value(&s, 0xE573F564u, 20, &v) && v == 88104, "an unsigned 32-bit value");
    CHECK(save_value(&s, 0xF7CB0EE2u, 22, &v) && v == 600, "a 64-bit value through its offset");
    CHECK(!save_value(&s, 0xF7CB0EE2u, 2, &v), "a key under another type is not taken");
    // two looks before a step counts; a retro look stores without an event
    stat_init();
    int64_t vals[NSTATS];
    for (int i = 0; i < NSTATS; i++) vals[i] = -1;
    vals[1] = 150;   // enemies: past the first step
    store_path[0] = 0;   // (no file: the lines are only logged as not written)
    CHECK(evaluate(vals, NULL, 0) == 0, "one look unlocks nothing");
    CHECK(evaluate(vals, NULL, 0) == 1 && (stats[1].got & 1), "the second look unlocks the first step");
    AchEvent e;
    CHECK(ach_event_pop(&e) && e.kind == ACH_EVENT_STEP && e.index == 1 && e.step == 0, "the unlock is an event");
    CHECK(!ach_event_pop(&e), "one event only");
    fprintf(stderr, "achievements: probe %s\n", fails ? "FAILED" : "passed");
    return fails != 0;
#undef CHECK
}
#endif
