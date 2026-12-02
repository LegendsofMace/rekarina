// The game's own interface art for the achievements (ui/achievements_page.cpp): a few textures of its menus, the item
// icons and its text faces, read from the player's dump on the achievements' thread. Nothing of it is in the sources:
// the names of the item icons come from oot_achievements.c, which keeps them with their letters moved.
//
// Textures. A BNTX holds an array of texture infos ("BRTI"), their names and the images (block-linear, as the GPU of
// the console reads them). The common archive of the game's interface (UI/Layout2Archive/Common...bntx.zs) is 244 MB
// unpacked; it is unpacked as a stream (oot_place_names.c oot_zs_stream) and only the bytes of the textures wanted
// are kept: its first megabytes are held until every info and name in them can be read (the images come after them),
// then each piece is copied into the textures it overlaps, and the stream stops once they are all in. An item icon is
// a BNTX of its own. An info (from its start): +0x16 the mip count, +0x1c the format, +0x24 width and height, +0x34
// the layout (block height log2 in its low bits), +0x50 the image bytes, +0x60 the offset of its name (16-bit length,
// then the characters; a '^' and what follows are a variant), +0x70 the offset of the array of its mips' offsets. The
// file's +0x24 holds the count, +0x28 the offset of the array of the infos' offsets. Formats used: 0x1d01 BC4 (a
// mask: white with its value as alpha) and 0x2d06 ASTC 4x4 sRGB (tex_astc.c astc_decode_ldr). The layout is the
// Switch 2's block linear: GOBs of 64 bytes by 8 rows whose 16-byte pieces go x5 y2 x4 y1 y0 (tex_deswizzle.c and
// tools/button_icons.py gob_offset), the block height halving for a surface lower than half a block (as the GPU does).
//
// Faces. A .bfotf is an OpenType (CFF) font after an 8-byte header; from its byte 4 on it is XORed with a 4-byte key,
// which the size in the header's second word gives away (tools/button_icons.py bfotf_decode). The game's font archives
// name the faces (Font2/Font*.bfarc: Normal and Special): its Russian text Clarimo UD PE Light and DemiBold, its
// default one Cetra Display Pro Regular and Medium.
#ifdef GAME_OOT
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "oot_game_art.h"
#include "platform/platform.h"
#include "tex.h"

int oot_zs_stream(const char *rel, int (*fn)(const uint8_t *piece, size_t n, uint64_t at, void *ctx), void *ctx,
                  const char *keeps);   // oot_place_names.c

static const char COMMON[] = "UI/Layout2Archive/Common.Product.100.Nin_Ounce_NVN2.bntx.zs";
static const char *const art_names[ART_N] = {
    "MenuHeader_00", "MenuHeaderSelect_00", "SystemBg_05", "SystemCaptionBg_00", "OptionSeparateMark_00",
    "DecoNoise_00", "ChallengeAttentionBg_00", "ChallengeAttentionBgDeco_00", "ChallengeAttentionBgSh_00",
};

static ArtImage arts[ART_N];
enum { ICONS_CAP = 24 };
static struct { char name[64]; ArtImage img; } icons[ICONS_CAP];
static int nicons;
static struct { uint8_t *otf; size_t n; } faces[FACE_SETS][FACE_N];
static int16_t *band_edge;
static _Atomic int state;

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

// ---- one BNTX as a stream: the wanted textures' bytes
enum { WANT_CAP = ART_N, HEAD_CAP = 64 << 20 };
typedef struct {
    const char *name;   // NULL: the file's first texture (an icon's file)
    ArtImage *out;
    uint64_t at, size, got;
    uint32_t fmt, w, h, bh;
    uint8_t *data;
} Want;
typedef struct {
    uint8_t *head;
    size_t head_n, head_cap;
    int parsed, n, done;
    Want want[WANT_CAP];
} Bntx;

static int name_is(const uint8_t *p, size_t len, const char *name) {
    size_t k = 0;
    while (k < len && p[k] != '^') k++;   // a variant's suffix
    return strlen(name) == k && !memcmp(p, name, k);
}

// The infos and names in the held bytes: 1 parsed (the wanted ones found or not), 0 more bytes needed, -1 not a BNTX.
static int bntx_parse(Bntx *b) {
    const uint8_t *d = b->head;
    size_t n = b->head_n;
    if (n < 0x30) return 0;
    if (memcmp(d, "BNTX", 4) || memcmp(d + 0x20, "Ounc", 4)) return -1;
    uint32_t count = u32(d + 0x24);
    uint64_t table = u64(d + 0x28);
    if (count > 200000) return -1;
    if (table + 8ull * count > n) return 0;
    for (uint32_t k = 0; k < count; k++) {
        uint64_t info = u64(d + table + 8ull * k);
        if (info + 0x78 > n) return 0;
        if (memcmp(d + info, "BRTI", 4)) return -1;
        uint64_t name_at = u64(d + info + 0x60), mips = u64(d + info + 0x70);
        if (name_at + 2 > n || mips + 8 > n) return 0;
        size_t len = u16(d + name_at);
        if (name_at + 2 + len > n) return 0;
        for (int w = 0; w < b->n; w++) {
            Want *t = &b->want[w];
            if (t->data || !(t->name ? name_is(d + name_at + 2, len, t->name) : k == 0)) continue;
            t->fmt = u32(d + info + 0x1c), t->w = u32(d + info + 0x24), t->h = u32(d + info + 0x28);
            t->bh = 1u << (u32(d + info + 0x34) & 7), t->size = u32(d + info + 0x50), t->at = u64(d + mips);
            if (t->size > (64u << 20) || !(t->data = malloc((size_t)t->size))) t->size = 0;
        }
    }
    return 1;
}

static void bntx_copy(Bntx *b, const uint8_t *p, size_t n, uint64_t at) {
    for (int w = 0; w < b->n; w++) {
        Want *t = &b->want[w];
        if (!t->data || at + n <= t->at || at >= t->at + t->size) continue;
        uint64_t from = at > t->at ? at : t->at, to = at + n < t->at + t->size ? at + n : t->at + t->size;
        memcpy(t->data + (from - t->at), p + (from - at), (size_t)(to - from));
        t->got += to - from;
    }
}

static int bntx_piece(const uint8_t *p, size_t n, uint64_t at, void *ctx) {
    Bntx *b = (Bntx *)ctx;
    if (!b->parsed) {   // the head: held until its infos and names can be read
        if (b->head_n + n > b->head_cap) {
            size_t cap = b->head_cap ? b->head_cap * 2 : (1u << 20);
            while (cap < b->head_n + n) cap *= 2;
            if (cap > HEAD_CAP) return 0;
            uint8_t *h = realloc(b->head, cap);
            if (!h) return 0;
            b->head = h, b->head_cap = cap;
        }
        memcpy(b->head + b->head_n, p, n);
        b->head_n += n;
        int r = bntx_parse(b);
        if (r < 0) return 0;
        if (!r) return 1;
        b->parsed = 1;
        bntx_copy(b, b->head, b->head_n, 0);   // images that start inside the held bytes
        free(b->head), b->head = NULL;
    } else {
        bntx_copy(b, p, n, at);
    }
    for (int w = 0; w < b->n; w++)
        if (b->want[w].data && b->want[w].got < b->want[w].size) return 1;
    return 2;   // every wanted image is in: the rest of the file is not unpacked
}

// ---- the images into RGBA
static uint64_t gob_off(uint32_t x, uint32_t y, uint32_t width_gobs, uint32_t bh) {
    uint64_t o = (uint64_t)(y / (8 * bh)) * 512 * bh * width_gobs + (uint64_t)(x / 64) * 512 * bh +
                 (uint64_t)((y % (8 * bh)) / 8) * 512 + ((x % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((x % 32) / 16) * 32 +
                 (y % 2) * 16 + (x % 16);
    return (o & ~0x60ull) | ((o & 0x20) << 1) | ((o & 0x40) >> 1);   // the Switch 2's GOB: bits 5 and 6 exchanged
}

static void bc4_block(const uint8_t *b, uint8_t v[16]) {
    int a0 = b[0], a1 = b[1], pal[8] = {a0, a1};
    for (int k = 2; k < 8; k++)
        pal[k] = a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1 + 3) / 7 : k < 6 ? ((6 - k) * a0 + (k - 1) * a1 + 2) / 5 : k == 6 ? 0 : 255;
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
    for (int k = 0; k < 16; k++) v[k] = (uint8_t)pal[(bits >> (3 * k)) & 7];
}

static int decode(const Want *t, ArtImage *out) {
    int astc = t->fmt == 0x2d06, bc4 = t->fmt == 0x1d01;
    if (!(astc || bc4) || !t->w || !t->h || t->w > 8192 || t->h > 8192 || t->got < t->size) return 0;
    uint32_t bw = (t->w + 3) / 4, bhgt = (t->h + 3) / 4, bpb = astc ? 16 : 8, gh = t->bh;
    while (gh > 1 && bhgt <= (gh / 2) * 8) gh /= 2;   // a surface lower than half a block: a lower block
    uint32_t wg = (bw * bpb + 63) / 64;
    uint8_t *lin = malloc((size_t)bw * bhgt * bpb), *rgba = malloc((size_t)t->w * t->h * 4);
    if (!lin || !rgba) return free(lin), free(rgba), 0;
    for (uint32_t y = 0; y < bhgt; y++)
        for (uint32_t x = 0; x < bw; x++) {
            uint64_t o = gob_off(x * bpb, y, wg, gh);
            uint8_t *dst = lin + ((size_t)y * bw + x) * bpb;
            if (o + bpb <= t->size) memcpy(dst, t->data + o, bpb);
            else memset(dst, 0, bpb);
        }
    if (astc) {
        astc_decode_ldr(lin, t->w, t->h, 4, 4, true, rgba);
    } else {
        for (uint32_t by = 0; by < bhgt; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                uint8_t v[16];
                bc4_block(lin + ((size_t)by * bw + bx) * 8, v);
                for (int k = 0; k < 16; k++) {
                    uint32_t x = bx * 4 + (k & 3), y = by * 4 + (k >> 2);
                    if (x >= t->w || y >= t->h) continue;
                    uint8_t *px = rgba + ((size_t)y * t->w + x) * 4;
                    px[0] = px[1] = px[2] = 255, px[3] = v[k];
                }
            }
    }
    free(lin);
    out->w = (int)t->w, out->h = (int)t->h, out->rgba = rgba;
    return 1;
}

static int load_bntx(const char *rel, const char *const *names, ArtImage **outs, int n) {
    Bntx b;
    memset(&b, 0, sizeof b);
    b.n = n;
    for (int i = 0; i < n; i++) b.want[i].name = names[i], b.want[i].out = outs[i];
    int ok = oot_zs_stream(rel, bntx_piece, &b, "the achievements draw without the game's art");
    int got = 0;
    for (int i = 0; i < n; i++) {
        if (ok && b.want[i].data) got += decode(&b.want[i], b.want[i].out);
        free(b.want[i].data);
    }
    free(b.head);
    return got;
}

// ---- the faces
typedef struct { uint8_t *d; size_t n, cap; } Blob;

static int blob_piece(const uint8_t *p, size_t n, uint64_t at, void *ctx) {
    Blob *b = (Blob *)ctx;
    (void)at;
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : (256u << 10);
        while (cap < b->n + n) cap *= 2;
        if (cap > (16u << 20)) return 0;
        uint8_t *d = realloc(b->d, cap);
        if (!d) return 0;
        b->d = d, b->cap = cap;
    }
    memcpy(b->d + b->n, p, n);
    b->n += n;
    return 1;
}

static int load_face(const char *file, int set, int face) {
    char rel[160];
    snprintf(rel, sizeof rel, "Font2/Scalable/%s.Nin_Ounce_NVN2.bfotf.zs", file);
    Blob b = {0};
    if (!oot_zs_stream(rel, blob_piece, &b, "the achievements use the menu's own face") || b.n < 16) return free(b.d), 0;
    uint8_t key[4], size_be[4];
    uint32_t size = (uint32_t)(b.n - 8);
    size_be[0] = (uint8_t)(size >> 24), size_be[1] = (uint8_t)(size >> 16), size_be[2] = (uint8_t)(size >> 8), size_be[3] = (uint8_t)size;
    for (int k = 0; k < 4; k++) key[k] = b.d[4 + k] ^ size_be[k];
    for (size_t k = 8; k < b.n; k++) b.d[k - 8] = b.d[k] ^ key[(k - 8) & 3];
    b.n -= 8;
    if (memcmp(b.d, "OTTO", 4)) {
        rt_log("achievements: %s is not an OpenType face after unscrambling; the menu's own face stays", file);
        return free(b.d), 0;
    }
    faces[set][face].otf = b.d, faces[set][face].n = b.n;
    return 1;
}

// ---- the whole set
int game_art_load(const char *const *icon_names, int n_icons) {
    uint64_t t0 = plat_now_ns();
    ArtImage *outs[ART_N];
    for (int i = 0; i < ART_N; i++) outs[i] = &arts[i];
    int got = load_bntx(COMMON, art_names, outs, ART_N);
    // the band's lower edge per column: its last row with alpha over half
    if (arts[ART_HEADER].rgba && (band_edge = malloc(sizeof *band_edge * (size_t)arts[ART_HEADER].w))) {
        const ArtImage *h = &arts[ART_HEADER];
        for (int x = 0; x < h->w; x++) {
            int e = 0;
            for (int y = h->h - 1; y >= 0 && !e; y--)
                if (h->rgba[((size_t)y * h->w + x) * 4 + 3] > 128) e = y;
            band_edge[x] = (int16_t)e;
        }
    }
    int icons_got = 0;
    for (int i = 0; i < n_icons && nicons < ICONS_CAP; i++) {
        char rel[160];
        snprintf(rel, sizeof rel, "UI/Tex/Icon/%s.bntx.zs", icon_names[i]);
        ArtImage *o = &icons[nicons].img;
        const char *first = NULL;
        if (load_bntx(rel, &first, &o, 1)) {
            snprintf(icons[nicons].name, sizeof icons[0].name, "%s", icon_names[i]);
            nicons++, icons_got++;
        }
    }
    // both sets: the menu's language picks one, and the default faces have no Cyrillic (a foe's name in Russian
    // takes the Russian ones after them)
    int faces_got = load_face("CetraDisplayPro-Regular", FACES_DEFAULT, FACE_TEXT) +
                    load_face("CetraDisplayPro-Medium", FACES_DEFAULT, FACE_TITLE) +
                    load_face("ClarimoUDPE-Light", FACES_RUSSIAN, FACE_TEXT) +
                    load_face("ClarimoUDPE-DemiBold", FACES_RUSSIAN, FACE_TITLE);
    rt_log("achievements: the game's art: %d of %d textures, %d of %d icons, %d faces, in %.0f ms", got, ART_N, icons_got,
           n_icons, faces_got, (plat_now_ns() - t0) / 1e6);
    atomic_store(&state, got == ART_N ? 1 : -1);
    return got == ART_N;
}

int game_art_state(void) { return atomic_load(&state); }
const ArtImage *game_art(int id) { return atomic_load(&state) == 1 && id >= 0 && id < ART_N ? &arts[id] : NULL; }

const ArtImage *game_art_icon(const char *name) {
    if (atomic_load(&state) == 0 || !name) return NULL;
    for (int i = 0; i < nicons; i++)
        if (!strcmp(icons[i].name, name)) return &icons[i].img;
    return NULL;
}

const uint8_t *game_art_face(int face, int set, size_t *n) {
    if (atomic_load(&state) == 0 || face < 0 || face >= FACE_N || set < 0 || set >= FACE_SETS) return NULL;
    *n = faces[set][face].n;
    return faces[set][face].otf;
}

const int16_t *game_art_band_edge(void) { return atomic_load(&state) == 1 ? band_edge : NULL; }

#endif
