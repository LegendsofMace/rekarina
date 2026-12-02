// The voice language apart from the text language (OoT): REKARINA_VOICE_LANG (game, en, ja, de, fr, it, es, es-419,
// pt-BR, fr-CA; read at start).
//
// The game speaks in the language of its text: its voice files carry a language code in their names, Voice/Resource/
// <code>_EventFlowMsg-*.bars.zs with Voice/Resource/Stream/<code>_EventFlowMsg-*.bwav, and the companion's lines
// Sound/Resource/NV_<code>_*.bars.zs (code USen, JPja, EUde, EUfr, EUit, EUes, USes, USpt; USfr holds a few). With the
// setting, romfs.c (romfs_open, romfs_entry_type) serves the chosen language's file in place of a voice file the game
// asks for, when that language has one of the same name; text, menus and everything else stay in the game's language.
// The archives (.bars) are not served that way: an archive's entries carry the language in their names
// ("USen_EventFlowMsg-..._Text_000_b", "NV_USen_Custom_Saria_Sad00") and are found by the CRC-32 of the name, held in the
// archive's sorted table and in each entry's AMTA (+0x28). An archive of the chosen language had no entry under the
// names the game looked for, the game started no voice stream at all, and with voice_lang = ja the forest's great tree
// said nothing (2.0.7-rc.9, the owner, and Koe on rc.7; added on 2026-11-20 without the voices being listened to). So
// romfs.c (voice_overlays) serves, in place of each archive of another language, the chosen language's archive with its
// entries renamed to that language (voice_lang_bars_rename), and the streams the entries name are served by path as
// before: the game asks for USen_..._b.bwav and gets the JPja file of the same name.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"

// fallback: the code the game takes where the chosen one has no file. Canadian French is the game's partial set: its
// VoiceSettingInfo maps USfr to EUfr (AltLanguageMapping) with 22 lines of its own (PartialReplace_USfr); the RomFS
// holds a USfr archive for each scene whose entries are EUfr's, 21 USfr streams and no USfr companion archive.
static const struct { const char *setting, *code, *fallback; } VOICES[] = {
    {"en", "USen", NULL}, {"ja", "JPja", NULL}, {"de", "EUde", NULL}, {"fr", "EUfr", NULL}, {"it", "EUit", NULL},
    {"es", "EUes", NULL}, {"es-419", "USes", NULL}, {"pt-BR", "USpt", NULL}, {"fr-CA", "USfr", "EUfr"},
};
// Every language code a file name may carry (the game's region and language codes).
static const char *const CODES[] = {"USen", "EUen", "JPja", "EUde", "EUfr", "EUit", "EUes", "USes", "USpt", "USfr",
                                    "EUnl", "EUru", "EUpt", "KRko", "CNzh", "TWzh", "EUpl"};

static const char *voice;      // the chosen language's code, NULL to follow the game's (voice_lang_init)
static const char *voice_fb;   // the code where the chosen one has no file (VOICES), NULL for none

void voice_lang_init(void) {
    const char *v = cfg_value("REKARINA_VOICE_LANG");
    for (size_t i = 0; v && i < sizeof VOICES / sizeof *VOICES; i++)
        if (!strcmp(v, VOICES[i].setting)) voice = VOICES[i].code, voice_fb = VOICES[i].fallback;
    if (voice) rt_log("voice: the game speaks %s (%s files) whatever its text language (voice_lang)", v, voice);
    else if (v && *v && strcmp(v, "game")) rt_log("voice: voice_lang = %s is not one of the voices; the game's language speaks", v);
}

static int bars_served;   // romfs.c served the renamed archives (voice_lang_bars_served): archives keep their paths
const char *voice_lang_code(void) { return voice; }
void voice_lang_bars_served(void) { bars_served = 1; }

// p with its language code changed to the voice language's when p is a voice file (under Voice/ or Sound/, the code
// starting its leaf name or following "NV_", then '_'), into buf; NULL when the setting is off or p is not one. The
// caller serves the result only when the RomFS has it. Once the renamed archives are served, an archive (.bars) is
// served under its own path (its overlay).
const char *voice_lang_path(const char *p, char *buf, size_t n) {
    size_t len = strlen(p);
    if (bars_served && ((len > 8 && !strcmp(p + len - 8, ".bars.zs")) || (len > 5 && !strcmp(p + len - 5, ".bars"))))
        return NULL;
    return voice_lang_twin(p, buf, n);
}

static const char *twin_in(const char *p, char *buf, size_t n, const char *want);
const char *voice_lang_twin(const char *p, char *buf, size_t n) { return twin_in(p, buf, n, voice); }
// Only for a file of another language than the chosen one: with the game's text language the chosen voice's, the game
// keeps its own files (the game itself in Canadian French takes EUfr's where USfr has none).
const char *voice_lang_twin_fallback(const char *p, char *buf, size_t n) {
    return voice_fb && twin_in(p, buf, n, voice) ? twin_in(p, buf, n, voice_fb) : NULL;
}
const char *voice_lang_path_fallback(const char *p, char *buf, size_t n) {
    size_t len = strlen(p);
    if (bars_served && ((len > 8 && !strcmp(p + len - 8, ".bars.zs")) || (len > 5 && !strcmp(p + len - 5, ".bars"))))
        return NULL;
    return voice_lang_twin_fallback(p, buf, n);
}

static const char *twin_in(const char *p, char *buf, size_t n, const char *want) {
    if (!want || (strncmp(p, "Voice/", 6) && strncmp(p, "Sound/", 6))) return NULL;
    const char *leaf = strrchr(p, '/');
    leaf = leaf ? leaf + 1 : p;
    const char *at = !strncmp(leaf, "NV_", 3) ? leaf + 3 : leaf;
    if (strlen(at) < 5 || at[4] != '_' || !strncmp(at, want, 4)) return NULL;
    size_t k = 0;
    while (k < sizeof CODES / sizeof *CODES && strncmp(at, CODES[k], 4)) k++;
    if (k == sizeof CODES / sizeof *CODES || strlen(p) >= n) return NULL;
    memcpy(buf, p, strlen(p) + 1);
    memcpy(buf + (at - p), want, 4);
    return buf;
}

static uint32_t crc32_str(const char *s, size_t n) {
    uint32_t c = ~0u;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint8_t)s[i];
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
static uint32_t r32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void w32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i);
}
typedef struct { uint32_t hash, amta, bwav; } BarsEntry;
static int by_hash(const void *a, const void *b) {
    uint32_t x = ((const BarsEntry *)a)->hash, y = ((const BarsEntry *)b)->hash;
    return x < y ? -1 : x > y;
}

// A BARS (magic, size, BOM, version, count at +0xc; the count's CRC-32s sorted from +0x10; then an {AMTA, BWAV} offset
// pair each): its count, 0 when raw[0..n) is not one.
static uint32_t bars_count(const uint8_t *raw, size_t n) {
    if (n < 0x10 || memcmp(raw, "BARS", 4)) return 0;
    uint32_t count = r32(raw + 0xc);
    return count && count <= 65536 && 0x10 + (uint64_t)count * 12 <= n ? count : 0;
}
static int is_code(const uint8_t *c) {
    for (size_t k = 0; k < sizeof CODES / sizeof *CODES; k++)
        if (!memcmp(c, CODES[k], 4)) return 1;
    return 0;
}
// Entry i's name: the NUL-terminated string in its AMTA whose CRC-32 is the AMTA's (+0x28) and that holds a language
// code where a code stands (its start, or after "NV_"), with *len its length and *code where the code stands; NULL when
// it has none (an entry without a language), -2 cast when the entry is not an AMTA.
#define BAD_ENTRY ((uint8_t *)-2)
static uint8_t *entry_name(uint8_t *raw, size_t n, uint32_t count, uint32_t i, size_t *len, uint8_t **code) {
    uint64_t am = r32(raw + 0x10 + 4ull * count + 8ull * i);
    if (am + 0x2c > n || memcmp(raw + am, "AMTA", 4)) return BAD_ENTRY;
    uint32_t size = r32(raw + am + 8);
    if (am + size > n || size < 0x2c) return BAD_ENTRY;
    uint32_t h = r32(raw + am + 0x28);
    for (uint64_t at = am + 0x2c; at + 8 < am + size; at++) {
        uint8_t *s = raw + at, *c = !memcmp(s, "NV_", 3) ? s + 3 : s;
        if (!is_code(c) || c[4] != '_') continue;
        size_t l = 0;
        while (at + l < am + size && s[l]) l++;
        if (at + l >= am + size || crc32_str((const char *)s, l) != h) continue;
        *len = l, *code = c;
        return s;
    }
    return NULL;
}

// raw[0..n), a decompressed BARS of the chosen language, with each entry's name given the language code the game looks
// for: the code the same line carries in the archive it replaces, orig[0..on) (the name with the code left out alike;
// the game's Canadian French archives name most lines EUfr_ and its own few USfr_), else code (the replaced file's).
// Each renamed name's 4 letters, its AMTA's CRC-32 and the table's are written and the table sorted again. Entries
// without a code, or already in the one looked for, stay. The entries renamed, -1 when raw is not such an archive.
int voice_lang_bars_rename(unsigned char *raw, size_t n, const char *code, unsigned char *orig, size_t on) {
    uint32_t count = bars_count(raw, n);
    if (!voice || !code || strlen(code) != 4 || !count) return -1;
    // the replaced archive's names: where each holds its code, and what follows the code
    uint32_t ocount = orig ? bars_count(orig, on) : 0;
    struct { const uint8_t *code, *rest; size_t pre, rest_n; } *names = ocount ? malloc(sizeof *names * ocount) : NULL;
    uint32_t nn = 0;
    for (uint32_t i = 0; names && i < ocount; i++) {
        size_t len;
        uint8_t *c, *s = entry_name(orig, on, ocount, i, &len, &c);
        if (!s || s == BAD_ENTRY) continue;
        names[nn].code = c, names[nn].pre = (size_t)(c - s), names[nn].rest = c + 4, names[nn].rest_n = len - (size_t)(c + 4 - s);
        nn++;
    }
    BarsEntry *e = malloc(sizeof *e * count);
    if (!e) { free(names); return -1; }
    int renamed = 0;
    for (uint32_t i = 0; i < count; i++) {
        e[i].hash = r32(raw + 0x10 + 4 * i);
        e[i].amta = r32(raw + 0x10 + 4 * count + 8 * i), e[i].bwav = r32(raw + 0x10 + 4 * count + 8 * i + 4);
        size_t len;
        uint8_t *c, *s = entry_name(raw, n, count, i, &len, &c);
        if (s == BAD_ENTRY) { free(e); free(names); return -1; }
        if (!s) continue;
        const uint8_t *to = (const uint8_t *)code;
        size_t pre = (size_t)(c - s), rest_n = len - (size_t)(c + 4 - s);
        for (uint32_t k = 0; k < nn; k++)
            if (names[k].pre == pre && names[k].rest_n == rest_n && !memcmp(names[k].rest, c + 4, rest_n)) {
                to = names[k].code;
                break;
            }
        if (!memcmp(c, to, 4)) continue;   // already the name the game looks for
        uint32_t h = r32(raw + e[i].amta + 0x28);
        memcpy(c, to, 4);
        uint32_t nh = crc32_str((const char *)s, len);
        w32(raw + e[i].amta + 0x28, nh);
        if (e[i].hash == h) e[i].hash = nh;
        renamed++;
    }
    qsort(e, count, sizeof *e, by_hash);
    for (uint32_t i = 0; i < count; i++) {
        w32(raw + 0x10 + 4 * i, e[i].hash);
        w32(raw + 0x10 + 4 * count + 8 * i, e[i].amta), w32(raw + 0x10 + 4 * count + 8 * i + 4, e[i].bwav);
    }
    free(e);
    free(names);
    return renamed;
}

// ---- the renamed archives' bytes: the .zs frame unpacked with its dictionary (one of Pack/ZsDic.pack.zs, a SARC
// compressed without one), renamed, packed again with the same dictionary
#include <zstd.h>
enum { DICS = 8 };
static struct { unsigned id; ZSTD_DDict *dd; ZSTD_CDict *cd; const uint8_t *at; size_t n; } dics[DICS];
static int ndics = -1;
static uint8_t *dic_raw;

static void dics_load(const void *pack, size_t pn) {
    ndics = 0;
    unsigned long long rn = ZSTD_getFrameContentSize(pack, pn);
    if (rn == ZSTD_CONTENTSIZE_UNKNOWN || rn == ZSTD_CONTENTSIZE_ERROR || rn > (64u << 20) || !(dic_raw = malloc((size_t)rn)) ||
        ZSTD_decompress(dic_raw, (size_t)rn, pack, pn) != rn || rn < 0x14 || memcmp(dic_raw, "SARC", 4))
        return;
    uint16_t head, count;
    memcpy(&head, dic_raw + 4, 2);
    uint32_t data = r32(dic_raw + 12);
    if (head + 12u > rn || memcmp(dic_raw + head, "SFAT", 4)) return;
    memcpy(&count, dic_raw + head + 6, 2);
    for (unsigned i = 0; i < count && ndics < DICS; i++) {
        size_t e = head + 12 + (size_t)i * 16;
        if (e + 16 > rn) break;
        uint32_t lo = r32(dic_raw + e + 8), hi = r32(dic_raw + e + 12);
        if (lo > hi || data + (uint64_t)hi > rn) continue;
        ZSTD_DDict *dd = ZSTD_createDDict(dic_raw + data + lo, hi - lo);
        if (!dd) continue;
        dics[ndics].id = ZSTD_getDictID_fromDDict(dd), dics[ndics].dd = dd, dics[ndics].cd = NULL;
        dics[ndics].at = dic_raw + data + lo, dics[ndics].n = hi - lo;
        ndics++;
    }
}

// The .zs frame zs[0..n) unpacked with its dictionary (malloc'd; *d the dictionary's slot, ndics for none), NULL when
// it cannot be.
static uint8_t *unpack(const void *zs, size_t n, size_t *rn_out, int *d_out) {
    unsigned id = ZSTD_getDictID_fromFrame(zs, n);
    int d = 0;
    while (d < ndics && dics[d].id != id) d++;
    unsigned long long rn = ZSTD_getFrameContentSize(zs, n);
    if ((id && d == ndics) || rn == ZSTD_CONTENTSIZE_UNKNOWN || rn == ZSTD_CONTENTSIZE_ERROR || rn > (64u << 20)) return NULL;
    uint8_t *raw = malloc((size_t)rn ? (size_t)rn : 1);
    ZSTD_DCtx *dc = raw ? ZSTD_createDCtx() : NULL;
    size_t got = !dc ? 0 : id ? ZSTD_decompress_usingDDict(dc, raw, (size_t)rn, zs, n, dics[d].dd) : ZSTD_decompressDCtx(dc, raw, (size_t)rn, zs, n);
    ZSTD_freeDCtx(dc);
    if (!dc || ZSTD_isError(got) || got != rn) {
        free(raw);
        return NULL;
    }
    *rn_out = (size_t)rn, *d_out = id ? d : ndics;
    return raw;
}

// The .zs frame zs[0..n) of an archive of the chosen language, its entries renamed for the archive it replaces (the
// frame orig[0..on), NULL when unread: every name then takes code), as a new frame (malloc'd into *out); the entries
// renamed, 0 when none, -1 when it cannot be unpacked or packed.
int voice_lang_bars_build(const void *zs, size_t n, const void *orig, size_t on, const void *zsdic_pack, size_t dn,
                          const char *code, void **out, size_t *out_n) {
    *out = NULL;
    if (ndics < 0) dics_load(zsdic_pack, dn);
    size_t rn = 0, orn = 0;
    int d = 0, od = 0;
    uint8_t *raw = unpack(zs, n, &rn, &d), *oraw = orig ? unpack(orig, on, &orn, &od) : NULL;
    int renamed = raw ? voice_lang_bars_rename(raw, rn, code, oraw, orn) : -1;
    free(oraw);
    unsigned id = d < ndics ? dics[d].id : 0;
    if (renamed <= 0) {
        free(raw);
        return renamed;
    }
    if (id && !dics[d].cd) dics[d].cd = ZSTD_createCDict(dics[d].at, dics[d].n, 3);
    size_t cap = ZSTD_compressBound((size_t)rn), zn = 0;
    void *z = malloc(cap);
    ZSTD_CCtx *cc = z ? ZSTD_createCCtx() : NULL;
    if (cc) zn = id ? (dics[d].cd ? ZSTD_compress_usingCDict(cc, z, cap, raw, (size_t)rn, dics[d].cd) : 0)
                    : ZSTD_compressCCtx(cc, z, cap, raw, (size_t)rn, 3);
    ZSTD_freeCCtx(cc);
    free(raw);
    if (!zn || ZSTD_isError(zn)) {
        free(z);
        return -1;
    }
    *out = z, *out_n = zn;
    return renamed;
}
