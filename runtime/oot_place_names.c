// The place the hero is in, in the words of the player's own game, for the Discord status (discord_rpc.c); and any
// message file of the game's language for the other readers of the game's words (oot_messages: the achievements'
// foes, oot_achievements.c).
//
// The game names its places in a message file, LocationMsg/Location.msbt of the message archive of its language
// (Mals/<code>.Product.110.sarc.zs), whose labels are the maps' names without their age or state suffix: the map
// "<Place>_Child" is the label "<Place>". The archive is read from the player's dump once, the first time a name is
// asked, so no name of the game is in these sources, and the names come in the language the game is set to. A map the
// file has no label for (a boss's room, a scene of its own) gets no place: the status then gives the age alone.
//
// The archive is compressed with one of the game's zstd dictionaries (Pack/ZsDic.pack.zs, a SARC of them compressed
// without one), picked by the dictionary id the frame names. An MSBT is "MsgStdBn": sections LBL1 (a hash table of
// labels, each with its message's index) and TXT2 (the messages, UTF-8 or UTF-16 by the header's encoding byte).
#ifdef GAME_OOT
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zstd.h>

#include "fs.h"
#include "host.h"
#include "ov.h"
#include "platform/platform.h"

#define NAMES_CAP 96
static struct { char label[48]; char text[80]; } names[NAMES_CAP];
static int nnames = -1;   // -1 not read yet; 0 none (logged once)
static PlatMutex names_lock = PLAT_MUTEX_INIT;

static uint32_t u32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t u16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// The member `name` of a little-endian SARC: its bytes at *at, *size. 1 found.
static int sarc_find(const uint8_t *p, size_t n, const char *name, size_t *at, size_t *size) {
    if (n < 0x14 || memcmp(p, "SARC", 4)) return 0;
    uint32_t hdr = u16le(p + 4), data = u32le(p + 0xc);
    if (hdr + 0xc > n || memcmp(p + hdr, "SFAT", 4)) return 0;
    uint32_t count = u16le(p + hdr + 6), sfnt = hdr + 0xc + 0x10 * count;
    if (sfnt + 8 > n || memcmp(p + sfnt, "SFNT", 4)) return 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *node = p + hdr + 0xc + 0x10 * i;
        uint32_t attr = u32le(node + 4), start = u32le(node + 8), end = u32le(node + 12);
        size_t name_at = sfnt + 8 + (size_t)(attr & 0xffff) * 4;
        if (name_at >= n || data + (size_t)end > n || start > end) continue;
        if (!strncmp((const char *)p + name_at, name, n - name_at) && strlen(name) < n - name_at) {
            *at = data + start, *size = end - start;
            return 1;
        }
    }
    return 0;
}

// The decompressed bytes of a .zs file (malloc'd, *out_n), with the dictionary of Pack/ZsDic.pack.zs its frame names;
// keeps: what a missing file leaves undone, for the log.
static uint8_t *unzs(const uint8_t *in, size_t n, size_t *out_n, const char *keeps) {
    unsigned long long raw = ZSTD_getFrameContentSize(in, n);
    if (raw == ZSTD_CONTENTSIZE_ERROR || raw == ZSTD_CONTENTSIZE_UNKNOWN || raw > (64u << 20)) return NULL;
    uint8_t *out = malloc((size_t)raw + 1);
    if (!out) return NULL;
    unsigned want = ZSTD_getDictID_fromFrame(in, n);
    size_t got = 0;
    if (!want) {
        got = ZSTD_decompress(out, (size_t)raw, in, n);
    } else {
        size_t dn = 0;
        uint8_t *pack = romfs_read_whole("Pack/ZsDic.pack.zs", &dn, keeps);
        size_t dicts_n = 0;
        uint8_t *dicts = pack ? unzs(pack, dn, &dicts_n, keeps) : NULL;
        free(pack);
        got = (size_t)-1;
        // every member of the dictionaries' SARC whose id is the one the frame names
        if (dicts && dicts_n > 0x14 && !memcmp(dicts, "SARC", 4)) {
            uint32_t hdr = u16le(dicts + 4), data = u32le(dicts + 0xc), count = u16le(dicts + hdr + 6);
            for (uint32_t i = 0; i < count && ZSTD_isError(got); i++) {
                const uint8_t *node = dicts + hdr + 0xc + 0x10 * i;
                uint32_t start = u32le(node + 8), end = u32le(node + 12);
                if (data + (size_t)end > dicts_n || start >= end) continue;
                const void *dict = dicts + data + start;
                if (ZSTD_getDictID_fromDict(dict, end - start) != want) continue;
                ZSTD_DCtx *dc = ZSTD_createDCtx();
                if (dc) got = ZSTD_decompress_usingDict(dc, out, (size_t)raw, in, n, dict, end - start), ZSTD_freeDCtx(dc);
            }
        }
        free(dicts);
    }
    if (ZSTD_isError(got) || got != raw) return free(out), NULL;
    out[raw] = 0;
    *out_n = (size_t)raw;
    return out;
}

// unzs for the other host readers (romfs.c common_ui_overlay).
uint8_t *oot_unzs(const uint8_t *in, size_t n, size_t *out_n, const char *keeps) { return unzs(in, n, out_n, keeps); }

// The decompressed bytes of the .zs RomFS file rel handed to fn a piece at a time (fn(piece, n, its offset in the
// decompressed file, ctx); fn returns 1 for more, 2 when it has all it wants, 0 to give up), with the dictionary its
// frame names. The file is read a megabyte at
// a time (romfs_read_part), so a file of any size passes through about two megabytes of memory: the common texture
// archive of the game's interface is 65 MB packed and 244 MB unpacked (oot_game_art.c). 1 when the whole file went
// through fn or fn had all it wanted.
int oot_zs_stream(const char *rel, int (*fn)(const uint8_t *piece, size_t n, uint64_t at, void *ctx), void *ctx,
                  const char *keeps) {
    enum { IN_STEP = 1 << 20 };
    uint64_t total = 0;
    if (!romfs_read_part(rel, 0, NULL, 0, &total) || total < 16) {
        rt_log("RomFS: %s missing; %s", rel, keeps);
        return 0;
    }
    size_t in_cap = IN_STEP, out_cap = ZSTD_DStreamOutSize();
    uint8_t *in = malloc(in_cap), *out = malloc(out_cap), *dicts = NULL;
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    int ok = in && out && dc;
    uint64_t read = 0, at = 0;
    size_t step = (size_t)(total < in_cap ? total : in_cap);
    ok = ok && romfs_read_part(rel, 0, in, step, &total);
    read = step;
    unsigned want = ok ? ZSTD_getDictID_fromFrame(in, step) : 0;
    if (ok && want) {   // the dictionary the frame names, from the dictionaries' SARC (as unzs)
        size_t dn = 0, dicts_n = 0;
        uint8_t *pack = romfs_read_whole("Pack/ZsDic.pack.zs", &dn, keeps);
        dicts = pack ? unzs(pack, dn, &dicts_n, keeps) : NULL;
        free(pack);
        ok = 0;
        if (dicts && dicts_n > 0x14 && !memcmp(dicts, "SARC", 4)) {
            uint32_t hdr = u16le(dicts + 4), data = u32le(dicts + 0xc), count = u16le(dicts + hdr + 6);
            for (uint32_t i = 0; i < count && !ok; i++) {
                const uint8_t *node = dicts + hdr + 0xc + 0x10 * i;
                uint32_t start = u32le(node + 8), end = u32le(node + 12);
                if (data + (size_t)end > dicts_n || start >= end) continue;
                const void *dict = dicts + data + start;
                if (ZSTD_getDictID_fromDict(dict, end - start) == want)
                    ok = !ZSTD_isError(ZSTD_DCtx_loadDictionary(dc, dict, end - start));
            }
        }
    }
    ZSTD_inBuffer ib = {in, step, 0};
    size_t last = 1;
    int full = 0;   // the last call filled the output: more may come out before the next input
    while (ok) {
        if (ib.pos == ib.size && !full) {   // the next megabyte of the packed file
            if (read >= total) break;
            step = (size_t)(total - read < in_cap ? total - read : in_cap);
            if (!romfs_read_part(rel, read, in, step, &total)) { ok = 0; break; }
            read += step, ib.size = step, ib.pos = 0;
        }
        ZSTD_outBuffer ob = {out, out_cap, 0};
        last = ZSTD_decompressStream(dc, &ob, &ib);
        if (ZSTD_isError(last)) { ok = 0; break; }
        int more = ob.pos ? fn(out, ob.pos, at, ctx) : 1;
        at += ob.pos, full = ob.pos == out_cap;
        if (more == 2) { last = 0; break; }   // fn has what it wanted: the rest is not unpacked
        if (!more) { ok = 0; break; }
    }
    ok = ok && last == 0;   // the frame ended
    if (!ok) rt_log("RomFS: cannot unpack %s; %s", rel, keeps);
    ZSTD_freeDCtx(dc);
    free(in), free(out), free(dicts);
    return ok;
}

// A message's text into UTF-8, at most cap - 1 bytes: UTF-16LE (the BMP and surrogate pairs) or UTF-8 as the file's
// header says. The format's tags are left out: a tag opens with 0x0e, its group, its type and the byte count of its
// arguments (16 bits each) and those bytes; 0x0f, a group and a type close one. Line breaks stay when keep_breaks;
// the other control codes go.
static void msg_text(const uint8_t *p, size_t bytes, int utf16, int keep_breaks, char *out, size_t cap) {
    size_t o = 0, unit = utf16 ? 2 : 1;
    for (size_t i = 0; i + unit <= bytes && o + 5 < cap;) {
        uint32_t c = utf16 ? u16le(p + i) : p[i];
        if (c == 0) break;
        if (c == 0x0e) {   // a tag: group, type, size, then size bytes of arguments
            if (i + unit + 6 > bytes) break;
            i += unit + 6 + u16le(p + i + unit + 4);
            continue;
        }
        if (c == 0x0f) { i += unit + 4; continue; }   // a tag's end: group, type
        i += unit;
        if (c < 0x20) {
            if (c == '\n' && keep_breaks) out[o++] = '\n';
            continue;
        }
        if (!utf16) { out[o++] = (char)c; continue; }   // UTF-8 bytes as they are
        if (c >= 0xd800 && c < 0xdc00 && i + 2 <= bytes) {
            uint32_t lo = u16le(p + i);
            if (lo >= 0xdc00 && lo < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00), i += 2;
        }
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) out[o++] = (char)(0xc0 | c >> 6), out[o++] = (char)(0x80 | (c & 0x3f));
        else if (c < 0x10000)
            out[o++] = (char)(0xe0 | c >> 12), out[o++] = (char)(0x80 | ((c >> 6) & 0x3f)), out[o++] = (char)(0x80 | (c & 0x3f));
        else
            out[o++] = (char)(0xf0 | c >> 18), out[o++] = (char)(0x80 | ((c >> 12) & 0x3f)),
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3f)), out[o++] = (char)(0x80 | (c & 0x3f));
    }
    out[o] = 0;
}

typedef void (*MsgFn)(const char *label, const char *text, void *ctx);

// Every message of an MSBT: fn(label, text, ctx), the text in UTF-8 (msg_text). The count.
static int msbt_walk(const uint8_t *b, size_t n, int keep_breaks, MsgFn fn, void *ctx) {
    if (n < 0x20 || memcmp(b, "MsgStdBn", 8)) return 0;
    int utf16 = b[0x0c] == 1;
    uint32_t nsec = u16le(b + 0x0e);
    const uint8_t *lbl = NULL, *txt = NULL;
    size_t lbl_n = 0, txt_n = 0;
    for (size_t o = 0x20, s = 0; s < nsec && o + 0x10 <= n; s++) {
        uint32_t size = u32le(b + o + 4);
        if (o + 0x10 + (size_t)size > n) break;
        if (!memcmp(b + o, "LBL1", 4)) lbl = b + o + 0x10, lbl_n = size;
        if (!memcmp(b + o, "TXT2", 4)) txt = b + o + 0x10, txt_n = size;
        o += 0x10 + (((size_t)size + 15) & ~(size_t)15);
    }
    if (!lbl || !txt || lbl_n < 4 || txt_n < 4) return 0;
    uint32_t msgs = u32le(txt), slots = u32le(lbl);
    if ((size_t)msgs * 4 + 4 > txt_n || (size_t)slots * 8 + 4 > lbl_n) return 0;
    int k = 0;
    char label[256], text[1024];
    for (uint32_t s = 0; s < slots; s++) {
        uint32_t count = u32le(lbl + 4 + 8 * s), at = u32le(lbl + 8 + 8 * s);
        for (uint32_t j = 0; j < count && at < lbl_n; j++) {
            uint32_t len = lbl[at];
            if (at + 1 + len + 4 > lbl_n) break;
            uint32_t idx = u32le(lbl + at + 1 + len);
            if (idx < msgs) {
                uint32_t from = u32le(txt + 4 + 4 * idx), to = idx + 1 < msgs ? u32le(txt + 8 + 4 * idx) : (uint32_t)txt_n;
                if (from < to && to <= txt_n) {
                    memcpy(label, lbl + at + 1, len), label[len] = 0;
                    msg_text(txt + from, to - from, utf16, keep_breaks, text, sizeof text);
                    if (text[0]) fn(label, text, ctx), k++;
                }
            }
            at += 1 + len + 4;
        }
    }
    return k;
}

// The message archive's code for the game's language (ov_language: a Switch language code).
static const char *mals_code(void) {
    static const struct { const char *lang, *code; } map[] = {
        {"en-US", "USen"}, {"en-GB", "EUen"}, {"ja", "JPja"}, {"fr", "EUfr"}, {"fr-CA", "USfr"}, {"de", "EUde"},
        {"it", "EUit"}, {"es", "EUes"}, {"es-419", "USes"}, {"pt-BR", "USpt"}, {"nl", "EUnl"}, {"ru", "EUru"},
        {"zh-Hans", "CNzh"}, {"zh-Hant", "TWzh"}, {"ko", "KRko"}, {"pl", "EUpl"},
    };
    const char *lang = ov_language();
    for (size_t i = 0; lang && i < sizeof map / sizeof *map; i++)
        if (!strcmp(lang, map[i].lang)) return map[i].code;
    return "USen";
}

static void name_add(const char *label, const char *text, void *ctx) {
    (void)ctx;
    if (nnames >= NAMES_CAP || strlen(label) >= sizeof names[0].label) return;
    snprintf(names[nnames].label, sizeof names[0].label, "%s", label);
    snprintf(names[nnames].text, sizeof names[0].text, "%s", text);
    nnames++;
}

// Every message of member (a file of the message archive of the game's language, "LocationMsg/Location.msbt"):
// fn(label, text, ctx) with the text in UTF-8, its tags left out and, when keep_breaks, its line breaks kept. The
// archive is read from the player's dump each time. The count; 0 when the archive or the member is missing.
int oot_messages(const char *member, int keep_breaks, void (*fn)(const char *label, const char *text, void *ctx),
                 void *ctx, const char *keeps) {
    char rel[64];
    snprintf(rel, sizeof rel, "Mals/%s.Product.110.sarc.zs", mals_code());
    size_t n = 0, raw_n = 0, at = 0, size = 0;
    uint8_t *zs = romfs_read_whole(rel, &n, keeps);
    uint8_t *arc = zs ? unzs(zs, n, &raw_n, keeps) : NULL;
    free(zs);
    int k = arc && sarc_find(arc, raw_n, member, &at, &size) ? msbt_walk(arc + at, size, keep_breaks, fn, ctx) : 0;
    free(arc);
    return k;
}

// The archive's name for the log lines of its readers.
const char *oot_messages_archive(void) {
    static char rel[64];
    snprintf(rel, sizeof rel, "Mals/%s.Product.110.sarc.zs", mals_code());
    return rel;
}

static void names_load(void) {
    nnames = 0;
    oot_messages("LocationMsg/Location.msbt", 0, name_add, NULL, "the Discord status names no place");
    rt_log("discord: %d place names from the game's own messages (%s)%s", nnames, oot_messages_archive(),
           nnames ? "" : ": the status gives the age alone");
}

// The place of map (the game's "<Place>_Child" and the like) in the game's language into out: 1 found.
int oot_place_name(const char *map, char *out, size_t n) {
    plat_mutex_lock(&names_lock);
    if (nnames < 0) names_load();
    char base[48];
    size_t k = strcspn(map, "_");
    snprintf(base, sizeof base, "%.*s", (int)(k < sizeof base ? k : sizeof base - 1), map);
    int found = 0;
    for (int i = 0; i < nnames && !found; i++)
        if (!strcmp(names[i].label, base)) snprintf(out, n, "%s", names[i].text), found = 1;
    plat_mutex_unlock(&names_lock);
    return found;
}

int oot_place_current(char *map, size_t n, int *child);   // oot_warp.c
int oot_hero_life(int *life, int *max_life);              // oot_warp.c: in quarters of a heart

// A count of quarter hearts as whole hearts and a fraction: 13 -> "3¼", 3 -> "¾", 16 -> "4".
static void hearts_text(int quarters, char *out, size_t n) {
    static const char *const part[4] = {"", "\xc2\xbc", "\xc2\xbd", "\xc2\xbe"};   // ¼ ½ ¾
    if (quarters < 0) quarters = 0;
    if (quarters / 4 || !(quarters % 4)) snprintf(out, n, "%d%s", quarters / 4, part[quarters % 4]);
    else snprintf(out, n, "%s", part[quarters % 4]);
}

// The status: the first line "<place> - Child" / "<place> - Adult", or the age alone, and after a '\n' the second,
// the hero's hearts ("❤️ 3¾/4") when the game data gave them; 0 when the hero is not in play.
int oot_place_status(char *out, size_t n) {
    char map[64], place[80], hearts[48] = "";
    int child = -1, life, max_life;
    if (!oot_place_current(map, sizeof map, &child)) return 0;
    if (oot_hero_life(&life, &max_life)) {
        char now[16], most[16];
        hearts_text(life, now, sizeof now), hearts_text(max_life, most, sizeof most);
        snprintf(hearts, sizeof hearts, "\n\xe2\x9d\xa4\xef\xb8\x8f %s/%s", now, most);   // the red heart emoji
    }
    const char *age = child < 0 ? "" : child ? "Child" : "Adult";
    if (oot_place_name(map, place, sizeof place)) snprintf(out, n, "%s%s%s%s", place, age[0] ? " - " : "", age, hearts);
    else if (age[0]) snprintf(out, n, "%s%s", age, hearts);
    else return 0;
    return 1;
}
#endif
