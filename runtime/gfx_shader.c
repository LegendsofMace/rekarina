// Shader service client: turns an NVN program (control section, code, c1 constants and the
// translator's answers) into SPIR-V plus reflection through `totk_xlate.exe --serve` children, started lazily with
// pipes and kept for the life of the process (a pool: REKARINA_XLATE_PROCS at run time, more for the boot prewarm).
// Results are cached in memory and on disk (shader-cache/<k>/<key>.spv and <key>.res.json next to rekarina.exe, <k>
// the key's first two hex digits: section "loose files"), so a shader is translated once per machine and translator.
//
// Keys. The code hash is sha256 over stage (u32), the 0x880-byte control section, code_size (u64), the code, the c1
// length (u32) and bytes. Per code hash and translator the cache holds a use mask (<sha256("TKSU", xlate id, code
// hash)>.use): the texture/image slots the translator queried (.res.json tex_queried, img_queried), the vertex
// attributes a VS declares and the colour targets an FS declares (SPIR-V Locations). The input id is sha256 over "TKSI",
// IN_VERSION, the code hash and the answers with everything outside the mask zeroed (fixed little-endian layout), so
// stale bindings in slots the shader never reads do not make new ids; it does not depend on the translator. The cache
// key is sha256 over "TKSK", KEY_VERSION, the translator identity and the input id. A code hash without a known mask is
// translated under a provisional key ("TKSP", full answers); its files are renamed to the cache key and the mask stored.
//
// Translator identity: build/xlate/totk_xlate.id, sha256 hex that tools/build_xlate.py writes over the sources it
// builds from (Program.cs, the csproj, the patches, the vendor tree); without it the sha256 of the exe. REKARINA_XLATE_ID
// (64 hex digits) overrides it. A translator change therefore changes every cache key without a hand-made KEY_VERSION
// bump; KEY_VERSION is for changes on this side (key layout, how the output is used).
//
// Pack and store: tools/pack_shader_cache.py folds what was translated into <cache>/shader-cache.pack (section "cache
// pack"); the installer runs it after preparing the shaders. The pack is read-only here. New translations go into the
// store, one file this process appends to (section "the store"), and the tool folds that in too. The loose files of
// versions before it (.spv, .res.json, .use, in/*.in, four per shader) are read and folded in as well, and written
// when the store cannot be (a second process on the folder). Every read looks in the pack, then the store, then for
// a loose file.
//
// Stored inputs: every translation also writes <cache>/in/<k>/<input id>.in (magic "TKSI"; stage, the full answers, the
// control section, the code up to its length, c1), so a pipeline key record (vk_pipeline.c), which names its shaders by
// input id, can be translated again under a new translator without guest memory (gfx_shader_load_input,
// gfx_shader_prewarm).
//
// Reflection: every shader that enters the cache has its .res.json parsed into GfxShaderRes arrays and its SPIR-V
// scanned for interface Locations and the workgroup size (gfx.h accessors at the end of the file).
//
// Provenance: the c2 handle ranges of handle_slot are those of MacNativeGames' totk_xlate Service.cs (MIT).
// The code layout the translator sees (graphics: code[0x30..], compute: code[0..]; c1 = code[c1..length]
// with c1 and length at control+0x700) follows tools/shader_census.py, itself MacNativeGames' totk shader tooling (MIT).
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zstd.h>

#include "hw_policy.h"
#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_ctl.h"
#include "prep.h"
#include "platform/platform.h"

#define CONTROL_SIZE 0x880
#define CODE_SKIP 0x30                                     // graphics code starts after the first 0x30 bytes of the program
#define BUCKETS 4096
#define LINE_MAX_LEN 4096
#define KEY_VERSION 4                                      // in every cache key; bump when the key layout or the use of the
                                                           // output changes here (4: translator identity, input ids);
                                                           // translator changes are covered by its identity
#define IN_VERSION 1                                       // in every input id and .in file: bump when the answers layout
                                                           // or the program hash changes (drops every stored input)
#define USE_MAGIC 0x4d554b54u                              // "TKUM", .use files
#define USE_VERSION 1
#define IN_MAGIC 0x49534b54u                               // "TKSI", .in files
#define MAX_SVC 32                                         // translator processes

typedef struct {                                           // which answers a shader's translation depends on
    uint32_t slots;                                        // tex_type, img_type, img_format of these c2 slots
    uint32_t attrs;                                        // attr_type (VS input Locations)
    uint32_t fouts;                                        // frag_out_type (FS output Locations)
} UseMask;

typedef struct UseEnt {                                    // code hash -> use mask; known 0 caches a disk miss
    struct UseEnt *next;
    uint8_t code_hash[32];
    int known;
    UseMask m;
} UseEnt;

struct GfxShader {
    struct GfxShader *next;
    uint8_t key[32];
    uint8_t iid[32];                                       // input id (see the keys at the top)
    uint32_t *spirv;               // NULL while parked (gfx_shader_spirv unpacks zcode)
    uint8_t *zcode;                // the words packed with zstd, made at the first parking and kept
    uint32_t zsize;
    volatile int32_t pins;         // readers of spirv (gfx_shader_spirv); PARK_BUSY while it is being parked
    volatile uint32_t code_used;   // park_now_s of the last reader, 0 never
    uint8_t parkable;              // in the memory cache (mem_insert): never freed in a game run
    uint8_t dbg;                   // DEBUG-UVDEBUG: the module was patched to write (u, v, alpha)
    uint64_t words;
    char *reflection;                                      // the service's .res.json text, parsed into the fields below
    uint64_t reflection_size;
    // Reflection (reflect(), once per shader before it enters the cache)
    int stage;                                             // GFX_STAGE_*
    GfxShaderRes *res[GFX_RES_KINDS];
    int nres[GFX_RES_KINDS];
    uint32_t in_mask, out_mask;                            // user Locations of Input / Output variables
    GfxShaderIo in[32], out[32];
    uint32_t local[3];
    uint8_t mesh_prim;                                     // a mesh shader's output: 1 points, 2 lines, 3 triangles, 0 other
    uint32_t mvprev_banks;                                // .res.json "mvprev_banks" (patch 0015), 0 none
    // Skinning matrix palette (reflect_palette, REKARINA_SKIN_MOTION=1 only): stride in bytes (48 or 64; 0 none),
    // storage flag, bank/slot, and input Location masks for integer and raw-bit joint indices.
    uint8_t pal_stride, pal_storage;
    int16_t pal_slot;
    uint32_t pal_joints, pal_raw_joints;
    // DEBUG-DEPTHNDC (REKARINA_DEPTH_NDC=shader, ndc_twin_make): ndc_done, this is a twin whose module converts the depth;
    // ndc_twin, the twin of this shader, where its module could be converted
    uint8_t ndc_done;
    struct GfxShader *ndc_twin;
    // DEBUG-SHADOWCLAMP (REKARINA_SHADOW_CLAMP=shader, gfx_shader_near_twin): near_twin[c], the twin of this shader whose
    // module holds the depth at the near plane itself (c 1: and converts the depth as an ndc twin does), made at the
    // first draw that asks for it; near_tried[c]: asked for once (a module that could not be patched is not tried again)
    struct GfxShader *near_twin[2];
    uint8_t near_tried[2];
#ifdef GAME_OOT
    struct GfxShader *dof_variant[2];
    unsigned dof_checked;
#endif
    // Arrays from the texture pool (gfx.h GFX_POOL_SET): their translator bindings and GFX_POOL_* kinds, which the
    // reflection leaves out of res[]; pool_mask: the kinds patch_pool_arrays moved to the pool set.
    uint16_t pool_bind[8];
    uint8_t pool_kind[8];
    int npool;
    uint32_t pool_mask;
    // GFX_STAGE_MSC (.res.json "mesh": {"as_compute": ...}): the emulation buffer's vertex layout, and its vertex shader
    uint32_t emu_vec4s, emu_max, emu_nloc;
    uint8_t emu_loc[32];
    const GfxShader *emu_vs;
};

static PlatMutex cache_lock = PLAT_MUTEX_INIT;                  // memory cache
static GfxShader *buckets[BUCKETS];
static UseEnt *use_buckets[BUCKETS];                       // under cache_lock
static volatile int64_t n_requests, n_hits, n_failures, n_keys, n_xlated;   // n_keys: memory cache entries

typedef struct {                                           // one translator child
    PlatChild *child;                                      // NULL: not started
    int busy;                                              // a request owns it (under S.lock)
    size_t in_len;
    char inbuf[LINE_MAX_LEN * 2];
} Svc;

static struct {
    PlatMutex lock;
    PlatCond freed;
    int limit;                                             // children in use at most (0: svc_runtime_limit)
    Svc s[MAX_SVC];
} S = {PLAT_MUTEX_INIT, PLAT_COND_INIT};

static struct {                                            // translations in flight: cache key, or code hash while the
    PlatMutex lock;                                          // use mask is unknown; one translation per id at a time
    PlatCond done;
    uint8_t id[2 * MAX_SVC][32];
    int n;
} F = {PLAT_MUTEX_INIT, PLAT_COND_INIT};

#define PATH_CAP 1024                                  // bytes of a UTF-8 path
static char cache_dir[PATH_CAP];
static char xlate_exe[PATH_CAP];
static uint8_t xlate_id[32];                               // translator identity (see the keys at the top)
static int host_f64 = 1, host_zero_locals, host_set;                         // gfx_shader_set_host
static uint32_t host_sbuf, host_sg[3] = {32, 32, 32}, host_gather;
uint32_t gfx_shader_mesh_subgroup;   // gfx.h
static PlatOnce paths_once = PLAT_ONCE_INIT;

// ---- small helpers

#define file_exists plat_file_exists
#define mkdir_p plat_file_mkdir_p
#define read_file plat_file_read
#define write_file plat_file_write

// ---- loose files, one folder per first byte of the name (<cache>/<2 hex digits>/<name>.<ext>, in/<2 hex>/<id>.in)
//
// A preparation leaves ~250,000 loose files before tools/pack_shader_cache.py folds them into the pack. In one folder
// that cost Wine and Proton dearly: Wine matches a name that is not there by reading the whole folder (Linux file
// systems are case-sensitive, Windows names are not), and every new file is such a name, as is every miss of a lookup.
// A translation makes about eight of them, so each shader cost more the fuller the folder got: a Proton setup
// translated 26,522 shaders in its first 33 minutes and under 100 a minute at the end, 7.2 hours in all. Split over 256
// folders, none holds more than about a thousand. Windows lists a large folder through an index and is not affected.
// Loose files of the one folder from before (an older rekarina.exe, a cache not packed since) are still read.
static volatile uint8_t shard_made[2][256];                // folders made in this run: [0] the cache's, [1] in/'s

static void shard_dir(int in, const char *hex, char *d) {  // d: PATH_CAP + 80 bytes
    snprintf(d, PATH_CAP + 80, in ? "%s/in/%.2s" : "%s/%.2s", cache_dir, hex);
}

static void loose_path(int in, const char *hex, const char *ext, char *p) {   // the place a loose file is written
    snprintf(p, PATH_CAP + 80, in ? "%s/in/%.2s/%s%s" : "%s/%.2s/%s%s", cache_dir, hex, hex, ext);
}

static void legacy_path(int in, const char *hex, const char *ext, char *p) {  // the one folder of older versions
    snprintf(p, PATH_CAP + 80, in ? "%s/in/%s%s" : "%s/%s%s", cache_dir, hex, ext);
}

static void shard_make(int in, const char *hex) {         // the folder of hex's loose files, made once a run
    int b = (hex[0] >= 'a' ? hex[0] - 'a' + 10 : hex[0] - '0') << 4 | (hex[1] >= 'a' ? hex[1] - 'a' + 10 : hex[1] - '0');
    if (b < 0 || b > 255 || __atomic_load_n(&shard_made[in][b], __ATOMIC_ACQUIRE)) return;
    char d[PATH_CAP + 80];
    shard_dir(in, hex, d);
    mkdir_p(d);
    __atomic_store_n(&shard_made[in][b], 1, __ATOMIC_RELEASE);
}

// A loose file's bytes: its folder, then the one folder of older versions.
static uint8_t *loose_read(int in, const char *hex, const char *ext, uint64_t *size) {
    char p[PATH_CAP + 80];
    loose_path(in, hex, ext, p);
    uint8_t *f = read_file(p, size);
    if (f) return f;
    legacy_path(in, hex, ext, p);
    return read_file(p, size);
}

static int loose_exists(int in, const char *hex, const char *ext) {
    char p[PATH_CAP + 80];
    loose_path(in, hex, ext, p);
    if (file_exists(p)) return 1;
    legacy_path(in, hex, ext, p);
    return file_exists(p);
}

// ---- cache pack (<cache>/shader-cache.pack, written by tools/pack_shader_cache.py)
// Little-endian: "TKSPACK2", u32 count, u32 0, then count entries sorted by (kind, name), then the data. name is the
// 32 bytes the loose file's 64 hex digits spell; the kind word's low byte is the kind and its bit 8 says the data is
// one zstd frame of the file (the translated shaders, 6 of an install's 7 GiB, pack to about a sixth: PACK_ZSTD). The
// layout before, "TKSPACK1", is the same without compressed entries and is read too. The index is read once (48
// bytes a file: ~12 MB after an install); the data is read per lookup with positioned reads on one handle, safe from
// every thread. A pack that fails a check is ignored as a whole and the loose files are used.
enum { PACK_SPV = 1, PACK_RES = 2, PACK_USE = 3, PACK_IN = 4, PACK_KIND = 0xff, PACK_ZSTD = 0x100 };
typedef struct { uint8_t name[32]; uint32_t kind, size; uint64_t offset; } PackEnt;
_Static_assert(sizeof(PackEnt) == 48, "shader-cache.pack entry layout");
static PlatFile *pack_file;
static PackEnt *pack_ix;
static uint32_t pack_n;

static int pack_cmp(const PackEnt *a, uint32_t kind, const uint8_t name[32]) {
    uint32_t k = a->kind & PACK_KIND;
    if (k != kind) return k < kind ? -1 : 1;
    return memcmp(a->name, name, 32);
}

static int pack_read_at(uint64_t offset, void *out, uint32_t n) {
    return plat_file_pread(pack_file, out, n, offset) == (int64_t)n;
}

// Opens <cache>/shader-cache.pack and reads its index (init_paths). Nothing happens when there is none.
static void pack_open(void) {
    char p[PATH_CAP + 32];
    snprintf(p, sizeof p, "%s/shader-cache.pack", cache_dir);
    PlatFile *h = plat_file_open(p);
    if (!h) return;
    PlatFileId id;
    uint8_t head[16];
    uint32_t n = 0;
    const char *why = NULL;
    PackEnt *ix = NULL;
    pack_file = h;
    if (!plat_file_id(h, &id) || !pack_read_at(0, head, sizeof head) ||
        (memcmp(head, "TKSPACK2", 8) && memcmp(head, "TKSPACK1", 8)))
        why = "header";
    if (!why) {
        memcpy(&n, head + 8, 4);
        if (n > (1u << 24) || (uint64_t)n * sizeof *ix + sizeof head > id.size ||
            !(ix = malloc((size_t)n * sizeof *ix + 1)))
            why = "index size";
        else if (!pack_read_at(sizeof head, ix, n * (uint32_t)sizeof *ix)) why = "index read";
    }
    for (uint32_t i = 0; !why && i < n; i++) {
        if (ix[i].offset + ix[i].size > id.size) why = "entry out of bounds";
        else if (ix[i].kind & ~(uint32_t)(PACK_KIND | PACK_ZSTD)) why = "entry kind";
        else if (i && pack_cmp(&ix[i - 1], ix[i].kind & PACK_KIND, ix[i].name) >= 0) why = "index order";
    }
    if (why) {
        rt_log("gfx_shader: %s is not a usable cache pack (%s); reading the loose files", p, why);
        free(ix);
        plat_file_close(h);
        pack_file = NULL;
        return;
    }
    pack_ix = ix, pack_n = n;
    rt_log("gfx_shader: cache pack %s: %u files", p, n);
}

static const PackEnt *pack_find(uint32_t kind, const uint8_t name[32]) {
    size_t lo = 0, hi = pack_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = pack_cmp(&pack_ix[mid], kind, name);
        if (!c) return &pack_ix[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

// A packed file as plat_file_read returns a loose one: malloc'd, NUL after the last byte; NULL when absent or empty.
static uint8_t *pack_read(uint32_t kind, const uint8_t name[32], uint64_t *size) {
    const PackEnt *e = pack_find(kind, name);
    uint8_t *buf = e && e->size ? malloc((size_t)e->size + 1) : NULL;
    if (!buf) return NULL;
    if (!pack_read_at(e->offset, buf, e->size)) {
        free(buf);
        return NULL;
    }
    if (e->kind & PACK_ZSTD) {   // a frame that does not unpack to the size it names is a missing file
        unsigned long long raw = ZSTD_getFrameContentSize(buf, e->size);
        uint8_t *out = raw && raw < (1ull << 30) ? malloc((size_t)raw + 1) : NULL;
        size_t got = out ? ZSTD_decompress(out, (size_t)raw, buf, e->size) : 0;
        free(buf);
        if (!out || ZSTD_isError(got) || got != raw) {
            free(out);
            return NULL;
        }
        out[raw] = 0;
        *size = raw;
        return out;
    }
    buf[e->size] = 0;
    *size = e->size;
    return buf;
}

// ---- the store (<cache>/shader-cache.added and its index shader-cache.added.idx): what was translated since the pack
// Every file the loose layout had (section "loose files") goes into one file this process appends to, under the kind
// and name the pack gives it, so a translation makes no file that stays. Longshot and ReLink keep their translations
// so (one *_programs.bin they append to, an .idx beside it). The loose files cost a Wine or Proton setup about eight
// file operations a shader, each slower the fuller the folder: a Proton setup's shader step took 7.2 hours.
// tools/pack_shader_cache.py folds the store into the pack and removes it, as it does the loose files.
// Data, little-endian: per record a StoreHead ("TKSA", the kind word as the pack's, PACK_ZSTD for one zstd frame of
// the file, the name, the stored size, the CRC-32 of the stored bytes), then the stored bytes. Index: "TKSAIDX1", 8
// bytes of zero, then a PackEnt per record in the order written (offset: its head). The data is written before its
// entry; an entry whose record lies past the data's end, or whose head does not match when it is read, is a write a
// crash cut short and counts as missing (translated again). Nothing is flushed per record: a power cut costs
// translations, never a file read wrong. A later entry of the same kind and name replaces an earlier one.
// One writer: this process opens both files so that no other may write them (plat_fs_open_sole). A second process on
// the same folder (a second copy of the game) reads the store as it was when it started and writes loose files.
// REKARINA_SHADER_STORE=0: no store (loose files only).
#define STORE_MAGIC 0x41534b54u                            // "TKSA"
typedef struct { uint32_t magic, kind; uint8_t name[32]; uint32_t size, check; } StoreHead;
_Static_assert(sizeof(StoreHead) == 48, "store record head");
static PlatFile *store_data, *store_idx;
static uint64_t store_end, store_idx_end;                  // where the next record and the next entry go
static PackEnt *store_ix;                                  // the entries, in the order written
static uint32_t store_n, store_cap, *store_hash, store_slots;   // hash: an entry's index + 1 (0: free), open addressing
static PlatMutex store_lock = PLAT_MUTEX_INIT;             // shared to look up, exclusive to add
static int store_on, store_write;                          // read from it; append to it (this process holds it)
static char work_dir[PATH_CAP + 16];                       // <cache>/work: the translator's files while it is asked

static uint32_t store_crc_table[256];                      // filled by store_open, before any record is read or written

static uint32_t store_check(const uint8_t *p, size_t n) {  // CRC-32 (zlib's), which the pack tool has in C (zlib.crc32)
    uint32_t crc = ~0u;
    for (size_t i = 0; i < n; i++) crc = store_crc_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

static uint32_t store_probe(uint32_t kind, const uint8_t name[32]) {   // (store_lock held) the slot of kind, name
    uint32_t h, mask = store_slots - 1;
    memcpy(&h, name, 4);
    for (uint32_t s = (h ^ kind * 0x9e3779b9u) & mask;; s = (s + 1) & mask) {
        uint32_t i = store_hash[s];
        if (!i || ((store_ix[i - 1].kind & PACK_KIND) == kind && !memcmp(store_ix[i - 1].name, name, 32))) return s;
    }
}

// (store_lock held exclusively) e as the next entry, in the table under its kind and name; 0 when out of memory
static int store_add(const PackEnt *e) {
    if (store_n == store_cap) {
        uint32_t cap = store_cap ? store_cap * 2 : 4096;
        PackEnt *ix = realloc(store_ix, (size_t)cap * sizeof *ix);
        if (!ix) return 0;
        store_ix = ix, store_cap = cap;
    }
    if ((store_n + 1) * 2 > store_slots) {                // at most half full: grown and filled again in order
        uint32_t slots = store_slots ? store_slots * 2 : 8192, *hash = calloc(slots, sizeof *hash);
        if (!hash) return 0;
        free(store_hash);
        store_hash = hash, store_slots = slots;
        for (uint32_t i = 0; i < store_n; i++) store_hash[store_probe(store_ix[i].kind & PACK_KIND, store_ix[i].name)] = i + 1;
    }
    store_ix[store_n] = *e;
    store_hash[store_probe(e->kind & PACK_KIND, e->name)] = ++store_n;
    return 1;
}

static int store_find(uint32_t kind, const uint8_t name[32], PackEnt *out) {
    if (!store_on) return 0;
    plat_mutex_lock_shared(&store_lock);
    uint32_t i = store_n ? store_hash[store_probe(kind, name)] : 0;
    if (i) *out = store_ix[i - 1];
    plat_mutex_unlock_shared(&store_lock);
    return i != 0;
}

// A stored file as pack_read gives a packed one: malloc'd, NUL after the last byte; NULL when absent, cut short or
// damaged.
static uint8_t *store_read(uint32_t kind, const uint8_t name[32], uint64_t *size) {
    PackEnt e;
    if (!store_find(kind, name, &e)) return NULL;
    uint8_t *buf = malloc(sizeof(StoreHead) + (size_t)e.size + 1);
    if (!buf) return NULL;
    StoreHead h;
    int64_t want = (int64_t)(sizeof h + e.size);
    if (plat_file_pread(store_data, buf, (uint32_t)want, e.offset) != want) return free(buf), NULL;
    memcpy(&h, buf, sizeof h);
    uint8_t *data = buf + sizeof h;
    if (h.magic != STORE_MAGIC || h.kind != e.kind || h.size != e.size || memcmp(h.name, name, 32) ||
        h.check != store_check(data, e.size))
        return free(buf), NULL;
    if (e.kind & PACK_ZSTD) {
        unsigned long long raw = ZSTD_getFrameContentSize(data, e.size);
        uint8_t *out = raw && raw < (1ull << 30) ? malloc((size_t)raw + 1) : NULL;
        size_t got = out ? ZSTD_decompress(out, (size_t)raw, data, e.size) : 0;
        free(buf);
        if (!out || ZSTD_isError(got) || got != raw) return free(out), NULL;
        out[raw] = 0;
        *size = raw;
        return out;
    }
    memmove(buf, data, e.size);
    buf[e.size] = 0;
    *size = e.size;
    return buf;
}

// Appends a file of kind under name (as pack_shader_cache.py would pack it: a zstd frame where that is a sixteenth
// smaller, never a use mask); 1 when it is in the store.
static int store_put(uint32_t kind, const uint8_t name[32], const void *bytes, size_t n) {
    if (!store_write || !n || n >= (1u << 30)) return 0;
    size_t bound = kind != PACK_USE && n >= 256 ? ZSTD_compressBound(n) : 0, stored = n;
    uint8_t *rec = malloc(sizeof(StoreHead) + (bound > n ? bound : n));
    if (!rec) return 0;
    StoreHead h = {STORE_MAGIC, kind, {0}, 0, 0};
    if (bound) {
        size_t z = ZSTD_compress(rec + sizeof h, bound, bytes, n, 3);
        if (!ZSTD_isError(z) && z < n - n / 16) stored = z, h.kind |= PACK_ZSTD;
    }
    if (!(h.kind & PACK_ZSTD)) memcpy(rec + sizeof h, bytes, n);
    memcpy(h.name, name, 32);
    h.size = (uint32_t)stored, h.check = store_check(rec + sizeof h, stored);
    memcpy(rec, &h, sizeof h);
    int64_t len = (int64_t)(sizeof h + stored);
    int ok = 0;
    plat_mutex_lock(&store_lock);
    if (store_write) {
        PackEnt e = {{0}, h.kind, h.size, store_end};
        memcpy(e.name, name, 32);
        if (plat_file_pwrite(store_data, rec, (uint32_t)len, store_end) == len) {
            store_end += (uint64_t)len;
            if (plat_file_pwrite(store_idx, &e, sizeof e, store_idx_end) == (int64_t)sizeof e) {
                store_idx_end += sizeof e;
                ok = store_add(&e);
            }
        }
        if (!ok) {
            store_write = 0;
            rt_log("gfx_shader: the shader store could not be written (disk full?): loose files from now on");
        }
    }
    plat_mutex_unlock(&store_lock);
    free(rec);
    return ok;
}

static int work_clear_one(const char *name, void *ctx) {
    (void)ctx;
    char p[PATH_CAP + 120];
    snprintf(p, sizeof p, "%s/%s", work_dir, name);
    plat_file_delete(p);
    return 1;
}

// Opens the store (paths); the one folder the translator writes into while it is asked, emptied of what a run that
// ended inside a translation left.
static void store_open(void) {
    if (!rt_knob("SHADER_STORE", "1")) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        store_crc_table[i] = c;
    }
    char p[PATH_CAP + 32], pi[PATH_CAP + 40];
    snprintf(p, sizeof p, "%s/shader-cache.added", cache_dir);
    snprintf(pi, sizeof pi, "%s/shader-cache.added.idx", cache_dir);
    mkdir_p(cache_dir);
    int err = 0, err_i = 0;
    PlatFile *d = plat_fs_open_sole(p, &err), *x = d ? plat_fs_open_sole(pi, &err_i) : NULL;
    int sole = d && x;
    if (!sole) {                                           // another process writes it: read what it holds now
        if (d) plat_file_close(d);
        d = plat_fs_open(p, 0, NULL), x = d ? plat_fs_open(pi, 0, NULL) : NULL;
        if (!d || !x) {
            if (d) plat_file_close(d);
            if (err != PLAT_FS_BUSY && err_i != PLAT_FS_BUSY)
                rt_log("gfx_shader: the shader store %s cannot be opened (%d %d): loose files", p, err, err_i);
            return;
        }
    }
    PlatFileId di = {0}, xi = {0};
    uint8_t *ix = NULL;
    uint64_t n = 0;
    if (plat_file_id(d, &di) && plat_file_id(x, &xi) && xi.size >= 16 && xi.size < (1ull << 31) &&
        (ix = malloc((size_t)xi.size)) && plat_file_pread(x, ix, (uint32_t)xi.size, 0) == (int64_t)xi.size &&
        !memcmp(ix, "TKSAIDX1", 8))
        n = (xi.size - 16) / sizeof(PackEnt);
    else if (sole) {                                       // new, or an index that is not one: both start empty
        static const uint8_t head[16] = "TKSAIDX1";
        if (plat_file_set_size(d, 0) || plat_file_set_size(x, 0) || plat_file_pwrite(x, head, 16, 0) != 16) {
            rt_log("gfx_shader: the shader store %s cannot be started: loose files", p);
            free(ix), plat_file_close(d), plat_file_close(x);
            return;
        }
        di.size = 0;
    }
    uint32_t bad = 0;
    plat_mutex_lock(&store_lock);
    for (uint64_t i = 0; i < n; i++) {
        PackEnt e;
        memcpy(&e, ix + 16 + i * sizeof e, sizeof e);
        if (e.offset + sizeof(StoreHead) + e.size > di.size || e.kind & ~(uint32_t)(PACK_KIND | PACK_ZSTD) ||
            !(e.kind & PACK_KIND) || (e.kind & PACK_KIND) > PACK_IN || !store_add(&e))
            bad++;
    }
    plat_mutex_unlock(&store_lock);
    free(ix);
    store_data = d, store_idx = x;
    store_end = di.size, store_idx_end = 16 + n * sizeof(PackEnt);
    store_on = 1, store_write = sole;
    if (sole) {
        snprintf(work_dir, sizeof work_dir, "%s/work", cache_dir);
        mkdir_p(work_dir);
        static const char *const left[] = {".code", ".spv", ".res.json", ".job", ".tmp"};
        for (int i = 0; i < 5; i++) plat_file_list(work_dir, left[i], work_clear_one, NULL);
        if (!plat_dir_exists(work_dir)) {                  // the translator would have nowhere to write: loose files
            store_write = 0;
            rt_log("gfx_shader: %s cannot be made: new translations as loose files", work_dir);
        }
    }
    rt_log("gfx_shader: shader store %s: %u files, %.1f MiB since the last pack%s%s", p, store_n, di.size / 1048576.0,
           bad ? " (some entries cut short by an earlier run's end)" : "",
           sole ? "" : "; another process writes it: read only, new translations as loose files");
}

// Appends a UTF-8 string as a JSON string body: ASCII as is, quotes and backslashes escaped, the rest as \uXXXX
// (UTF-16 units), so the service's stdin encoding does not matter.
static void json_esc(char **o, const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++;
        if (c >= 0x80) {
            int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
            c &= 0x3f >> more;
            while (more-- && (*p & 0xc0) == 0x80) c = c << 6 | (*p++ & 0x3f);
        }
        if (c == '"' || c == '\\') *(*o)++ = '\\', *(*o)++ = (char)c;
        else if (c >= 0x20 && c < 0x7f) *(*o)++ = (char)c;
        else if (c >= 0x10000) {
            c -= 0x10000;
            *o += sprintf(*o, "\\u%04x\\u%04x", 0xd800 + (c >> 10), 0xdc00 + (c & 0x3ff));
        } else *o += sprintf(*o, "\\u%04x", c);
    }
}

// ---- paths and the translator identity

static int hex32(const char *h, uint8_t out[32]) {        // 64 hex digits, then nothing but white space
    for (int i = 0; i < 64; i++) {
        char c = h[i] >= 'A' && h[i] <= 'F' ? (char)(h[i] | 32) : h[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return 0;
        out[i / 2] = (uint8_t)(i & 1 ? out[i / 2] | v : v << 4);
    }
    for (const char *p = h + 64; *p; p++)
        if (*p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') return 0;
    return 1;
}

// REKARINA_XLATE_ID (64 hex digits, or any other text, which is hashed), else <translator>.id next to the exe
// (tools/build_xlate.py), else the sha256 of the exe.
static void xlate_identity(void) {
    char text[256] = "";
    const char *how = "REKARINA_XLATE_ID";
    const char *id_env = cfg_get("REKARINA_XLATE_ID");
    if (id_env && *id_env && strlen(id_env) < sizeof text) {
        strcpy(text, id_env);
        if (!hex32(text, xlate_id)) rt_sha256(text, strlen(text), xlate_id);
    } else {
        char p[PATH_CAP + 8];
        strcpy(p, xlate_exe);
        char *dot = strrchr(p, '.'), *sep = plat_last_sep(p);
        if (dot && dot > sep) *dot = 0;
        strcat(p, ".id");
        uint64_t size = 0;
        char *f = (char *)read_file(p, &size);
        how = "the translator's .id file";
        if (!f || !hex32(f, xlate_id)) {
            uint8_t *exe = read_file(xlate_exe, &size);
            how = exe ? "sha256 of the exe; tools/build_xlate.py writes the .id file" : "none: no translator";
            if (exe) rt_sha256(exe, (size_t)size, xlate_id);
            free(exe);
        }
        free(f);
    }
    rt_log("gfx_shader: translator identity %02x%02x%02x%02x%02x%02x%02x%02x (%s)", xlate_id[0], xlate_id[1], xlate_id[2],
           xlate_id[3], xlate_id[4], xlate_id[5], xlate_id[6], xlate_id[7], how);
}

// The repository root is the nearest parent of rekarina.exe that holds build/xlate/totk_xlate.exe. The shader cache lives
// next to rekarina.exe, so every build dir has its own (as the pipeline cache, vk_pipeline.c cache_path_init).
static void use_preload_start(void);

static void init_paths(void *param) {
    (void)param;
    char exe[PATH_CAP], root[PATH_CAP] = "", exe_dir[PATH_CAP] = "";
    if (plat_exe_path(exe, sizeof exe)) {
        char *last = plat_last_sep(exe);
        if (last) snprintf(exe_dir, sizeof exe_dir, "%.*s", (int)(last - exe), exe);
        for (char *cut = plat_last_sep(exe); cut; cut = plat_last_sep(exe)) {
            *cut = 0;
            char probe[PATH_CAP + 32];
            snprintf(probe, sizeof probe, "%s/build/xlate/totk_xlate" PLAT_EXE_SUFFIX, exe);
            if (file_exists(probe)) {
                strcpy(root, exe);
                break;
            }
        }
    }
    const char *xlate_cfg = cfg_get("REKARINA_XLATE"), *cache_cfg = cfg_get("REKARINA_SHADER_CACHE");
    char beside[PATH_CAP + 32];   // a packaged folder (tools/package_build.py, package_oot.py) keeps the translator next to the exe
    if (exe_dir[0]) snprintf(beside, sizeof beside, "%s/" RT_FILE_STEM "_xlate" PLAT_EXE_SUFFIX, exe_dir);
#ifdef RT_OLD_FILE_STEM   // a folder packaged before the file was renamed. The identity is the .id file's content
    // (xlate_identity), so the shader cache holds whichever name the translator has.
    if (exe_dir[0] && !file_exists(beside))
        snprintf(beside, sizeof beside, "%s/" RT_OLD_FILE_STEM "_xlate" PLAT_EXE_SUFFIX, exe_dir);
#endif
    if (xlate_cfg && *xlate_cfg && strlen(xlate_cfg) < sizeof xlate_exe) strcpy(xlate_exe, xlate_cfg);
    else if (exe_dir[0] && file_exists(beside)) strcpy(xlate_exe, beside);
    else if (root[0]) snprintf(xlate_exe, sizeof xlate_exe, "%s/build/xlate/totk_xlate" PLAT_EXE_SUFFIX, root);
    if (cache_cfg && *cache_cfg && strlen(cache_cfg) < sizeof cache_dir) strcpy(cache_dir, cache_cfg);
    else if (exe_dir[0]) snprintf(cache_dir, sizeof cache_dir, "%s/shader-cache", exe_dir);
    xlate_identity();
    if (cache_dir[0]) pack_open(), store_open();
    use_preload_start();
    return;
}

static void paths(void) { plat_once(&paths_once, init_paths, NULL); }

// Host answers (vk_caps.c, at device creation, before any translation). Answers other than the defaults (Float64,
// exact storage offsets, 32 lanes, no gather bias, undefined locals) are mixed into the translator identity, so they
// get their own cache keys.
#ifdef GAME_NS2
int gfx_shader_gmem, gfx_shader_float_atomics, gfx_shader_coop_matrix, gfx_shader_mesh_whole;
#endif
void gfx_shader_set_host(int float64, uint32_t sbuf_align, const uint32_t subgroup[3], uint32_t gather_bits, int zero_locals) {
    paths();
    if (host_set++) return;
    host_f64 = float64, host_sbuf = sbuf_align, host_gather = gather_bits, host_zero_locals = zero_locals;
    memcpy(host_sg, subgroup, sizeof host_sg);
#ifdef GAME_NS2
    int gmem = gfx_shader_gmem;   // with the pool table the same shaders translate otherwise: their own identity
    int fatom = gfx_shader_float_atomics, coop = gfx_shader_coop_matrix;
#else
    int gmem = 0, fatom = 0, coop = 0;
#endif
    if (float64 && !sbuf_align && subgroup[0] == 32 && subgroup[1] == 32 && subgroup[2] == 32 && !gather_bits && !zero_locals &&
        !gmem && !fatom && !coop)
        return;
    uint8_t buf[32 + 96];
    int n = snprintf((char *)buf + 32, 96, "TKHO f64=%d sbuf=%u sg=%u,%u,%u", float64, sbuf_align, subgroup[0], subgroup[1],
                     subgroup[2]);
    // only where it differs from the fragment stage's answer, so every other device keeps its cache keys
    if (gfx_shader_mesh_subgroup && gfx_shader_mesh_subgroup != subgroup[1])
        n += snprintf((char *)buf + 32 + n, (size_t)(96 - n), " mesh_sg=%u", gfx_shader_mesh_subgroup);
    if (gather_bits) n += snprintf((char *)buf + 32 + n, (size_t)(96 - n), " gather=%u", gather_bits);
    if (zero_locals) n += snprintf((char *)buf + 32 + n, (size_t)(96 - n), " zero_locals");
    if (gmem) n += snprintf((char *)buf + 32 + n, (size_t)(96 - n), " gmem_map");
    if (fatom) n += snprintf((char *)buf + 32 + n, (size_t)(96 - n), " float_atomics");
    if (coop) n += snprintf((char *)buf + 32 + n, (size_t)(96 - n), coop == 2 ? " coop_matrix_khr" : " coop_matrix");
    memcpy(buf, xlate_id, 32);
    rt_sha256(buf, 32 + (size_t)n, xlate_id);
    rt_log("gfx_shader: host options %s: own shader cache keys", (char *)buf + 37);
}

// ---- the translator children

static void child_stop(Svc *v) {
    plat_child_stop(v->child);
    v->child = NULL;
    v->in_len = 0;
}

static int child_start(Svc *v) {
    paths();
    if (!xlate_exe[0] || !file_exists(xlate_exe)) {
        rt_log("gfx_shader: translator not found (%s); set REKARINA_XLATE", xlate_exe[0] ? xlate_exe : "<none>");
        return 0;
    }
    uint32_t err = 0;
    v->child = plat_child_start(xlate_exe, "--serve", &err);
    if (!v->child) {
        rt_log("gfx_shader: cannot start %s (error %lu)", xlate_exe, (unsigned long)err);
        return 0;
    }
    v->in_len = 0;
    return 1;
}

// One line out, one line in (no newline in the reply). 0 when the pipe broke.
static int child_exchange_raw(Svc *v, const char *line, char *reply, size_t reply_size) {
    if (!v->child && !child_start(v)) return 0;
    plat_inc64(&n_requests);
    size_t n = strlen(line);
    if (!plat_child_write(v->child, line, n)) return 0;
    if (!plat_child_write(v->child, "\n", 1)) return 0;
    for (;;) {
        char *nl = memchr(v->inbuf, '\n', v->in_len);
        if (nl) {
            size_t len = (size_t)(nl - v->inbuf), keep = len < reply_size - 1 ? len : reply_size - 1;
            memcpy(reply, v->inbuf, keep);
            while (keep && reply[keep - 1] == '\r') keep--;
            reply[keep] = 0;
            memmove(v->inbuf, nl + 1, v->in_len - len - 1);
            v->in_len -= len + 1;
            return 1;
        }
        if (v->in_len == sizeof v->inbuf) v->in_len = 0;  // an overlong line: drop it, wait for its end
        long got = plat_child_read(v->child, v->inbuf + v->in_len, sizeof v->inbuf - v->in_len);
        if (got <= 0) return 0;
        v->in_len += (size_t)got;
    }
}

static int child_exchange(Svc *v, const char *line, char *reply, size_t reply_size) {
    uint64_t p0 = perf_begin();   // REKARINA_TRACE=perf: render-thread time spent translating
    int ok = child_exchange_raw(v, line, reply, reply_size);
    perf_end(PERF_XLATE, p0);
    return ok;
}

// Children allowed at run time: REKARINA_XLATE_PROCS, default 2.
static int svc_runtime_limit(void) {
    static volatile int32_t n;
    if (!n) {
        const char *e = cfg_get("REKARINA_XLATE_PROCS");
        int v = e && *e ? atoi(e) : 2;
        plat_xchg32(&n, v < 1 ? 1 : v > MAX_SVC ? MAX_SVC : v);
    }
    return (int)n;
}

static int svc_used(void) {                                // caller holds S.lock
    int used = 0;
    for (int i = 0; i < MAX_SVC; i++) used += S.s[i].busy || S.s[i].child;
    return used;
}

// A child for one request: an idle running one, else a new slot while fewer than S.limit are in use, else waits.
static Svc *svc_get(void) {
    plat_mutex_lock(&S.lock);
    if (!S.limit) S.limit = svc_runtime_limit();
    Svc *v;
    for (;;) {
        Svc *empty = NULL;
        v = NULL;
        for (int i = 0; i < MAX_SVC && !v; i++) {
            Svc *c = &S.s[i];
            if (!c->busy && c->child) v = c;
            else if (!c->busy && !empty) empty = c;
        }
        if (!v && empty && svc_used() < S.limit) v = empty;
        if (v) break;
        plat_cond_wait(&S.freed, &S.lock);
    }
    v->busy = 1;
    plat_mutex_unlock(&S.lock);
    return v;
}

// Returns a child; one over the limit (svc_set_limit lowered it) is stopped.
static void svc_put(Svc *v) {
    plat_mutex_lock(&S.lock);
    int stop = v->child && svc_used() > S.limit;
    if (!stop) v->busy = 0;
    plat_mutex_unlock(&S.lock);
    if (stop) {
        child_stop(v);
        plat_mutex_lock(&S.lock);
        v->busy = 0;
        plat_mutex_unlock(&S.lock);
    }
    plat_cond_broadcast(&S.freed);
}

// Sets the number of children; idle ones over it are stopped now, busy ones when they are returned.
static void svc_set_limit(int n) {
    Svc *stop[MAX_SVC];
    int k = 0;
    plat_mutex_lock(&S.lock);
    S.limit = n < 1 ? 1 : n > MAX_SVC ? MAX_SVC : n;
    for (int i = 0, used = svc_used(); i < MAX_SVC && used > S.limit; i++)
        if (!S.s[i].busy && S.s[i].child) S.s[i].busy = 1, stop[k++] = &S.s[i], used--;
    plat_mutex_unlock(&S.lock);
    for (int i = 0; i < k; i++) child_stop(stop[i]);
    plat_mutex_lock(&S.lock);
    for (int i = 0; i < k; i++) stop[i]->busy = 0;
    plat_mutex_unlock(&S.lock);
    plat_cond_broadcast(&S.freed);
}

// One request on a child; a dead child is restarted once. 0 when the translator is unavailable. The caller has given
// up its virtual core (kern_core_away): the wait for a child and the translation are host time.
// Where a translation's time goes, summed over the threads (prepare_files' progress lines): the translators' work, the
// waits for a free translator and for another thread's translation of the same program, and the rest of
// translate_one (the cache's files: writes, renames, reads). It tells a busy processor from a slow disk in a log.
static volatile int64_t tm_xchg, tm_svc_wait, tm_flight, tm_one, tm_n;

static int svc_request(const char *line, char *reply, size_t reply_size) {
    uint64_t t0 = plat_now_ns();
    Svc *v = svc_get();
    uint64_t t1 = plat_now_ns();
    int ok = 0;
    for (int attempt = 0; attempt < 2 && !ok; attempt++)
        if (!(ok = child_exchange(v, line, reply, reply_size))) child_stop(v);
    svc_put(v);
    plat_add64(&tm_svc_wait, (int64_t)(t1 - t0)), plat_add64(&tm_xchg, (int64_t)(plat_now_ns() - t1));
    return ok;
}

// One translation per id at a time (F); F.id full also waits.
static void flight_enter(const uint8_t id[32]) {
    plat_mutex_lock(&F.lock);
    for (;;) {
        int busy = F.n == 2 * MAX_SVC;
        for (int i = 0; i < F.n && !busy; i++) busy = !memcmp(F.id[i], id, 32);
        if (!busy) break;
        plat_cond_wait(&F.done, &F.lock);
    }
    memcpy(F.id[F.n++], id, 32);
    plat_mutex_unlock(&F.lock);
}

static void flight_leave(const uint8_t id[32]) {
    plat_mutex_lock(&F.lock);
    for (int i = 0; i < F.n; i++)
        if (!memcmp(F.id[i], id, 32)) {
            memcpy(F.id[i], F.id[--F.n], 32);
            break;
        }
    plat_mutex_unlock(&F.lock);
    plat_cond_broadcast(&F.done);
}

// ---- cache

static GfxShader *mem_find(const uint8_t key[32]) {
    plat_mutex_lock_shared(&cache_lock);
    GfxShader *s = buckets[(key[0] | key[1] << 8) % BUCKETS];
    while (s && memcmp(s->key, key, 32)) s = s->next;
    plat_mutex_unlock_shared(&cache_lock);
    return s;
}

static void shader_free(GfxShader *s) {
    for (int k = 0; k < GFX_RES_KINDS; k++) free(s->res[k]);
    if (s->ndc_twin) free(s->ndc_twin->spirv), free(s->ndc_twin);   // (its reflection is s's)
    for (int c = 0; c < 2; c++)
        if (s->near_twin[c]) free(s->near_twin[c]->spirv), free(s->near_twin[c]);
#ifdef GAME_OOT
    for (int c = 0; c < 2; c++)
        if (s->dof_variant[c]) shader_free(s->dof_variant[c]);
#endif
    free(s->spirv), free(s->zcode), free(s->reflection), free(s);
}

static void reflect(GfxShader *s);
static void ndc_twin_make(GfxShader *s);

// Inserts s, or frees it and returns the entry another thread inserted first.
static GfxShader *mem_insert(GfxShader *s) {
    plat_mutex_lock(&cache_lock);
    GfxShader **head = &buckets[(s->key[0] | s->key[1] << 8) % BUCKETS], *r = *head;
    while (r && memcmp(r->key, s->key, 32)) r = r->next;
    if (r) {
        shader_free(s);
        s = r;
    } else {
        s->parkable = 1;
        s->next = *head;
        *head = s;
        n_keys++;
    }
    plat_mutex_unlock(&cache_lock);
    return s;
}

static void key_hex(const uint8_t key[32], char out[65]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) out[i * 2] = hex[key[i] >> 4], out[i * 2 + 1] = hex[key[i] & 15];
    out[64] = 0;
}

// A .res.json the translator wrote: one JSON object that names its stage, no NUL inside. A file an interrupted write
// left zero-filled (3647 of 21924 in one cache were) fails this; reflect() would take it for a vertex shader with
// no resources, and its pipeline layout would lack the shader's buffers and textures.
static int reflection_valid(const char *res, uint64_t size) {
    if (strlen(res) != size) return 0;
    const char *b = res, *e = res + size;
    while (b < e && isspace((unsigned char)*b)) b++;
    while (e > b && isspace((unsigned char)e[-1])) e--;
    if (e - b < 2 || *b != '{' || e[-1] != '}') return 0;
    const char *st = strstr(b, "\"stage\"");
    if (!st) return 0;
    st = strchr(st + 7, '"');
    if (!st) return 0;
#ifdef GAME_NS2   // NVN2 task, mesh and geometry stages (docs/oot-xlate.md)
    if (!strncmp(st, "\"ts\"", 4) || !strncmp(st, "\"ms\"", 4) || !strncmp(st, "\"gs\"", 4) || !strncmp(st, "\"msc\"", 5) ||
        !strncmp(st, "\"tsc\"", 5))
        return 1;
#endif
    return !strncmp(st, "\"vs\"", 4) || !strncmp(st, "\"ps\"", 4) || !strncmp(st, "\"cs\"", 4);
}

// Every instruction after the header has a word count and the last one ends at the module's end: a module with
// zero-filled clusters fails.
static int spirv_complete(const uint32_t *w, uint64_t n) {
    uint64_t i = 5;
    while (i < n) {
        uint32_t len = w[i] >> 16;
        if (!len) return 0;
        i += len;
    }
    return i == n;
}

enum { FROM_LOOSE, FROM_PACK, FROM_STORE };

// A shader of res and spv (malloc'd, NUL after the last byte; taken over and freed on failure); NULL if either is
// missing or malformed. iid: the input id, NULL when the caller sets it.
// NVN2 fragment programs that ask for early depth and stencil tests (nvn_ctl.h nvn2_ctl_early_tests: control +0x5b, 746
// of the 22,356 fragment programs of a 42,851-shader corpus, none of which writes depth). The runtime asked the
// translator for the tests on NVN only (build_request's "early_fragment_tests"), so the cache holds these programs
// without them, under keys that stay: the mode goes into the module as it is loaded (spirv_early_tests), the way
// vk_hdr_shader_swap changes the in-memory copy, and the cache keeps its own. No program is translated again; the
// driver builds the pipelines of these modules anew, at the boot prewarm for those pipeline-keys.bin names. A program
// loaded by input id alone takes its answer from early-tests.bin (input_early_tests).
// Without the tests a fragment program that stores to memory stores for the fragments the depth test then rejects. The
// game's camera fade draws the hero into an 80x45 target (80x44 at 1440 lines) and then each object that may hide him,
// whose fragments on the hero's pixels that pass the depth test it counts with atomics: a fence behind the hero counted
// 32 of his 172 pixels at 1080 lines, the game faded it and drew it after the fog and the warp's light, sharp over the
// glow. Longshot found the same (its issue 1463).
#define EARLY_UNKNOWN (-1)   // shader_of's early: the caller has no control section, the stored inputs say
static int input_early_tests(const uint8_t iid[32]);   // below, beside in_load
static int early_of(int stage, const uint8_t *control, const uint8_t *code, uint64_t length);   // below, beside in_load

// Writes OpExecutionMode <fragment entry point> EarlyFragmentTests after the module's entry points and modes, unless it
// is there. 0 when the module was left as it was.
static int spirv_early_tests(uint32_t **spirv, uint64_t *words) {
    enum { OP_ENTRY_POINT = 15, OP_EXECUTION_MODE = 16, OP_EXECUTION_MODE_ID = 331, MODEL_FRAGMENT = 4, MODE_EARLY = 9 };
    const uint32_t *w = *spirv;
    uint64_t n = *words, i = 5, at = 0;
    uint32_t fn = 0;
    while (i < n) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        if (op == OP_ENTRY_POINT && len >= 3 && w[i + 1] == MODEL_FRAGMENT) fn = w[i + 2];
        if (op == OP_EXECUTION_MODE && len >= 3 && w[i + 1] == fn && w[i + 2] == MODE_EARLY) return 0;
        if (op == OP_ENTRY_POINT || op == OP_EXECUTION_MODE || op == OP_EXECUTION_MODE_ID) at = i + len;
        else if (at) break;   // past the entry points and their modes
        i += len;
    }
    if (!fn || !at) return 0;
    uint32_t *o = malloc((n + 3) * 4);
    if (!o) return 0;
    memcpy(o, w, at * 4);
    o[at] = 3u << 16 | OP_EXECUTION_MODE, o[at + 1] = fn, o[at + 2] = MODE_EARLY;
    memcpy(o + at + 3, w + at, (n - at) * 4);
    free(*spirv);
    *spirv = o, *words = n + 3;
    return 1;
}

static GfxShader *shader_of(const uint8_t key[32], const uint8_t *iid, uint8_t *res, uint64_t res_size, uint8_t *spv,
                            uint64_t spv_size, int early) {
    static volatile int32_t n_bad;
    if (!res) return free(spv), NULL;
    if (!reflection_valid((const char *)res, res_size)) {
        char hex[65];
        key_hex(key, hex);
        int32_t n = plat_inc32(&n_bad);
        if (n <= 3 || !(n & (n - 1))) rt_log("gfx_shader: %s.res.json is malformed, translating again (%d so far)", hex, n);
        free(res), free(spv);
        return NULL;
    }
    uint32_t magic = 0;
    if (spv && spv_size >= 20) memcpy(&magic, spv, 4);
    if (!spv || spv_size % 4 || magic != 0x07230203 || !spirv_complete((const uint32_t *)spv, spv_size / 4)) {
        free(res), free(spv);
        return NULL;
    }
    GfxShader *s = calloc(1, sizeof *s);
    if (!s) rt_fatal("gfx_shader: out of memory");
    memcpy(s->key, key, 32);
    if (iid) memcpy(s->iid, iid, 32);
    s->spirv = (uint32_t *)spv;
    s->words = spv_size / 4;
    s->reflection = (char *)res;
    s->reflection_size = res_size;
    reflect(s);
    if (s->stage == GFX_STAGE_FS && (early == EARLY_UNKNOWN ? iid && input_early_tests(iid) : early)) {
        static volatile int32_t n_early;
        if (spirv_early_tests(&s->spirv, &s->words) && plat_inc32(&n_early) == 1)
            rt_log("gfx_shader: NVN2 fragment programs that ask for early depth and stencil tests get them in their module");
    }
    if (s->stage == GFX_STAGE_FS) {
        int meter_binding = -1;
        vk_hdr_shader_swap(&s->spirv, &s->words, &meter_binding);   // the in-memory copy; the cache keeps its own
        if (meter_binding >= 0) {
            int n = s->nres[GFX_RES_SSBO];
            GfxShaderRes *res = realloc(s->res[GFX_RES_SSBO], (size_t)(n + 1) * sizeof *res);
            if (!res) rt_fatal("gfx_shader: out of memory adding HDR eye adaptation binding");
            res[n] = (GfxShaderRes){.set = 0, .binding = (uint16_t)meter_binding, .slot = -1, .count = 1,
                                    .flags = 1, .cbuf_slot = GFX_CB_HDR_METER};
            s->res[GFX_RES_SSBO] = res;
            s->nres[GFX_RES_SSBO] = n + 1;
        }
    }
    ndc_twin_make(s);   // DEBUG-DEPTHNDC
    return s;
}

const GfxShader *gfx_shader_own(const uint32_t *spirv, uint64_t words, const char *res_json) {
    if (words < 5 || spirv[0] != 0x07230203 || !spirv_complete(spirv, words) ||
        !reflection_valid(res_json, strlen(res_json)))
        return NULL;
    GfxShader *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    size_t rn = strlen(res_json);
    uint8_t *buf = malloc(words * 4 + rn);
    s->spirv = malloc(words * 4), s->reflection = malloc(rn + 1);
    if (!buf || !s->spirv || !s->reflection) rt_fatal("gfx_shader: out of memory");
    memcpy(buf, spirv, words * 4), memcpy(buf + words * 4, res_json, rn);
    rt_sha256(buf, words * 4 + rn, s->key);
    free(buf);
    memcpy(s->spirv, spirv, words * 4), memcpy(s->reflection, res_json, rn + 1);
    s->words = words, s->reflection_size = rn;
    reflect(s);
    ndc_twin_make(s);   // DEBUG-DEPTHNDC
    return s;
}

#ifdef GAME_OOT
static PlatMutex dof_lock = PLAT_MUTEX_INIT;

static unsigned dof_focus_filter(uint32_t *code, unsigned at, uint32_t half, uint32_t threshold, uint32_t *result) {
    enum { FLOAT = 4, VEC2 = 175, VEC4 = 5, INT2 = 233, BOOL = 179, GLSL = 192,
           ZERO = 177, ONE = 150, INT_ZERO = 157 };
    const unsigned start = at;
#define EMIT(op, ...) do { \
    const uint32_t operands[] = {__VA_ARGS__}; \
    code[at++] = (uint32_t)((sizeof operands / sizeof *operands + 1) << 16) | (op); \
    memcpy(code + at, operands, sizeof operands); at += sizeof operands / sizeof *operands; \
} while (0)
#define ID() (code[3]++)
#define BIN(id, op, type, a, b) uint32_t id = ID(); EMIT(op, type, id, a, b)
#define EXT(id, type, op, ...) uint32_t id = ID(); EMIT(12, type, id, GLSL, op, __VA_ARGS__)
#define COMPONENT(id, type, value, index) uint32_t id = ID(); EMIT(81, type, id, value, index)
    // The guest sample's normalized coordinates address mip 0 of the scene depth.
    uint32_t image = ID(), size = ID(), extent = ID(), center = ID(), depth = ID();
    EMIT(100, 20, image, 172);                         // OpImage
    EMIT(103, INT2, size, image, INT_ZERO);              // OpImageQuerySizeLod
    EMIT(111, VEC2, extent, size);                      // OpConvertSToF
    EMIT(80, VEC2, center, half, half);                  // OpCompositeConstruct
    BIN(pixel, 133, VEC2, 182, extent);
    BIN(origin, 131, VEC2, pixel, center);
    EXT(frac, VEC2, 10, origin);                        // Fract
    EMIT(96, VEC4, depth, 172, 182, INT_ZERO);           // OpImageGather
    COMPONENT(x, FLOAT, frac, 0);
    COMPONENT(y, FLOAT, frac, 1);
    BIN(left, 131, FLOAT, ONE, x);
    BIN(top, 131, FLOAT, ONE, y);
    BIN(w0, 133, FLOAT, left, y);
    BIN(w1, 133, FLOAT, x, y);
    BIN(w2, 133, FLOAT, x, top);
    BIN(w3, 133, FLOAT, left, top);
    COMPONENT(d0, FLOAT, depth, 0);
    COMPONENT(d1, FLOAT, depth, 1);
    COMPONENT(d2, FLOAT, depth, 2);
    COMPONENT(d3, FLOAT, depth, 3);
    BIN(right, 190, BOOL, x, half);                      // OpFOrdGreaterThanEqual
    BIN(bottom, 190, BOOL, y, half);
    uint32_t dn = ID(), up = ID(), nearest = ID();
    EMIT(169, FLOAT, dn, right, d1, d0);                 // OpSelect
    EMIT(169, FLOAT, up, right, d2, d3);
    EMIT(169, FLOAT, nearest, bottom, dn, up);
    uint32_t neg = ID(); EMIT(127, FLOAT, neg, nearest); // OpFNegate
    EXT(ref, FLOAT, 50, neg, 189, 191);                  // Fma: reciprocal view depth
    EXT(abs_ref, FLOAT, 4, ref);
    BIN(tolerance, 133, FLOAT, abs_ref, threshold);
    const uint32_t depths[] = {d0, d1, d2, d3}, weights[] = {w0, w1, w2, w3};
    uint32_t sum = ZERO, weight = ZERO;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t z = ID(); EMIT(127, FLOAT, z, depths[i]);
        EXT(inv_z, FLOAT, 50, z, 189, 191);
        BIN(diff, 131, FLOAT, inv_z, ref);
        EXT(distance, FLOAT, 4, diff);
        BIN(accepted, 188, BOOL, distance, tolerance);   // OpFOrdLessThanEqual
        uint32_t w = ID(); EMIT(169, FLOAT, w, accepted, weights[i], ZERO);
        BIN(linear, 136, FLOAT, ONE, inv_z);
        EXT(signed_radius, FLOAT, 50, linear, 197, 200);
        EXT(radius, FLOAT, 43, signed_radius, ZERO, ONE);
        uint32_t masked = ID(); EMIT(169, FLOAT, masked, accepted, radius, ZERO);
        EXT(total, FLOAT, 50, masked, w, sum);
        BIN(count, 129, FLOAT, weight, w);
        sum = total;
        weight = count;
    }
    BIN(valid, 186, BOOL, weight, ZERO);                 // OpFOrdGreaterThan
    uint32_t divisor = ID(); EMIT(169, FLOAT, divisor, valid, weight, ONE);
    BIN(filtered, 136, FLOAT, sum, divisor);
    *result = ID(); EMIT(169, FLOAT, *result, valid, filtered, 202);
#undef COMPONENT
#undef EXT
#undef BIN
#undef ID
#undef EMIT
    return at - start;
}

const GfxShader *gfx_shader_dof(const GfxShader *s, int composite) {
    if (!s || s->stage != GFX_STAGE_FS) return s;
    GfxShader *base = (GfxShader *)s;
    const unsigned slot = composite != 0, bit = 1u << slot;
    if (!(__atomic_load_n(&base->dof_checked, __ATOMIC_ACQUIRE) & bit)) {
        plat_mutex_lock(&dof_lock);
        if (!(__atomic_load_n(&base->dof_checked, __ATOMIC_RELAXED) & bit)) {
            uint64_t words = 0;
            const uint32_t *spv = gfx_shader_spirv(s, &words);
            uint64_t hash = UINT64_C(0xcbf29ce484222325);
            const uint8_t *bytes = (const uint8_t *)spv;
            for (uint64_t i = 0; spv && i < words * 4; ++i) hash = (hash ^ bytes[i]) * UINT64_C(0x100000001b3);
            // The checked first-pass shader shares its snapped depth UV with four scene-color taps.
            if (spv && hash == (composite ? UINT64_C(0x47d20e98039540eb) : UINT64_C(0xb6454cc9e443d55a))) {
                uint32_t *code = malloc((words + (composite ? 640 : 51)) * sizeof *code);
                if (!code) rt_fatal("gfx_shader: out of memory preparing the DOF shader");
                memcpy(code, spv, 5 * sizeof *code);
                uint32_t dx = code[3]++, dy = code[3]++, delta = code[3]++;
                unsigned out = 5;
                unsigned taps = 0;
                for (uint64_t i = 5; i < words;) {
                    const uint32_t *op = &spv[i];
                    uint32_t len = op[0] >> 16, uv = 0;
                    if (composite && (op[0] & 0xffff) == 54 && op[2] == 37) {
                        // Accept neighbors within five percent in reciprocal view depth, avoiding foreground bleed.
                        const uint32_t constants[] = {(4u << 16) | 43, 4, dx, 0x3f000000,
                                                      (4u << 16) | 43, 4, dy, 0x3d4ccccd};
                        memcpy(code + out, constants, sizeof constants);
                        out += 8;
                    }
                    if (composite && (op[0] & 0xffff) == 62 && len == 3 && op[1] == 51 && op[2] == 202) {
                        out += dof_focus_filter(code, out, dx, dy, &uv);
                        ++taps;
                    }
                    if (!composite && (op[0] & 0xffff) == 87 && len >= 5 &&
                        (op[2] == 210 || op[2] == 436 || op[2] == 444 || op[2] == 452)) {
                        if (!taps) {
                            // Center the forward 2x2 color footprint, leaving depth and tap spacing intact.
                            uint32_t x = code[3]++, y = code[3]++;
                            const uint32_t offset[] = {(8u << 16) | 12, 4, x, 168, 50, 174, 167, 161,
                                                       (8u << 16) | 12, 4, y, 168, 50, 190, 167, 183,
                                                       (5u << 16) | 131, 4, dx, x, 175,
                                                       (5u << 16) | 131, 4, dy, y, 191,
                                                       (5u << 16) | 80, 195, delta, dx, dy};
                            memcpy(code + out, offset, sizeof offset);
                            out += sizeof offset / sizeof *offset;
                        }
                        uv = code[3]++;
                        const uint32_t add[] = {(5u << 16) | 129, 195, uv, op[4], delta};
                        memcpy(code + out, add, sizeof add);
                        out += sizeof add / sizeof *add;
                        ++taps;
                    }
                    memcpy(code + out, op, len * sizeof *code);
                    if (uv) code[out + (composite ? 2 : 4)] = uv;
                    out += len;
                    i += len;
                }
                if (taps == (composite ? 1u : 4u)) base->dof_variant[slot] = (GfxShader *)gfx_shader_own(code, out, s->reflection);
                free(code);
                const char *name = composite ? "depth-aware pre-DOF composite" : "unsnapped pre-DOF color";
                if (base->dof_variant[slot]) {
                    memcpy(base->dof_variant[slot]->iid, s->iid, sizeof s->iid);
                    rt_log("gfx_shader: built the %s variant", name);
                } else rt_log("gfx_shader: could not build the %s variant", name);
            }
            if (spv) gfx_shader_code_release();
            __atomic_fetch_or(&base->dof_checked, bit, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&dof_lock);
    }
    return s->dof_variant[slot] ? s->dof_variant[slot] : s;
}
#endif

int gfx_shader_meshc(const GfxShader *s, uint32_t *vec4s, uint32_t *max_meshlets, const uint8_t **locs) {
    if (!s || s->stage != GFX_STAGE_MSC || !s->emu_vec4s || !s->emu_max) return 0;
    *vec4s = s->emu_vec4s, *max_meshlets = s->emu_max, *locs = s->emu_loc;
    return (int)s->emu_nloc;
}

// The vertex shader of an emulated mesh draw (vk_exec_draw.c mesh_emulate): vertex input i (a vec4 of the emulation
// buffer's vertex, binding 0) goes out as the position (i 0) or as the i-th generic attribute at its location; the
// fragment shader reads them as it read the mesh shader's outputs. Written as SPIR-V words here (no compiler on the
// development machine); gfx_shader_own reflects it like any other module (no resources).
static const GfxShader *meshc_vs_make(const GfxShader *msc) {
    uint32_t n = msc->emu_vec4s, w[1024], k = 0, id = 1;
    if (n < 1 || n > 33 || msc->emu_nloc != n - 1) return NULL;
    enum { T_VOID = 1, T_FN, T_F32, T_V4, T_PIN, T_POUT, T_PV, T_PPV, T_I32, C_0, V_PV, F_MAIN, L_MAIN, FIRST };
    id = FIRST;
    uint32_t in[33], out[33], ld[33];
    for (uint32_t i = 0; i < n; i++) in[i] = id++;
    for (uint32_t i = 1; i < n; i++) out[i] = id++;
    for (uint32_t i = 0; i < n; i++) ld[i] = id++;
    uint32_t ac = id++;
#define OP(op, len) (w[k++] = (uint32_t)(len) << 16 | (op))
    w[k++] = 0x07230203, w[k++] = 0x00010000, w[k++] = 0, w[k++] = 0 /* bound, below */, w[k++] = 0;
    OP(17, 2), w[k++] = 1;                                        // OpCapability Shader
    OP(14, 3), w[k++] = 0, w[k++] = 1;                            // OpMemoryModel Logical GLSL450
    OP(15, 3 + 2 + 2 * n), w[k++] = 0, w[k++] = F_MAIN, w[k++] = 0x6e69616d, w[k++] = 0;   // OpEntryPoint Vertex "main"
    for (uint32_t i = 0; i < n; i++) w[k++] = in[i];
    for (uint32_t i = 1; i < n; i++) w[k++] = out[i];
    w[k++] = V_PV;
    for (uint32_t i = 0; i < n; i++) OP(71, 4), w[k++] = in[i], w[k++] = 30, w[k++] = i;                  // Location i
    for (uint32_t i = 1; i < n; i++) OP(71, 4), w[k++] = out[i], w[k++] = 30, w[k++] = msc->emu_loc[i - 1];
    OP(72, 5), w[k++] = T_PV, w[k++] = 0, w[k++] = 11, w[k++] = 0;                                     // BuiltIn Position
    OP(71, 3), w[k++] = T_PV, w[k++] = 2;                                                              // Block
    OP(19, 2), w[k++] = T_VOID;
    OP(33, 3), w[k++] = T_FN, w[k++] = T_VOID;
    OP(22, 3), w[k++] = T_F32, w[k++] = 32;
    OP(23, 4), w[k++] = T_V4, w[k++] = T_F32, w[k++] = 4;
    OP(32, 4), w[k++] = T_PIN, w[k++] = 1, w[k++] = T_V4;
    OP(32, 4), w[k++] = T_POUT, w[k++] = 3, w[k++] = T_V4;
    OP(30, 3), w[k++] = T_PV, w[k++] = T_V4;
    OP(32, 4), w[k++] = T_PPV, w[k++] = 3, w[k++] = T_PV;
    OP(21, 4), w[k++] = T_I32, w[k++] = 32, w[k++] = 1;
    OP(43, 4), w[k++] = T_I32, w[k++] = C_0, w[k++] = 0;
    OP(59, 4), w[k++] = T_PPV, w[k++] = V_PV, w[k++] = 3;
    for (uint32_t i = 0; i < n; i++) OP(59, 4), w[k++] = T_PIN, w[k++] = in[i], w[k++] = 1;
    for (uint32_t i = 1; i < n; i++) OP(59, 4), w[k++] = T_POUT, w[k++] = out[i], w[k++] = 3;
    OP(54, 5), w[k++] = T_VOID, w[k++] = F_MAIN, w[k++] = 0, w[k++] = T_FN;
    OP(248, 2), w[k++] = L_MAIN;
    for (uint32_t i = 0; i < n; i++) OP(61, 4), w[k++] = T_V4, w[k++] = ld[i], w[k++] = in[i];
    OP(65, 5), w[k++] = T_POUT, w[k++] = ac, w[k++] = V_PV, w[k++] = C_0;
    OP(62, 3), w[k++] = ac, w[k++] = ld[0];
    for (uint32_t i = 1; i < n; i++) OP(62, 3), w[k++] = out[i], w[k++] = ld[i];
    OP(253, 1);
    OP(56, 1);
#undef OP
    w[3] = id;
    return gfx_shader_own(w, k, "{\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
}

const GfxShader *gfx_shader_meshc_vs(const GfxShader *s) {
    if (!s || s->stage != GFX_STAGE_MSC) return NULL;
    const GfxShader *v = __atomic_load_n(&s->emu_vs, __ATOMIC_ACQUIRE);
    if (v) return v;
    static PlatMutex lock = PLAT_MUTEX_INIT;
    plat_mutex_lock(&lock);
    if (!(v = s->emu_vs)) {
        v = meshc_vs_make(s);
        if (v) __atomic_store_n(&((GfxShader *)s)->emu_vs, v, __ATOMIC_RELEASE);
        else rt_log("gfx_shader: the vertex shader of an emulated mesh draw (%u vec4s) could not be made", s->emu_vec4s);
    }
    plat_mutex_unlock(&lock);
    return v;
}

// A translation that reads global memory through the memory pool table (a .res.json sbuf at cb_slot 255) made before
// translator patch 0048 (one table lookup per wide load) lacks its "gmem_rev": 3 (tools/xlate/Program.cs; 2 was 0048
// with patch 0049, made by test builds only). Every other shader translates byte for byte as the build before it did, so
// the translator keeps its identity (tools/build_xlate.py SAME_AS) and the few that use the table, about one in twenty,
// are taken for missing and translated again: still right as they were, but slower (OoT's foliage mesh shaders looked
// the table up 496 times). What the translator has just written is not judged (fresh_read): when it binds the table
// without the mark, the translator is one from before them, and cached translations stay as they are from then on.
// The count is of lookups that found no usable copy anywhere (disk_load): a player's pack keeps the earlier copy after
// the new one went into the store, and the store's copy is used then.
#define GMEM_REV 3
static __thread int fresh_read, stale_seen;
static volatile int gmem_rev_off;
static volatile int64_t n_gmem_stale;
// -1: the shader does not bind the pool table; else its "gmem_rev" (0 without one)
static int gmem_rev_of(const char *res) {
    for (const char *p = res; (p = strstr(p, "\"cb_slot\"")); ) {
        p += 9;
        while (*p == ' ' || *p == ':') p++;
        if (strtol(p, NULL, 10) != 255) continue;
        const char *g = strstr(res, "\"gmem_rev\"");
        if (!g) return 0;
        g += 10;
        while (*g == ' ' || *g == ':') g++;
        return (int)strtol(g, NULL, 10);
    }
    return -1;
}
static int gmem_rev_stale(const char *res) {
    if (__atomic_load_n(&gmem_rev_off, __ATOMIC_RELAXED)) return 0;
    int rev = gmem_rev_of(res);
    if (rev < 0 || rev >= GMEM_REV) return 0;
    stale_seen = 1;
    return 1;
}
static void gmem_rev_count(void) {   // a lookup that found only copies from before the patches: translated again
    int64_t n = plat_inc64(&n_gmem_stale);
    if (n <= 1 || !(n & (n - 1)))
        rt_log("gfx_shader: %lld cached translations read the memory pool table the earlier way: translated again (the "
               "faster table lookups of translator patch 0048)", (long long)n);
}
static void gmem_rev_fresh(const char *res) {   // a translation the translator has just written
    int rev = gmem_rev_of(res);
    if (rev < 0 || rev >= GMEM_REV || __atomic_exchange_n(&gmem_rev_off, 1, __ATOMIC_RELAXED)) return;
    rt_log("gfx_shader: the translator does not mark its pool table lookups (\"gmem_rev\" %d, %d wanted): one from before "
           "patch 0048; cached translations that use the table are kept as they are", rev, GMEM_REV);
}

// <key>.spv and <key>.res.json from the pack, the store or the loose files; NULL if either is missing or malformed.
static GfxShader *disk_load_from(const uint8_t key[32], const uint8_t *iid, int from, int early) {
    uint64_t spv_size = 0, res_size = 0;
    uint8_t *res, *spv;
    if (from == FROM_PACK) {
        res = pack_read(PACK_RES, key, &res_size);
        spv = res ? pack_read(PACK_SPV, key, &spv_size) : NULL;
    } else if (from == FROM_STORE) {
        res = store_read(PACK_RES, key, &res_size);
        spv = res ? store_read(PACK_SPV, key, &spv_size) : NULL;
    } else {
        char hex[65];
        key_hex(key, hex);
        res = loose_read(0, hex, ".res.json", &res_size);
        spv = res ? loose_read(0, hex, ".spv", &spv_size) : NULL;
    }
#ifdef GAME_NS2
    if (res && spv && fresh_read) gmem_rev_fresh((const char *)res);
    else if (res && spv && gmem_rev_stale((const char *)res)) return free(res), free(spv), NULL;
#endif
    return shader_of(key, iid, res, res_size, spv, spv_size, early);
}

// The pack, then the store, then the loose files (a newer translation of a key an earlier place holds a bad copy of);
// NULL when none has a valid pair (the caller translates again). early: as shader_of's.
static GfxShader *disk_load(const uint8_t key[32], const uint8_t *iid, int early) {
    stale_seen = 0;
    GfxShader *s = pack_n ? disk_load_from(key, iid, FROM_PACK, early) : NULL;
    if (!s && store_on) s = disk_load_from(key, iid, FROM_STORE, early);
    if (!s) s = disk_load_from(key, iid, FROM_LOOSE, early);
    if (!s && stale_seen) gmem_rev_count();
    return s;
}

// ---- request building

static const char *const tex_names[] = {NULL, "1d", "1darray", "buffer", "2d", "2darray", "2dms", "2dmsarray", "3d",
                                        "cube", "cubearray"};   // GfxShaderAnswers tex_type / img_type codes
static const char *const fmt_names[] = {   // img_format codes: Ryujinx TextureFormat enum order
    NULL, "R8Unorm", "R8Snorm", "R8Uint", "R8Sint", "R16Float", "R16Unorm", "R16Snorm", "R16Uint", "R16Sint", "R32Float",
    "R32Uint", "R32Sint", "R8G8Unorm", "R8G8Snorm", "R8G8Uint", "R8G8Sint", "R16G16Float", "R16G16Unorm", "R16G16Snorm",
    "R16G16Uint", "R16G16Sint", "R32G32Float", "R32G32Uint", "R32G32Sint", "R8G8B8A8Unorm", "R8G8B8A8Snorm",
    "R8G8B8A8Uint", "R8G8B8A8Sint", "R16G16B16A16Float", "R16G16B16A16Unorm", "R16G16B16A16Snorm", "R16G16B16A16Uint",
    "R16G16B16A16Sint", "R32G32B32A32Float", "R32G32B32A32Uint", "R32G32B32A32Sint", "R10G10B10A2Unorm",
    "R10G10B10A2Uint", "R11G11B10Float"};
#define COUNT(a) ((int)(sizeof a / sizeof *a))

static const char *attr_name(uint8_t t) { return t == 1 ? "sint" : t == 2 ? "uint" : "float"; }

// ---- reflection: the .res.json the translator writes (tools/xlate/Program.cs Translate) and the SPIR-V itself

// `"name":` inside [o, e): the first byte after the colon and its spaces, NULL when absent.
static const char *json_key(const char *o, const char *e, const char *name) {
    char pat[40];
    int n = snprintf(pat, sizeof pat, "\"%s\":", name);
    for (const char *p = o; p + n <= e; p++)
        if (*p == '"' && !memcmp(p, pat, (size_t)n)) {
            p += n;
            while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
            return p;
        }
    return NULL;
}

static long json_int(const char *o, const char *e, const char *name, long def) {
    const char *p = json_key(o, e, name);
    return p ? strtol(p, NULL, 10) : def;
}

// Copies a string value into buf (empty when absent or not a string).
static void json_str(const char *o, const char *e, const char *name, char *buf, size_t n) {
    const char *p = json_key(o, e, name);
    size_t k = 0;
    if (p && *p == '"')
        for (p++; p < e && *p != '"' && k + 1 < n; p++) buf[k++] = *p;
    buf[k] = 0;
}

// The objects of the flat array `"name": [ {...}, ... ]`: calls fn for each object's [start, end). Returns the count.
static int json_objects(const char *js, const char *name, void (*fn)(GfxShader *, int, const char *, const char *),
                        GfxShader *s, int kind) {
    const char *end = js + strlen(js), *p = json_key(js, end, name);
    if (!p || *p != '[') return 0;
    int n = 0;
    for (p++; p < end && *p != ']'; p++) {
        if (*p != '{') continue;
        const char *q = memchr(p, '}', (size_t)(end - p));
        if (!q) break;
        if (fn) fn(s, kind, p, q);
        n++;
        p = q;
    }
    return n;
}

static int fmt_code(const char *name) {
    for (int i = 1; i < COUNT(fmt_names); i++)
        if (!strcmp(fmt_names[i], name)) return i;
    return 0;
}

// c2 slot of a texture or image handle (Service.cs of MNG's totk_xlate: combined handles at 0x20, 32 slots; images at
// 0x120; separate textures at 0x168), -1 outside those ranges or for a handle in another constant buffer.
static int handle_slot(int kind, int cbuf_slot, int handle, int separate) {
    if (cbuf_slot >= 0 && cbuf_slot != 2) return -1;
    int bytes = (handle & 0x3fff) * 4;
    if (kind == GFX_RES_IMG) return bytes >= 0x120 && bytes < 0x168 ? (bytes - 0x120) / 8 : -1;
    if (separate) return bytes >= 0x168 && bytes < 0x568 ? (bytes - 0x168) / 8 : -1;
    return bytes >= 0x20 && bytes < 0x120 ? (bytes - 0x20) / 8 : -1;
}

// An array the translator indexes over the texture pool (constant buffer 0, handle 0x40000000, the length its
// QueryTextureArrayLengthFromPool / QuerySamplerArrayLengthFromPool answers gave): its GFX_POOL_* kind, or -1 for any
// other resource and for pool arrays of a kind the pool set does not hold (those keep their bound-slot binding).
static int pool_kind_of(int kind, const char *o, const char *e) {
    if (kind != GFX_RES_TEX || json_int(o, e, "cbuf_slot", -1) != 0 || json_int(o, e, "handle", 0) != 0x40000000 ||
        json_int(o, e, "array", 1) < 2)
        return -1;
    const char *sep = json_key(o, e, "separate");
    int type = (int)json_int(o, e, "type", 0), separate = sep && *sep == 't';
    if (!separate) return type == 0 ? GFX_POOL_SAMP : -1;   // the sampler array (type None); no combined arrays
    switch (type & ~0x400) {                                // shadow (0x400) samples the same views
    case 3: return GFX_POOL_2D;
    case 0x103: return GFX_POOL_2D_ARRAY;
    default: return -1;
    }
}

static __thread int no_pool;   // reflect: parsing again after patch_pool_arrays declined

static void add_res(GfxShader *s, int kind, const char *o, const char *e) {
    int pk = no_pool ? -1 : pool_kind_of(kind, o, e);
    if (pk >= 0 && s->npool < (int)(sizeof s->pool_bind / sizeof s->pool_bind[0]) && vk_tpool_available()) {
        s->pool_bind[s->npool] = (uint16_t)json_int(o, e, "binding", 0);
        s->pool_kind[s->npool++] = (uint8_t)pk;
        return;
    }
    GfxShaderRes *r = &s->res[kind][s->nres[kind]++];
    r->set = 0;
    r->binding = (uint16_t)json_int(o, e, "binding", 0);
    if (kind == GFX_RES_UBO || kind == GFX_RES_SSBO) {
        r->slot = (int16_t)json_int(o, e, "slot", -1);
        r->count = 1;
        if (kind == GFX_RES_SSBO) {
            r->cbuf_slot = (int8_t)json_int(o, e, "cb_slot", -1);
#ifdef GAME_NS2
            if (json_int(o, e, "cb_slot", -1) == 255) r->cbuf_slot = GFX_CB_GMEM;   // the pool table and its write log
#endif
            r->handle = (uint16_t)json_int(o, e, "cb_offset", 0);
            r->flags = (uint8_t)json_int(o, e, "flags", 0);
        }
        return;
    }
    char buf[32];
    json_str(o, e, "format", buf, sizeof buf);
    const char *sep = json_key(o, e, "separate");
    r->type = (uint16_t)json_int(o, e, "type", 0);
    r->format = (uint8_t)fmt_code(buf);
    r->flags = (uint8_t)json_int(o, e, "flags", 0);
    r->cbuf_slot = (int8_t)json_int(o, e, "cbuf_slot", -1);
    int handle = (int)json_int(o, e, "handle", 0);
    r->handle = (uint16_t)handle;
    r->count = (uint16_t)json_int(o, e, "array", 1);
    r->separate = sep && *sep == 't';
    r->slot = (int16_t)handle_slot(kind, r->cbuf_slot, handle, r->separate);
}

// SPIR-V opcodes and enumerants used below (SPIR-V 1.6 specification, section 3).
enum { OP_ENTRY_POINT = 15, OP_EXECUTION_MODE = 16, OP_TYPE_INT = 21, OP_TYPE_FLOAT = 22, OP_TYPE_VECTOR = 23,
       OP_TYPE_ARRAY = 28, OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71,
       DEC_BUILTIN = 11, DEC_LOCATION = 30, DEC_COMPONENT = 31, SC_INPUT = 1, SC_OUTPUT = 3, EM_LOCAL_SIZE = 17 };

// Interface Locations and the compute workgroup size from the module. Ids beyond 2^20 are ignored (Ryujinx modules stay
// far below).
static void reflect_spirv(GfxShader *s) {
    const uint32_t *w = s->spirv;
    uint64_t n = s->words;
    s->local[0] = s->local[1] = s->local[2] = 1;
    if (n < 5) return;
    uint32_t bound = w[3] < (1u << 20) ? w[3] : (1u << 20);
    // per id: location + 1 (0 = none), component flag, scalar/vector description of types, pointee of pointers
    int32_t *loc = calloc(bound, sizeof *loc);
    uint8_t *packed = calloc(bound, 1), *ttype = calloc(bound, 1), *tcomps = calloc(bound, 1);
    uint32_t *pointee = calloc(bound, sizeof *pointee);
    if (!loc || !packed || !ttype || !tcomps || !pointee) goto out;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) break;
        const uint32_t *a = w + i + 1;
        uint32_t id = len > 1 ? a[0] : 0;
        if (op == OP_EXECUTION_MODE && len >= 6 && a[1] == EM_LOCAL_SIZE) {
            s->local[0] = a[2], s->local[1] = a[3], s->local[2] = a[4];
        } else if (op == OP_EXECUTION_MODE && len >= 3 && s->stage == GFX_STAGE_MS) {
            // OutputPoints 27, OutputLinesEXT 5269, OutputTrianglesEXT 5298
            if (a[1] == 27) s->mesh_prim = 1;
            else if (a[1] == 5269) s->mesh_prim = 2;
            else if (a[1] == 5298) s->mesh_prim = 3;
        } else if (op == OP_DECORATE && len >= 4 && id < bound) {
            if (a[1] == DEC_LOCATION) loc[id] = (int32_t)a[2] + 1;
            else if (a[1] == DEC_COMPONENT) packed[id] = 1;
        } else if (op == OP_TYPE_INT && len >= 4 && id < bound) {
            ttype[id] = a[2] ? GFX_TYPE_SINT : GFX_TYPE_UINT, tcomps[id] = 1;
        } else if (op == OP_TYPE_FLOAT && len >= 3 && id < bound) {
            ttype[id] = GFX_TYPE_FLOAT, tcomps[id] = 1;
        } else if (op == OP_TYPE_VECTOR && len >= 4 && id < bound && a[1] < bound) {
            ttype[id] = ttype[a[1]], tcomps[id] = (uint8_t)a[2];
        } else if (op == OP_TYPE_ARRAY && len >= 4 && id < bound && a[1] < bound) {
            ttype[id] = ttype[a[1]], tcomps[id] = tcomps[a[1]];   // element type (arrayed interface blocks)
        } else if (op == OP_TYPE_POINTER && len >= 4 && id < bound) {
            pointee[id] = a[2];
        } else if (op == OP_VARIABLE && len >= 4) {
            uint32_t type = a[0], var = a[1], sc = a[2];
            if ((sc == SC_INPUT || sc == SC_OUTPUT) && var < bound && type < bound && loc[var] > 0 && loc[var] <= 32) {
                int l = loc[var] - 1;
                uint32_t t = pointee[type] < bound ? pointee[type] : 0;
                GfxShaderIo io = {ttype[t], tcomps[t] ? tcomps[t] : 4, packed[var]};
                if (sc == SC_INPUT) s->in_mask |= 1u << l, s->in[l] = io;
                else s->out_mask |= 1u << l, s->out[l] = io;
            }
        }
        i += len;
    }
out:
    free(loc), free(packed), free(ttype), free(tcomps), free(pointee);
}

// REKARINA_SKIN_MOTION (docs/skin-motion.md): skinned draws get their own motion vectors. Read once; off (the default)
// leaves reflection, translation requests and cache keys exactly as before.
static int skin_motion_on(void) {
    static int on = -1;
    if (on < 0) on = cfg_bool("REKARINA_SKIN_MOTION");
    return on;
}

// Adapted from arnaudcouturier/rekarina c3e6f9c (GPL-3.0), after ShortFuse's NX2navi (MIT).
// Matrix palette reflection for skinned vertex shaders:
//   joint value   a value loaded from an Input variable of an integer type that has a Location (and conversions,
//                 bitcasts, extracts, local variable round-trips), or the raw 32-bit bits of location 6 component 0
//                 (for the c6 48-byte palette only);
//   matrix offset a joint value multiplied by 48 or 64 (or shifted left by 6), propagated through integer arithmetic;
//   palette       a UBO or SSBO variable indexed by a matrix offset.
static void reflect_palette_pass(GfxShader *s, int raw_only) {
    enum { P_CONSTANT = 43, P_FUNCTION = 54, P_LOAD = 61, P_STORE = 62, P_ACCESS_CHAIN = 65,
           P_IN_BOUNDS_ACCESS_CHAIN = 66, P_COMPOSITE_EXTRACT = 81, P_COPY_OBJECT = 83, P_UCONVERT = 113,
           P_SCONVERT = 114, P_BITCAST = 124, P_IADD = 128, P_ISUB = 130, P_IMUL = 132, P_SHR = 194, P_SAR = 195,
           P_SHL = 196, P_OR = 197, P_AND = 199, P_DEC_BINDING = 33, P_SC_UNIFORM = 2, P_SC_FUNCTION = 7,
           P_SC_STORAGE = 12, P_RAW_JOINT = 0x80, P_RAW_VECTOR = 1, P_RAW_POINTER = 2, P_RAW_VALUE = 3,
           P_RAW_LOCAL = 4, P_RAW_SINGLE_STORE = 5, P_RAW_MULTI_STORE = 6 };
    const uint32_t *w = s->spirv;
    uint64_t n = s->words, fn = 0;
    if (s->stage != GFX_STAGE_VS || n < 5) return;
    int any = raw_only && (s->in_mask >> 6 & 1);
    for (int l = 0; !raw_only && l < 32 && !any; l++)
        any = (s->in_mask >> l & 1) && s->in[l].type != GFX_TYPE_FLOAT;
    if (!any) return;
    uint32_t bound = w[3] < (1u << 20) ? w[3] : (1u << 20);
    uint8_t *isint = calloc(bound, 1), *con = calloc(bound, 1), *loc = calloc(bound, 1), *block = calloc(bound, 1);
    uint8_t *joint = calloc(bound, 1), *scaled = calloc(bound, 1);
    uint32_t *pointee = calloc(bound, sizeof *pointee), *bind = calloc(bound, sizeof *bind);
    uint8_t *raw = raw_only ? calloc(bound, 1) : NULL;
    uint32_t found = 0, found_bind = 0, found_joints = 0, found_raw = 0;
    int two = 0;
    if (!isint || !con || !loc || !block || !joint || !scaled || !pointee || !bind || (raw_only && !raw)) goto out;
    #define PID(x) ((x) < bound)
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) goto out;
        if (op == P_FUNCTION) { fn = i; break; }
        const uint32_t *a = w + i;
        if (op == OP_DECORATE && len >= 4 && PID(a[1])) {
            if (a[2] == DEC_LOCATION && a[3] < 32) loc[a[1]] = (uint8_t)(a[3] + 1);
            else if (a[2] == P_DEC_BINDING) bind[a[1]] = a[3] + 1;
        } else if (op == OP_TYPE_INT && len >= 4 && PID(a[1])) {
            isint[a[1]] = a[2] == 32 ? 2 : 1;
        } else if (raw_only && op == OP_TYPE_FLOAT && len >= 3 && PID(a[1]) && a[2] == 32) {
            raw[a[1]] = P_RAW_VALUE;
        } else if (op == OP_TYPE_VECTOR && len >= 4 && PID(a[1]) && PID(a[2])) {
            isint[a[1]] = !!isint[a[2]];
            if (raw_only && raw[a[2]] == P_RAW_VALUE) raw[a[1]] = P_RAW_VECTOR;
        } else if (op == OP_TYPE_POINTER && len >= 4 && PID(a[1])) {
            pointee[a[1]] = a[3];
        } else if (op == P_CONSTANT && len == 4 && PID(a[1]) && PID(a[2]) && isint[a[1]] &&
                   (a[3] == 0 || a[3] == 6 || a[3] == 48 || a[3] == 64)) {
            con[a[2]] = (uint8_t)(a[3] + 1);
        } else if (op == OP_VARIABLE && len >= 4 && PID(a[1]) && PID(a[2])) {
            uint32_t t = pointee[a[1]];
            if (!raw_only && a[3] == SC_INPUT && loc[a[2]] && PID(t) && isint[t]) joint[a[2]] = loc[a[2]];
            else if (raw_only && a[3] == SC_INPUT && loc[a[2]] == 7 && PID(t) && raw[t] == P_RAW_VECTOR)
                raw[a[2]] = P_RAW_VECTOR;
            else if ((a[3] == P_SC_UNIFORM || a[3] == P_SC_STORAGE) && bind[a[2]] > 1) block[a[2]] = 1;
        }
        i += len;
    }
    if (!fn) goto out;
    if (raw_only) for (uint64_t i = fn; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) goto out;
        const uint32_t *a = w + i;
        if (op == OP_VARIABLE && len == 4 && PID(a[1]) && PID(a[2]) && a[3] == P_SC_FUNCTION &&
            PID(pointee[a[1]]) && raw[pointee[a[1]]] == P_RAW_VALUE) raw[a[2]] = P_RAW_LOCAL;
        else if (op == P_STORE && len >= 3 && PID(a[1])) {
            if (raw[a[1]] == P_RAW_LOCAL) raw[a[1]] = P_RAW_SINGLE_STORE;
            else if (raw[a[1]] == P_RAW_SINGLE_STORE) raw[a[1]] = P_RAW_MULTI_STORE;
        }
        i += len;
    }
    #define PJOINT(to, from) do { if (!joint[to] && joint[from]) joint[to] = joint[from], changed = 1; } while (0)
    #define PSCALED(to, from) \
        do { if (!scaled[to] && scaled[from]) scaled[to] = scaled[from], joint[to] = joint[from], changed = 1; } while (0)
    #define PRAW(to, kind) do { if (!raw[to]) raw[to] = (kind), changed = 1; } while (0)
    for (int pass = 0, changed = 1; pass < 4 && changed; pass++) {
        changed = 0;
        for (uint64_t i = fn; i < n;) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            if (!len || i + len > n) goto out;
            const uint32_t *a = w + i;
            if ((op == P_ACCESS_CHAIN || op == P_IN_BOUNDS_ACCESS_CHAIN) && len >= 4 && PID(a[2]) && PID(a[3])) {
                PJOINT(a[2], a[3]);
                if (raw_only && len == 5 && raw[a[3]] == P_RAW_VECTOR && PID(a[4]) && con[a[4]] == 1)
                    PRAW(a[2], P_RAW_POINTER);
                for (uint32_t k = 4; block[a[3]] && k < len; k++) {
                    if (!PID(a[k]) || !scaled[a[k]]) continue;
                    if (found && found_bind != bind[a[3]]) two = 1;
                    found = scaled[a[k]], found_bind = bind[a[3]];
                    if (joint[a[k]] == P_RAW_JOINT) found_raw = 1u << 6;
                    else if (joint[a[k]]) found_joints |= 1u << (joint[a[k]] - 1);
                }
            } else if ((op == P_LOAD || op == P_BITCAST || op == P_UCONVERT || op == P_SCONVERT || op == P_COPY_OBJECT ||
                        op == P_COMPOSITE_EXTRACT) && len >= 4 && PID(a[2]) && PID(a[3])) {
                PJOINT(a[2], a[3]);
                PSCALED(a[2], a[3]);
                if (raw_only && op == P_LOAD && raw[a[3]] == P_RAW_POINTER && PID(a[1]) && raw[a[1]] == P_RAW_VALUE)
                    PRAW(a[2], P_RAW_VALUE);
                if (raw_only && op == P_BITCAST && raw[a[3]] == P_RAW_VALUE && PID(a[1]) && isint[a[1]] == 2 && !joint[a[2]])
                    joint[a[2]] = P_RAW_JOINT, changed = 1;
            } else if (op == P_STORE && len >= 3 && PID(a[1]) && PID(a[2]) && !block[a[1]]) {
                PJOINT(a[1], a[2]);
                PSCALED(a[1], a[2]);
                if (raw_only && raw[a[2]] == P_RAW_VALUE && raw[a[1]] == P_RAW_SINGLE_STORE)
                    raw[a[1]] = P_RAW_POINTER, changed = 1;
            } else if (op == P_IMUL && len >= 5 && PID(a[2]) && PID(a[3]) && PID(a[4])) {
                for (int k = 0; k < 2; k++) {
                    uint32_t x = a[3 + k], c = a[4 - k];
                    if (!scaled[a[2]] && joint[x] && !scaled[x] && (con[c] == 49 || (con[c] == 65 && joint[x] != P_RAW_JOINT)))
                        scaled[a[2]] = (uint8_t)(con[c] - 1), joint[a[2]] = joint[x], changed = 1;
                }
            } else if (op == P_SHL && len >= 5 && PID(a[2]) && PID(a[3]) && PID(a[4])) {
                if (!scaled[a[2]] && joint[a[3]] && joint[a[3]] != P_RAW_JOINT && !scaled[a[3]] && con[a[4]] == 7)
                    scaled[a[2]] = 64, joint[a[2]] = joint[a[3]], changed = 1;
            } else if ((op == P_IADD || op == P_ISUB || op == P_SHR || op == P_SAR || op == P_AND || op == P_OR) &&
                       len >= 5 && PID(a[2]) && PID(a[3]) && PID(a[4])) {
                PSCALED(a[2], a[3]);
                PSCALED(a[2], a[4]);
            }
            i += len;
        }
    }
    #undef PRAW
    #undef PJOINT
    #undef PSCALED
    #undef PID
    if (!found || two || !(found_joints | found_raw)) goto out;
    for (int kind = GFX_RES_UBO; kind <= GFX_RES_SSBO; kind++)
        for (int i = 0; i < s->nres[kind]; i++)
            if ((uint32_t)s->res[kind][i].binding + 1 == found_bind && s->res[kind][i].slot >= 0) {
                if (found_raw && (found_joints || found != 48 || kind != GFX_RES_UBO || s->res[kind][i].slot != 6))
                    continue;
                s->pal_raw_joints = found_raw;
                s->pal_stride = (uint8_t)found, s->pal_storage = kind == GFX_RES_SSBO;
                s->pal_slot = s->res[kind][i].slot, s->pal_joints = found_joints;
            }
out:
    free(isint), free(con), free(loc), free(block), free(joint), free(scaled), free(pointee), free(bind), free(raw);
}

static void reflect_palette(GfxShader *s) {
    s->pal_stride = 0, s->pal_slot = -1, s->pal_raw_joints = 0;
    reflect_palette_pass(s, 0);
    if (!s->pal_stride) reflect_palette_pass(s, 1);
}

// Storage buffers the shader adds into with float atomics get GFX_SSBO_FADD: an OpAtomicFAddEXT whose pointer leads
// (through access chains and copies) to the variable decorated with the buffer's binding. Their mirror ranges go back
// to guest memory as additions (vk_memory.c, write-back merge). Without VK_EXT_shader_atomic_float
// (gfx_shader_float_atomics 0: Radeons of RDNA 1 and 2) the translator makes the same add a compare-and-swap loop: an
// OpAtomicCompareExchange whose value is made from an OpFAdd. That counts as well. Unmarked (1.2.8 and before: the rule
// looked for a bit cast of the OpFAdd itself and found none of the translator's loops), such a sum went back as a
// plain value over the CPU's reset of it wherever a mirror holds it, where the native add's sums are merged.
static void mark_fadd_ssbos(GfxShader *s) {
    const uint32_t *w = s->spirv;
    uint64_t n = s->words;
    if (n < 5 || !s->nres[GFX_RES_SSBO]) return;
    uint32_t bound = w[3] < (1u << 20) ? w[3] : (1u << 20), nptr = 0, cptr = 64;
    uint32_t *from = calloc(bound, sizeof *from), *bind = calloc(bound, sizeof *bind), *ptr = malloc(cptr * sizeof *ptr);
    uint8_t *fsum = calloc(bound, 1);   // 1: a value made from an OpFAdd's result, or a pointer a sum was stored through
    if (!from || !bind || !ptr || !fsum) goto out;
    // A sum: an OpFAdd's result and what the translator's float-add loop makes of it before the swap. Its registers are
    // function variables, so the sum is stored into one and loaded back; then bit casts (and copies), and the select
    // that flushes a denormal sum to 0 (InstEmitAluHelper.FlushDenormal): OpBitcast(OpSelect(|x| < min, 0,
    // OpBitcast(OpLoad(%reg)))) with an OpStore %reg OpFAdd(...) before it. A store may come after its load in the
    // module's order (a loop), so three passes; the third collects the atomics.
    for (int pass = 0; pass < 3; pass++)
        for (uint64_t i = 5; i < n;) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            if (!len || i + len > n) break;
            const uint32_t *a = w + i + 1;
            if (pass == 0) {
                if (op == OP_DECORATE && len >= 4 && a[1] == 33 /* Binding */ && a[0] < bound) bind[a[0]] = a[2] + 1;
                if ((op == 65 || op == 66 || op == 67 || op == 83) && len >= 4 && a[1] < bound) from[a[1]] = a[2];
            }
            if (op == 129 /* OpFAdd */ && len >= 5 && a[1] < bound) fsum[a[1]] = 1;
            else if ((op == 124 /* OpBitcast */ || op == 83 /* OpCopyObject */ || op == 61 /* OpLoad */) && len >= 4 &&
                     a[1] < bound && a[2] < bound && fsum[a[2]])
                fsum[a[1]] = 1;
            else if (op == 169 /* OpSelect */ && len >= 6 && a[1] < bound &&
                     ((a[3] < bound && fsum[a[3]]) || (a[4] < bound && fsum[a[4]])))
                fsum[a[1]] = 1;
            else if (op == 62 /* OpStore */ && len >= 3 && a[0] < bound && a[1] < bound && fsum[a[1]])
                fsum[a[0]] = 1;
            int cas = op == 230 /* OpAtomicCompareExchange */ && len >= 9 && a[6] < bound && fsum[a[6]];
            if (pass == 2 && ((op == 6035 /* OpAtomicFAddEXT */ && len >= 4 && a[2] < bound) || (cas && a[2] < bound))) {
                if (nptr == cptr) {
                    uint32_t *q = realloc(ptr, (cptr *= 2) * sizeof *ptr);
                    if (!q) goto out;
                    ptr = q;
                }
                ptr[nptr++] = a[2];
            }
            i += len;
        }
    {   // DEBUG-CASLOG: REKARINA_CASLOG=1: every compare-and-swap of a shader with the opcodes that make its value (up to
        // three levels), to learn the translator's float-add loop
        static int caslog = -1;
        if (caslog < 0) caslog = cfg_get("REKARINA_CASLOG") != NULL;
        if (caslog) {
            uint32_t *def = calloc(bound, sizeof *def);   // result id -> word offset of its instruction
            for (uint64_t i = 5; def && i < n;) {
                uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
                if (!len || i + len > n) break;
                if (len >= 3 && op != OP_DECORATE && w[i + 2] < bound && op != 54 /* OpFunction */) def[w[i + 2]] = (uint32_t)i;
                if (op == 230 && len >= 9) {
                    char line[256];
                    int o = snprintf(line, sizeof line, "CASLOG shader %02x%02x%02x%02x: cas value %u", s->iid[0], s->iid[1], s->iid[2], s->iid[3], w[i + 7]);
                    uint32_t v = w[i + 7];
                    for (int lv = 0; lv < 4 && v < bound && def[v] && o < 200; lv++) {
                        uint32_t d = def[v], dop = w[d] & 0xffff, dlen = w[d] >> 16;
                        o += snprintf(line + o, sizeof line - (size_t)o, " <- op %u", dop);
                        v = dlen >= 4 ? w[d + 3] : 0;
                    }
                    rt_log("%s", line);
                }
                i += len;
            }
            free(def);
        }
    }
    int marked = 0, unbound = 0;
    for (uint32_t k = 0; k < nptr; k++) {
        uint32_t v = ptr[k];
        for (int step = 0; step < 64 && from[v] && from[v] < bound; step++) v = from[v];
        if (!bind[v]) {
            unbound++;
            continue;
        }
        for (int j = 0; j < s->nres[GFX_RES_SSBO]; j++)
            if (s->res[GFX_RES_SSBO][j].binding == bind[v] - 1) s->res[GFX_RES_SSBO][j].flags |= GFX_SSBO_FADD, marked++;
    }
    if (nptr && !gfx_shader_float_atomics) {   // the compare-and-swap path: which shaders' sums are marked (a few a run)
        static volatile int32_t said;
        if (__atomic_add_fetch(&said, 1, __ATOMIC_RELAXED) <= 24)
            rt_log("gfx_shader: %02x%02x%02x%02x: %u float sums by compare-and-swap, %d storage buffer bindings marked as "
                   "sums, %d through raw pointers", s->iid[0], s->iid[1], s->iid[2], s->iid[3], nptr, marked, unbound);
    }
out:
    free(from), free(bind), free(ptr), free(fsum);
}

// Every gradient sample (OpImageSampleExplicitLod with Grad) whose two gradients are each built from two components gets
// them transposed, dx = (a, c) and dy = (b, d) from dx = (a, b) and dy = (c, d), by two new OpCompositeConstruct before
// it. TotK's shaders fill a TXD's gradient registers per coordinate (du/dx, du/dy, dv/dx, dv/dy), and the translator
// (Ryujinx, InstEmitTexture EmitTxd) builds dx = (first two registers), dy = (last two) = (du/dx, du/dy) and
// (dv/dx, dv/dy): a mip level chosen from the wrong derivatives, too sharp on terrain faces turned across the screen,
// which crawled in patches that followed the faces (1.4.3, the Depths). REKARINA_TXD_TRANSPOSE=0 turns it off.
// Applied to the SPIR-V after it is loaded, so the shader cache is untouched.
enum { OP_COMPOSITE_CONSTRUCT = 80, OP_SAMPLE_EXPLICIT = 88, IO_GRAD = 4 };

static void patch_txd_transpose(GfxShader *s) {
    static int on = -1;
    static volatile int32_t n_logged;
    if (on < 0) {
        const char *e = cfg_get("REKARINA_TXD_TRANSPOSE");
        on = !(e && *e == '0');
    }
    uint32_t *w = s->spirv;
    uint64_t n = s->words;
    if (!on || n < 5) return;
    uint32_t bound = w[3] < (1u << 20) ? w[3] : (1u << 20);
    uint64_t *cc = calloc(bound, sizeof *cc);   // word index of a 2-constituent OpCompositeConstruct defining the id
    int found = 0;
    if (!cc) return;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) goto out;
        if (op == OP_COMPOSITE_CONSTRUCT && len == 5 && w[i + 2] < bound) cc[w[i + 2]] = i;
        if (op == OP_SAMPLE_EXPLICIT && len >= 8 && w[i + 5] == IO_GRAD && w[i + 6] < bound && w[i + 7] < bound &&
            cc[w[i + 6]] && cc[w[i + 7]] && w[cc[w[i + 6]] + 1] == w[cc[w[i + 7]] + 1])
            found++;
        i += len;
    }
    if (!found) goto out;
    uint32_t *o = malloc((n + (uint64_t)found * 10) * sizeof *o);
    if (!o) goto out;
    uint64_t k = 0;
    uint32_t next = w[3];
    for (uint64_t i = 0; i < 5; i++) o[k++] = w[i];
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OP_SAMPLE_EXPLICIT && len >= 8 && w[i + 5] == IO_GRAD && w[i + 6] < bound && w[i + 7] < bound &&
            cc[w[i + 6]] && cc[w[i + 7]] && w[cc[w[i + 6]] + 1] == w[cc[w[i + 7]] + 1]) {
            const uint32_t *dx = w + cc[w[i + 6]], *dy = w + cc[w[i + 7]];   // [hdr, type, id, a, b], [hdr, type, id, c, d]
            uint32_t ndx = next++, ndy = next++;
            o[k++] = 5u << 16 | OP_COMPOSITE_CONSTRUCT, o[k++] = dx[1], o[k++] = ndx, o[k++] = dx[3], o[k++] = dy[3];
            o[k++] = 5u << 16 | OP_COMPOSITE_CONSTRUCT, o[k++] = dx[1], o[k++] = ndy, o[k++] = dx[4], o[k++] = dy[4];
            for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
            o[k - len + 6] = ndx, o[k - len + 7] = ndy;
        } else {
            for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
        }
        i += len;
    }
    o[3] = next;
    free(s->spirv);
    s->spirv = o, s->words = k;
    if (plat_inc32(&n_logged) <= 4) rt_log("gfx_shader: %d gradient samples now read their derivatives per coordinate", found);
out:
    free(cc);
}

// DEBUG-DEPTHNDC: REKARINA_DEPTH_NDC=shader (REKARINA_MESH_NDC=shader the same; a test switch for Radeon RDNA 3 / 4,
// 2026-11-24): the last stage before the rasterizer of a draw (vertex, tessellation evaluation, geometry or mesh) maps
// the game's -w..w depth to Vulkan's 0..w itself, z = (z + w) / 2, and the draw's pipeline is made without
// VK_EXT_depth_clip_control's negativeOneToOne (vk_exec_draw.c prepare_draw / prepare_stages: the converted shader's
// twin is taken and the key carries depth_minus_w 0). Every pipeline here takes NVN's -w..w depth (NEAR_IS_MINUS_W, the
// game's mode) through negativeOneToOne; the other ports of the game (Longshot, ReLink) never do: their stages convert the
// depth themselves (eden's RuntimeInfo::convert_depth_mode) and keep the game's depth clamp. BatzZie's RX 7900 XTX draws
// the sun's cascade layers 1-2 as all 0 with clamp plus negativeOneToOne, through the native and the emulated mesh path
// alike, and fills them with the clamp off (his own Vulkan layer, 2026-11-24). Only for a game in the -w..w mode (OoT).
// shader: on; anything else (the default): off. It is NOT the fix for that card: his run of 2.0.0-rc.2 with the switch
// (2026-11-24: the log's line of the switch, over 3,000 shaders converted, none left) flickered as before, while the
// same build with the clamp off for the cascade draws (REKARINA_SHADOW_CLAMP=0) did not. So the clip space is not the
// cause; what the card gets wrong goes with the depth clamp itself (no near and far clip), and the answer is
// REKARINA_SHADOW_CLAMP's shader mode (gfx_shader_near_twin, vk_exec_draw.c shadow_clamp_mode). The switch stays as a
// test. The first start with it builds the pipelines of the converted stages anew.
int gfx_mesh_ndc_shader(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_env("REKARINA_DEPTH_NDC"), *m = cfg_env("REKARINA_MESH_NDC");
        const char *v = e && *e ? e : m;
        on = v && !strcmp(v, "shader");
        if (on)
            rt_log("gfx_shader: the last stage before the rasterizer converts the depth itself, its draws without "
                   "negativeOneToOne (REKARINA_DEPTH_NDC=shader; REKARINA_DEPTH_NDC=0: the driver converts it)");
    }
    return on;
}

// The conversion, on a copy of the module (the original stays for the draws where the stage is not the last):
// - a mesh shader: each store to its output block's Position (OpStore through an OpAccessChain of two indices into the
//   Output array of a struct whose member 0 is BuiltIn Position, as tools/xlate's mesh stage writes them:
//   mesh_vertices[n].gl_Position = vec4) gets z = (z + w) * 0.5 before it; stores to another member chosen by a constant
//   (the point size of patch 0040's point meshes) stay as they are; any other use of the block (a chain of another
//   length or to a member chosen at run time, a chain on the chain, a load, OpCopyMemory, a call argument, a word that
//   only looks like the id) and the module is left as it is.
// - a vertex or tessellation evaluation shader: before each OpReturn of the entry point the Position is loaded, converted
//   and stored back: an Output variable decorated BuiltIn Position (a vec4 of its own), or the member of an Output block
//   (gl_PerVertex: a struct one of whose members is BuiltIn Position, as tools/xlate's vertex stage declares it), reached
//   through an OpAccessChain (an int constant for the member and, where the module has none, an Output vec4 pointer type
//   are added before the first function);
// - a geometry shader: the same before each OpEmitVertex / OpEmitStreamVertex, and the unconverted value stored back
//   after it (a shader that emits twice from one write is not converted twice).
// One OpConstant 0.5 is added before the first function. NULL and *why when the module is not as expected.
// mode 0 is that conversion. Mode 1 (DEBUG-SHADOWCLAMP, gfx_shader_near_twin) writes at the same points
// z = z < -w ? -w : z instead, the depth held at the near plane of the -w..w clip space; mode 2 converts and then
// holds at 0. Both add an OpTypeBool where the module has none (mode 2 a constant 0.0 too).
enum { MN_TYPE_FLOAT = 22, MN_TYPE_VECTOR = 23, MN_TYPE_ARRAY = 28, MN_TYPE_POINTER = 32, MN_CONSTANT = 43,
       MN_FUNCTION = 54, MN_FUNCTION_END = 56, MN_VARIABLE = 59, MN_LOAD = 61, MN_STORE = 62, MN_ACCESS = 65,
       MN_ACCESS_IB = 66, MN_DECORATE = 71, MN_MEMBER_DECORATE = 72, MN_EXTRACT = 81, MN_INSERT = 82, MN_FADD = 129,
       MN_FMUL = 133, MN_EMIT = 218, MN_EMIT_STREAM = 220, MN_RETURN = 253, MN_ENTRY_POINT = 15, MN_SC_OUTPUT = 3,
       MN_DEC_BUILTIN = 11, MN_BI_POSITION = 0, MN_TYPE_BOOL = 20, MN_FNEGATE = 127, MN_SELECT = 169, MN_FLESS = 184,
       MN_FGREATER = 186, MN_LAND = 167 };

// DEBUG-SHADOWCLAMP: REKARINA_SHADOW_HOLD=<K> (a test for Radeon RDNA 3 / 4; 0, the default: every vertex in front of the
// near plane is held): with K > 0 a near twin holds a vertex only when w > 0 and z > -K * w, that is not behind the
// projection's eye and not closer to it than about 2 / (1 + K) of the near plane's distance (in a perspective
// projection z / w falls without bound as a point nears the eye); the others keep their depth and the near clip cuts
// their primitives. An RX 7900 XTX drew the two warped cascades wrong with the device's clamp AND with the hold of
// 2.0.0-rc.3, and right with neither: what breaks them is something among the geometry that lands on the near plane.
// K = 1 holds nothing (the clamp off); larger values hold more.
static float near_hold_k(void) {
    static float v = -1;
    if (v < 0) {
        const char *e = cfg_env("REKARINA_SHADOW_HOLD");
        float k = e && *e ? (float)atof(e) : 0;
        v = k > 0 ? k : 0;
        if (v > 0) rt_log("gfx_shader: a near twin holds a vertex only when w > 0 and z > -%g * w (REKARINA_SHADOW_HOLD)", (double)v);
    }
    return v;
}

// instructions whose words never use the block (debug, annotations, the module's header): not looked at
static int mn_annotation(uint32_t op) {
    return op == 3 || op == 4 || op == 5 || op == 6 || op == 7 || op == 8 || op == 10 || op == 11 || op == 14 ||
           op == 15 || op == 16 || op == 17 || op == MN_DECORATE || op == MN_MEMBER_DECORATE || op == 317 || op == 331 ||
           op == 332 || op == 5632 || op == 5633;
}

static volatile int32_t mn_converted, mn_left;

static uint32_t *ndc_convert(const uint32_t *w, uint64_t n, int stage, int mode, uint64_t *out_words, int *points,
                             const char **why) {
    int mesh = stage == GFX_STAGE_MS, gs = stage == GFX_STAGE_GS;
    *why = NULL, *points = 0;
    if (n < 5) return *why = "a module too short", NULL;
    uint32_t bound = w[3] < (1u << 20) ? w[3] : (1u << 20);
    uint8_t *kind = calloc(bound, 1);   // mesh: 1 the Position block struct, 2 its array, 3 a pointer to that, 4 the variable,
                                        // 5 a chain of two indices into it to Position, 7 to another member;
                                        // vertex: 6 an id decorated BuiltIn Position
    uint32_t *pointee = calloc(bound, sizeof *pointee);   // an Output pointer type's pointee
    uint32_t *acty = calloc(bound, sizeof *acty);         // a chain's result (pointer) type; a variable's pointer type
    uint8_t *vec4f = calloc(bound, 1);                    // a vector of 4 floats of 32 bits
    uint32_t *pmem = calloc(bound, sizeof *pmem);         // a struct with a member BuiltIn Position: that member + 1
    uint32_t *smem = calloc(bound, sizeof *smem);         // such a struct: the type of that member
    uint8_t *iscon = calloc(bound, 1);                    // an OpConstant of one word, and its value
    uint32_t *cval = calloc(bound, sizeof *cval);
    uint32_t *o = NULL;
    uint32_t f32 = 0, i32 = 0, entry = 0, pos = 0, posvec = 0, block = 0, bstruct = 0, ptrv4 = 0, tbool = 0;
    uint64_t first_fn = 0;
    int vars = 0, in_entry = 0;
    if (!kind || !pointee || !acty || !vec4f || !pmem || !smem || !iscon || !cval) { *why = "out of memory"; goto out; }
    for (uint64_t i = 5; i < n && !*why;) {   // definitions come before their uses in a module's order
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) { *why = "a malformed instruction"; break; }
        if (op == MN_ENTRY_POINT && len >= 3 && !entry) entry = w[i + 2];
        if (op == MN_TYPE_FLOAT && len == 3 && w[i + 2] == 32 && !f32) f32 = w[i + 1];
        if (op == MN_TYPE_BOOL && len == 2 && !tbool) tbool = w[i + 1];
        if (op == MN_TYPE_VECTOR && len == 4 && w[i + 1] < bound && f32 && w[i + 2] == f32 && w[i + 3] == 4) vec4f[w[i + 1]] = 1;
        if (op == MN_MEMBER_DECORATE && len >= 5 && w[i + 1] < bound && w[i + 3] == MN_DEC_BUILTIN && w[i + 4] == MN_BI_POSITION) {
            if (w[i + 2] == 0) kind[w[i + 1]] = 1;
            if (w[i + 2] < 64) pmem[w[i + 1]] = w[i + 2] + 1;
        }
        if (op == MN_DECORATE && len >= 4 && w[i + 1] < bound && w[i + 2] == MN_DEC_BUILTIN && w[i + 3] == MN_BI_POSITION)
            kind[w[i + 1]] = 6;
        if (op == 21 /* OpTypeInt */ && len == 4 && w[i + 2] == 32 && !i32) i32 = w[i + 1];
        if (op == 30 /* OpTypeStruct */ && len >= 2 && w[i + 1] < bound && pmem[w[i + 1]] && len > 1 + pmem[w[i + 1]])
            smem[w[i + 1]] = w[i + 1 + pmem[w[i + 1]]];
        if (op == MN_TYPE_ARRAY && len == 4 && w[i + 1] < bound && w[i + 2] < bound && kind[w[i + 2]] == 1) kind[w[i + 1]] = 2;
        if (op == MN_TYPE_POINTER && len == 4 && w[i + 1] < bound && w[i + 3] < bound) {
            if (w[i + 2] == MN_SC_OUTPUT) pointee[w[i + 1]] = w[i + 3];
            if (w[i + 2] == MN_SC_OUTPUT && kind[w[i + 3]] == 2) kind[w[i + 1]] = 3;
            if (w[i + 2] == MN_SC_OUTPUT && vec4f[w[i + 3]] && !ptrv4) ptrv4 = w[i + 1];   // an Output vec4 pointer type
        }
        if (op == MN_FUNCTION && !first_fn) first_fn = i;
        if (op == MN_FUNCTION && len >= 3) in_entry = w[i + 2] == entry;
        uint64_t used_from = 1;   // the words of this instruction that are looked at for a use of the mesh block
        if (!mesh || mn_annotation(op)) {
            used_from = len;
            if (!mesh && op == MN_VARIABLE && len >= 4 && w[i + 1] < bound && w[i + 2] < bound && w[i + 3] == MN_SC_OUTPUT &&
                kind[w[i + 2]] == 6) {   // the vertex stages' Position variable: a vec4 of floats of its own
                if (pos || block) { *why = "two Position variables"; break; }
                if (!vec4f[pointee[w[i + 1]]]) { *why = "a Position that is no vec4 of floats"; break; }
                pos = w[i + 2], posvec = pointee[w[i + 1]];
            }
            if (!mesh && op == MN_VARIABLE && len >= 4 && w[i + 1] < bound && w[i + 2] < bound && w[i + 3] == MN_SC_OUTPUT &&
                pointee[w[i + 1]] < bound && pmem[pointee[w[i + 1]]]) {   // an Output block holding the Position
                if (pos || block) { *why = "two Position variables"; break; }
                bstruct = pointee[w[i + 1]];
                if (smem[bstruct] >= bound || !vec4f[smem[bstruct]]) { *why = "a Position member that is no vec4 of floats"; break; }
                block = w[i + 2], posvec = smem[bstruct];
            }
        } else if (op == MN_VARIABLE && len >= 4 && w[i + 1] < bound && w[i + 2] < bound && kind[w[i + 1]] == 3 &&
                   w[i + 3] == MN_SC_OUTPUT) {
            kind[w[i + 2]] = 4, vars++;
            used_from = len;
        } else if ((op == MN_ACCESS || op == MN_ACCESS_IB) && len >= 4 && w[i + 3] < bound && kind[w[i + 3]] == 4) {
            if (len != 6 || w[i + 2] >= bound) { *why = "a chain into the block of another length"; break; }
            // the member: Position (0), or another one (the point size of patch 0040's point meshes): stored as it is
            if (w[i + 5] >= bound || !iscon[w[i + 5]]) { *why = "a chain to a member chosen at run time"; break; }
            kind[w[i + 2]] = cval[w[i + 5]] == 0 ? 5 : 7, acty[w[i + 2]] = w[i + 1];
            used_from = 4;   // the indices
        } else if (op == MN_STORE && len == 3 && w[i + 1] < bound && (kind[w[i + 1]] == 5 || kind[w[i + 1]] == 7)) {
            if (kind[w[i + 1]] == 5) (*points)++;
            used_from = 2;   // the value
        }
        if (op == MN_CONSTANT && len == 4 && w[i + 2] < bound) iscon[w[i + 2]] = 1, cval[w[i + 2]] = w[i + 3];
        for (uint64_t j = used_from; j < len && !*why; j++)
            if (w[i + j] < bound && (kind[w[i + j]] == 4 || kind[w[i + j]] == 5 || kind[w[i + j]] == 7))
                *why = "another use of the block";
        if (!mesh && (gs ? op == MN_EMIT || op == MN_EMIT_STREAM : op == MN_RETURN && in_entry)) (*points)++;
        i += len;
    }
    if (!*why && !f32) *why = "no float type";
    if (!*why && !first_fn) *why = "no function";
    if (!*why && mesh && !vars) *why = "no Position block";
    if (!*why && !mesh && !pos && !block) *why = "no Position output";
    if (!*why && block && !i32) *why = "no 32-bit int type";
    if (!*why && !*points) *why = mesh ? "no store to the block" : gs ? "no vertex emitted" : "no return";
    if (!*why && mesh)
        for (uint32_t id = 0; id < bound && !*why; id++)
            if (kind[id] == 5 && (acty[id] >= bound || !vec4f[pointee[acty[id]]])) *why = "a chain of an unknown type";
    if (*why) goto out;
    o = malloc((n + 32 + (uint64_t)*points * 96) * sizeof *o);
    if (!o) { *why = "out of memory"; goto out; }
    uint64_t k = 0;
    uint32_t next = w[3], half = mode != 1 ? next++ : 0, cmem = block ? next++ : 0, newptr = block && !ptrv4 ? next++ : 0;
    float hk = mode ? near_hold_k() : 0;
    uint32_t zero = mode == 2 || hk > 0 ? next++ : 0, newbool = mode && !tbool ? next++ : 0, limc = hk > 0 ? next++ : 0;
    if (newbool) tbool = newbool;
    if (newptr) ptrv4 = newptr;
    in_entry = 0;
    for (uint64_t i = 0; i < 5; i++) o[k++] = w[i];
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (i == first_fn) {
            if (half) o[k++] = 4u << 16 | MN_CONSTANT, o[k++] = f32, o[k++] = half, o[k++] = 0x3f000000u;   // 0.5f
            if (zero) o[k++] = 4u << 16 | MN_CONSTANT, o[k++] = f32, o[k++] = zero, o[k++] = 0;             // 0.0f
            if (limc) {   // the guard's factor of w: -K in the -w..w space, (1 - K) / 2 after the conversion
                float lv = mode == 1 ? -hk : (1.0f - hk) * 0.5f;
                uint32_t lb;
                memcpy(&lb, &lv, 4);
                o[k++] = 4u << 16 | MN_CONSTANT, o[k++] = f32, o[k++] = limc, o[k++] = lb;
            }
            if (newbool) o[k++] = 2u << 16 | MN_TYPE_BOOL, o[k++] = newbool;
            if (cmem) o[k++] = 4u << 16 | MN_CONSTANT, o[k++] = i32, o[k++] = cmem, o[k++] = pmem[bstruct] - 1;   // the member
            if (newptr) o[k++] = 4u << 16 | MN_TYPE_POINTER, o[k++] = newptr, o[k++] = MN_SC_OUTPUT, o[k++] = posvec;
        }
        if (op == MN_FUNCTION && len >= 3) in_entry = w[i + 2] == entry;
        uint32_t vec4 = 0, val = 0, ptr = 0;
        if (mesh && op == MN_STORE && len == 3 && w[i + 1] < bound && kind[w[i + 1]] == 5)
            vec4 = pointee[acty[w[i + 1]]], val = w[i + 2], ptr = w[i + 1];
        int emit = gs && (op == MN_EMIT || op == MN_EMIT_STREAM);
        int epilogue = !mesh && (emit || (!gs && op == MN_RETURN && in_entry));
        if (epilogue) {   // the vertex stages: the Position's value now (through a chain into the block, or the variable)
            ptr = pos;
            if (block) ptr = next++, o[k++] = 5u << 16 | MN_ACCESS, o[k++] = ptrv4, o[k++] = ptr, o[k++] = block, o[k++] = cmem;
            vec4 = posvec, val = next++;
            o[k++] = 4u << 16 | MN_LOAD, o[k++] = vec4, o[k++] = val, o[k++] = ptr;
        }
        if (vec4) {
            uint32_t z = next++, ww = next++, h = z, nv = next++;
            o[k++] = 5u << 16 | MN_EXTRACT, o[k++] = f32, o[k++] = z, o[k++] = val, o[k++] = 2;
            o[k++] = 5u << 16 | MN_EXTRACT, o[k++] = f32, o[k++] = ww, o[k++] = val, o[k++] = 3;
            if (mode != 1) {   // z = (z + w) / 2
                uint32_t sum = next++;
                h = next++;
                o[k++] = 5u << 16 | MN_FADD, o[k++] = f32, o[k++] = sum, o[k++] = z, o[k++] = ww;
                o[k++] = 5u << 16 | MN_FMUL, o[k++] = f32, o[k++] = h, o[k++] = sum, o[k++] = half;
            }
            if (mode) {   // z = z < near ? near : z, near -w or (converted) 0; a NaN stays one, so its primitive is clipped
                uint32_t nearz = zero, lt = next++, held = next++;
                if (mode == 1) nearz = next++, o[k++] = 4u << 16 | MN_FNEGATE, o[k++] = f32, o[k++] = nearz, o[k++] = ww;
                o[k++] = 5u << 16 | MN_FLESS, o[k++] = tbool, o[k++] = lt, o[k++] = h, o[k++] = nearz;
                if (limc) {   // REKARINA_SHADOW_HOLD: and w > 0, and z > factor * w
                    uint32_t wpos = next++, lim = next++, nf = next++, a1 = next++, a2 = next++;
                    o[k++] = 5u << 16 | MN_FGREATER, o[k++] = tbool, o[k++] = wpos, o[k++] = ww, o[k++] = zero;
                    o[k++] = 5u << 16 | MN_FMUL, o[k++] = f32, o[k++] = lim, o[k++] = ww, o[k++] = limc;
                    o[k++] = 5u << 16 | MN_FGREATER, o[k++] = tbool, o[k++] = nf, o[k++] = h, o[k++] = lim;
                    o[k++] = 5u << 16 | MN_LAND, o[k++] = tbool, o[k++] = a1, o[k++] = lt, o[k++] = wpos;
                    o[k++] = 5u << 16 | MN_LAND, o[k++] = tbool, o[k++] = a2, o[k++] = a1, o[k++] = nf;
                    lt = a2;
                }
                o[k++] = 6u << 16 | MN_SELECT, o[k++] = f32, o[k++] = held, o[k++] = lt, o[k++] = nearz, o[k++] = h;
                h = held;
            }
            o[k++] = 6u << 16 | MN_INSERT, o[k++] = vec4, o[k++] = nv, o[k++] = h, o[k++] = val, o[k++] = 2;
            o[k++] = 3u << 16 | MN_STORE, o[k++] = ptr, o[k++] = nv;
        }
        if (!vec4 || epilogue)   // a mesh store is replaced by the converted one; a return or an emit stays
            for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
        if (emit) o[k++] = 3u << 16 | MN_STORE, o[k++] = ptr, o[k++] = val;   // the value as the shader left it
        i += len;
    }
    o[3] = next;
    *out_words = k;
out:
    free(kind), free(pointee), free(acty), free(vec4f), free(pmem), free(smem), free(iscon), free(cval);
    if (*why) free(o), o = NULL;
    return o;
}

// After a shader is loaded and reflected: with the switch on, the stages that can be last before the rasterizer get a
// twin, the same shader with the converted module and its own key, which the draws take where the stage is the last
// (gfx_shader_ndc_twin); the shaders left without one are counted, the first 4 logged with their reason.
static void ndc_twin_make(GfxShader *s) {
    static volatile int32_t n_logged, n_left_logged;
    s->ndc_twin = NULL;
    if (!gfx_mesh_ndc_shader() || (s->stage != GFX_STAGE_VS && s->stage != GFX_STAGE_TES && s->stage != GFX_STAGE_GS &&
                                    s->stage != GFX_STAGE_MS))
        return;
    uint64_t words = 0;
    int points = 0;
    const char *why = NULL;
    uint32_t *code = ndc_convert(s->spirv, s->words, s->stage, 0, &words, &points, &why);
    GfxShader *t = code ? malloc(sizeof *t) : NULL;
    if (!t) {
        free(code);
        plat_inc32(&mn_left);
        if (plat_inc32(&n_left_logged) <= 4)
            rt_log("gfx_shader: a %s shader (key %02x%02x%02x%02x%02x%02x%02x%02x) keeps its depth to negativeOneToOne: %s "
                   "(REKARINA_DEPTH_NDC)", s->stage == GFX_STAGE_MS ? "mesh" : s->stage == GFX_STAGE_GS ? "geometry" : "vertex",
                   s->key[0], s->key[1], s->key[2], s->key[3], s->key[4], s->key[5], s->key[6], s->key[7],
                   why ? why : "out of memory");
        return;
    }
    *t = *s;   // the reflection is shared: the twin is freed with s, its own module only (shader_free)
    t->next = NULL, t->ndc_twin = NULL, t->ndc_done = 1;
    t->spirv = code, t->words = words;
    t->key[31] ^= 0x5a;   // its own pipelines and pipeline libraries
    static const uint8_t none[32];
    if (memcmp(t->iid, none, 32)) t->iid[31] ^= 0x5a;   // and no record of the pipeline files that a start would load
                                                        // the original's module for (an own shader keeps its zero id)
    s->ndc_twin = t;
    int32_t done = plat_inc32(&mn_converted);
    if (plat_inc32(&n_logged) <= 4 || !(done & 255))
        rt_log("gfx_shader: a %s shader converts the depth at %d points; %d shaders so far, %d left to negativeOneToOne "
               "(REKARINA_DEPTH_NDC)", s->stage == GFX_STAGE_MS ? "mesh" : s->stage == GFX_STAGE_GS ? "geometry" : "vertex",
               points, (int)done, (int)__atomic_load_n(&mn_left, __ATOMIC_RELAXED));
}

int gfx_shader_ndc_done(const GfxShader *s) { return s && s->ndc_done; }
const GfxShader *gfx_shader_ndc_twin(const GfxShader *s) { return s ? s->ndc_twin : NULL; }

// DEBUG-SHADOWCLAMP: REKARINA_SHADOW_CLAMP=shader (vk_exec_draw.c shadow_clamp_mode, where the why is). The game draws
// its sun shadow maps with the depth clamp: what lies between the sun and a cascade's near plane is not clipped away,
// it lands on the near plane and still casts its shadow (a third of the nearest cascade's texels in the field hold
// such a caster). The twin does that part in the shader so that the draw can go WITHOUT the device's clamp, with the
// near and far clip on: every Position it writes gets z = max(z, near) in clip space, near = -w (or 0 after the
// conversion of an ndc twin, converted 1). What that keeps and what it changes against the device's clamp:
// - a primitive wholly in front of the near plane lies on it, as with the clamp (depth 0, the same cover);
// - a primitive that crosses the near plane is drawn whole too, but its depth runs from 0 at the moved vertices to
//   the others' own depth, so between the crossing and those vertices it lies a little deeper than the clamp's
//   (which is 0 up to the crossing and the true depth after it): only texels of such crossing triangles differ;
// - the far side is clipped, where the clamp writes depth 1.0 into a map cleared to 1.0 under a LESS test: the same map;
// - a vertex behind the projection's eye (w < 0; cascades 1 and 2 carry a perspective warp) gets z = -w, which is
//   beyond the far plane (-w > w there), so the far clip cuts its primitive exactly where w crosses 0, the place a
//   rasterizer without a near clip must cut it at;
// - a NaN stays a NaN (ordered compare), so its primitive is clipped instead of landing on the near plane.
// Made at the first call for (s, converted), under one lock, from the shader's words (unpacked and pinned for the
// calling thread when they are parked); it has its own key and input id, so its own pipelines and no pipeline-file
// record. NULL where the module is not as ndc_convert expects: logged with the reason, the first 4.
static PlatMutex near_lock = PLAT_MUTEX_INIT;
const GfxShader *gfx_shader_near_twin(const GfxShader *cs, int converted) {
    static volatile int32_t n_made, n_left;
    GfxShader *s = (GfxShader *)cs;
    int c = converted != 0;
    if (!s || (s->stage != GFX_STAGE_VS && s->stage != GFX_STAGE_TES && s->stage != GFX_STAGE_GS && s->stage != GFX_STAGE_MS))
        return NULL;
    if (__atomic_load_n(&s->near_tried[c], __ATOMIC_ACQUIRE)) return __atomic_load_n(&s->near_twin[c], __ATOMIC_ACQUIRE);
    plat_mutex_lock(&near_lock);
    if (!s->near_tried[c]) {
        uint64_t n = 0, words = 0;
        int points = 0;
        const char *why = NULL;
        const uint32_t *w = gfx_shader_spirv(s, &n);
        uint32_t *code = w ? ndc_convert(w, n, s->stage, c ? 2 : 1, &words, &points, &why) : NULL;
        GfxShader *t = code ? malloc(sizeof *t) : NULL;
        if (t) {
            *t = *s;   // the reflection is shared: the twin is freed with s, its own module only (shader_free)
            t->next = NULL, t->ndc_twin = NULL, t->ndc_done = (uint8_t)c;
            t->near_twin[0] = t->near_twin[1] = NULL, t->near_tried[0] = t->near_tried[1] = 1;
            t->spirv = code, t->words = words;
            t->zcode = NULL, t->zsize = 0, t->pins = 0, t->code_used = 0, t->parkable = 0;   // never parked
            t->key[31] ^= c ? 0x3c : 0xa5;
            static const uint8_t none[32];
            if (memcmp(t->iid, none, 32)) t->iid[31] ^= c ? 0x3c : 0xa5;
            __atomic_store_n(&s->near_twin[c], t, __ATOMIC_RELEASE);
            int32_t made = plat_inc32(&n_made);
            if (made <= 4 || !(made & 63))
                rt_log("gfx_shader: a %s shader holds the depth at the near plane itself at %d points%s; %d such shaders so "
                       "far, %d left to the device's clamp (REKARINA_SHADOW_CLAMP)",
                       s->stage == GFX_STAGE_MS ? "mesh" : s->stage == GFX_STAGE_GS ? "geometry" : "vertex", points,
                       c ? " and converts it" : "", (int)made, (int)__atomic_load_n(&n_left, __ATOMIC_RELAXED));
        } else {
            free(code);
            if (plat_inc32(&n_left) <= 4)
                rt_log("gfx_shader: a %s shader (key %02x%02x%02x%02x%02x%02x%02x%02x) keeps the device's depth clamp: %s "
                       "(REKARINA_SHADOW_CLAMP)", s->stage == GFX_STAGE_MS ? "mesh" : s->stage == GFX_STAGE_GS ? "geometry" : "vertex",
                       s->key[0], s->key[1], s->key[2], s->key[3], s->key[4], s->key[5], s->key[6], s->key[7],
                       why ? why : "out of memory");
        }
        __atomic_store_n(&s->near_tried[c], 1, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&near_lock);
    return s->near_twin[c];
}

// ---- arrays over the texture pool (gfx.h GFX_POOL_SET)
// The translator declares such an array with 32 elements in set 0 and clamps the index it takes from the handle:
// %i = OpExtInst %uint GLSL.std.450 UMin %id %c31 (texture id: handle & 0xfffff; sampler id: handle >> 20), maybe
// behind OpBitcasts. Each one becomes an array of the pool's size in set GFX_POOL_SET at its kind's binding, and the
// clamps of its indexing take the new last index. The variables move to the end of the global section, after the
// widened array and pointer types declared there. 0 when the module is not as expected (nothing is changed).
enum { PO_EXT_IMPORT = 11, PO_EXT_INST = 12, PO_CONSTANT = 43, PO_FUNCTION = 54, PO_ACCESS = 65, PO_ACCESS_IB = 66,
       PO_BITCAST = 124, PO_UMIN = 38, PO_SMIN = 39, PO_DEC_BINDING = 33, PO_DEC_SET = 34, PO_SC_UNIFORM_CONSTANT = 0 };

static int patch_pool_arrays(GfxShader *s) {
    uint32_t *w = s->spirv;
    uint64_t n = s->words;
    if (n < 5 || w[3] >= (1u << 22)) return 0;
    uint32_t bound = w[3], glsl = 0, nvar = 0, var[8];
    int8_t vkind[8];
    uint64_t *def = calloc(bound, sizeof *def), *setw = calloc(bound, sizeof *setw), *bindw = calloc(bound, sizeof *bindw);
    uint64_t first_fn = 0, *clamp = NULL;   // word positions of the clamp constants to replace
    uint32_t nclamp = 0, *clamp_n = NULL;   // per clamp: the new last index
    int ok = 0;
    if (!def || !setw || !bindw) goto out;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) goto out;
        if (op == PO_EXT_IMPORT && len >= 3 && !strncmp((const char *)&w[i + 2], "GLSL.std.450", (len - 2) * 4)) glsl = w[i + 1];
        if (op == OP_DECORATE && len >= 4 && w[i + 1] < bound) {
            if (w[i + 2] == PO_DEC_SET) setw[w[i + 1]] = i + 3;
            if (w[i + 2] == PO_DEC_BINDING) bindw[w[i + 1]] = i + 3;
        }
        if ((op == OP_TYPE_ARRAY || op == OP_TYPE_POINTER) && len >= 4 && w[i + 1] < bound) def[w[i + 1]] = i;
        if ((op == PO_CONSTANT || op == OP_VARIABLE || op == PO_BITCAST || op == PO_EXT_INST) && len >= 4 && w[i + 2] < bound)
            def[w[i + 2]] = i;
        if (op == PO_FUNCTION && !first_fn) first_fn = i;
        i += len;
    }
    if (!first_fn) goto out;
    for (uint32_t id = 1; id < bound; id++) {   // the pool variables: set 0, a binding the reflection named
        uint64_t d = def[id];
        if (!d || (w[d] & 0xffff) != OP_VARIABLE || !bindw[id] || !setw[id] || w[setw[id]] != 0) continue;
        for (int k = 0; k < s->npool; k++)
            if (w[bindw[id]] == s->pool_bind[k] && nvar < 8) var[nvar] = id, vkind[nvar++] = (int8_t)s->pool_kind[k];
    }
    if (!nvar) goto out;
    uint32_t arr_of[8], elem[8], lent[8], oldlen[8];   // per variable: its array type, element type, length's type
    for (uint32_t v = 0; v < nvar; v++) {
        uint64_t d = def[var[v]], dp = def[w[d + 1]];
        if (!dp || (w[dp] & 0xffff) != OP_TYPE_POINTER || w[dp + 2] != PO_SC_UNIFORM_CONSTANT) goto out;
        uint64_t da = def[w[dp + 3]];
        if (!da || (w[da] & 0xffff) != OP_TYPE_ARRAY) goto out;
        uint64_t dl = def[w[da + 3]];
        if (!dl || (w[dl] & 0xffff) != PO_CONSTANT || (w[dl] >> 16) != 4) goto out;
        arr_of[v] = w[dp + 3], elem[v] = w[da + 2], lent[v] = w[dl + 1], oldlen[v] = w[dl + 3];
    }
    (void)arr_of;
    // The clamps: an index of an access chain into a pool variable, through OpBitcasts, from UMin / SMin with the old
    // last index as one operand.
    clamp = malloc(sizeof *clamp * 256), clamp_n = malloc(sizeof *clamp_n * 256);
    if (!clamp || !clamp_n) goto out;
    for (uint64_t i = first_fn; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == PO_ACCESS || op == PO_ACCESS_IB) && len >= 5) {
            uint32_t v = 0;
            while (v < nvar && var[v] != w[i + 3]) v++;
            if (v < nvar) {
                uint32_t idx = w[i + 4], want = vkind[v] == GFX_POOL_SAMP ? GFX_POOL_SAMPLERS - 1 : GFX_POOL_TEXTURES - 1;
                for (int step = 0; step < 4 && idx < bound && def[idx] && (w[def[idx]] & 0xffff) == PO_BITCAST; step++)
                    idx = w[def[idx] + 3];
                uint64_t m = idx < bound ? def[idx] : 0;
                if (m && (w[m] & 0xffff) == PO_EXT_INST && (w[m] >> 16) == 7 && w[m + 3] == glsl &&
                    (w[m + 4] == PO_UMIN || w[m + 4] == PO_SMIN))
                    for (int o = 5; o <= 6; o++) {
                        uint64_t c = w[m + o] < bound ? def[w[m + o]] : 0;
                        if (c && (w[c] & 0xffff) == PO_CONSTANT && (w[c] >> 16) == 4 && w[c + 3] == oldlen[v] - 1) {
                            uint32_t j = 0;
                            while (j < nclamp && clamp[j] != m + o) j++;
                            if (j == nclamp && nclamp < 256) clamp[nclamp] = m + o, clamp_n[nclamp++] = want;
                        }
                    }
            }
        }
        i += len;
    }
    // New declarations: per variable a length constant, the array and the pointer; per clamp a constant of the clamp's
    // type (the old constant's), shared when equal.
    uint32_t next = bound, extra[8 * 12 + 256 * 4], ne = 0, newptr[8];
    uint32_t ctype[256], cval[256], cid[256], nc = 0;
    for (uint32_t j = 0; j < nclamp; j++) {
        uint32_t t = w[def[w[clamp[j]]] + 1], val = clamp_n[j], k = 0;
        while (k < nc && !(ctype[k] == t && cval[k] == val)) k++;
        if (k == nc) {
            ctype[nc] = t, cval[nc] = val, cid[nc++] = next++;
            extra[ne++] = 4u << 16 | PO_CONSTANT, extra[ne++] = t, extra[ne++] = cid[k], extra[ne++] = val;
        }
        clamp_n[j] = cid[k];   // now the id that replaces the clamp operand
    }
    for (uint32_t v = 0; v < nvar; v++) {
        uint32_t len = vkind[v] == GFX_POOL_SAMP ? GFX_POOL_SAMPLERS : GFX_POOL_TEXTURES, lc = next++, at = next++;
        newptr[v] = next++;
        extra[ne++] = 4u << 16 | PO_CONSTANT, extra[ne++] = lent[v], extra[ne++] = lc, extra[ne++] = len;
        extra[ne++] = 4u << 16 | OP_TYPE_ARRAY, extra[ne++] = at, extra[ne++] = elem[v], extra[ne++] = lc;
        extra[ne++] = 4u << 16 | OP_TYPE_POINTER, extra[ne++] = newptr[v], extra[ne++] = PO_SC_UNIFORM_CONSTANT,
        extra[ne++] = at;
    }
    uint32_t *o = malloc((n + ne) * sizeof *o);
    if (!o) goto out;
    uint64_t k = 0;
    for (uint64_t i = 0; i < 5; i++) o[k++] = w[i];
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, v = nvar;
        if (op == OP_VARIABLE) {
            v = 0;
            while (v < nvar && var[v] != w[i + 2]) v++;
        }
        if (i == first_fn) {   // the declarations, then the pool variables with their new types
            memcpy(o + k, extra, ne * sizeof *o), k += ne;
            for (uint32_t u = 0; u < nvar; u++) {
                uint64_t d = def[var[u]];
                for (uint32_t j = 0; j < (w[d] >> 16); j++) o[k++] = w[d + j];
                o[k - (w[d] >> 16) + 1] = newptr[u];
            }
        }
        if (v < nvar) {   // moved to the end of the global section
            i += len;
            continue;
        }
        for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
        if (op == OP_DECORATE && len >= 4) {
            for (uint32_t u = 0; u < nvar; u++)
                if (w[i + 1] == var[u]) {
                    if (w[i + 2] == PO_DEC_SET) o[k - len + 3] = GFX_POOL_SET;
                    if (w[i + 2] == PO_DEC_BINDING) o[k - len + 3] = (uint32_t)vkind[u];
                }
        }
        if (op == PO_EXT_INST)
            for (uint32_t j = 0; j < nclamp; j++)
                if (clamp[j] >= i && clamp[j] < i + len) o[k - len + (clamp[j] - i)] = clamp_n[j];
        i += len;
    }
    o[3] = next;
    free(s->spirv);
    s->spirv = o, s->words = k;
    for (uint32_t v = 0; v < nvar; v++) s->pool_mask |= 1u << vkind[v];
    ok = 1;
    static volatile int32_t n_logged;
    if (plat_inc32(&n_logged) <= 3)
        rt_log("gfx_shader: %u texture pool arrays widened to the pool (set %d), %u index clamps moved", nvar, GFX_POOL_SET,
               nclamp);
out:
    free(def), free(setw), free(bindw), free(clamp), free(clamp_n);
    return ok;
}

// ---- non-uniform descriptor indexing (gfx_shader_nonuniform, REKARINA_NONUNIFORM)
// The translator indexes arrays of textures and samplers (the texture pool's, patch_pool_arrays, and bound-slot
// arrays) with an index it computes from a handle, and never decorates such an access NonUniform: tools/xlate/Program.cs
// leaves Ryujinx's QueryHostSupportsShaderNonUniformIndexing at false. Where the handle is read from per-pixel data (an
// entry of a light list at an address made from the pixel's position: the clustered lights' shadow maps, the water's
// light handles), the lanes of one wave index different elements. NVIDIA's hardware takes a descriptor per lane either
// way; AMD keeps a descriptor in scalar registers, and its compiler, told the index is the same for the whole wave,
// takes the first active lane's element for all of them: another light's shadow map or texture for part of the wave,
// changing as the waves fall differently from frame to frame (Longshot 7315957c indexes OoT's per-light shadow arrays
// NonUniform for this). Mode 1 decorates every access chain into such an array whose index depends on a per-invocation
// value: an Input variable, an atomic's result or a subgroup election, through any arithmetic, a load at an address made
// from one, a function variable stored from one, a call's argument or result; with it the element's load and the
// sampled image made from that, and the module gets the extension and the capabilities. Mode 2 decorates every access
// with a computed index. The module's ids and everything else stay as they were.
int gfx_shader_nonuniform;   // gfx.h: 0 off, 1 per-invocation indices, 2 every computed index (vk_device.c)

enum { NU_TAINT = 1, NU_TYPE = 2, NU_ARRVAR = 4, NU_CONST = 8, NU_LOCAL = 16, NU_MARK = 32, NU_RET = 64 };

static void patch_nonuniform(GfxShader *s) {
    int mode = gfx_shader_nonuniform;
    uint32_t *w = s->spirv;
    uint64_t n = s->words;
    if (!mode || n < 5 || w[3] >= (1u << 22)) return;
    uint32_t bound = w[3];
    uint8_t *f = calloc(bound, 1);
    uint32_t *base = calloc(bound, sizeof *base), *pfirst = calloc(bound, sizeof *pfirst), *pcount = calloc(bound, sizeof *pcount);
    uint32_t *params = NULL, nparams = 0;
    uint8_t *imgtype = calloc(bound, 1), *arrtype = calloc(bound, 1), *ptrarr = calloc(bound, 1);
    if (!f || !base || !pfirst || !pcount || !imgtype || !arrtype || !ptrarr) goto out;
    params = malloc(sizeof *params * 4096);
    if (!params) goto out;
    int have_cap_nu = 0, have_cap_arr = 0, have_ext = 0;
    uint64_t first_fn = 0;
    uint32_t cur_fn = 0;
    // Declarations: types, the image arrays and their variables, constants, Input variables, parameters per function.
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) goto out;
        const uint32_t *a = w + i + 1;
        if (op == 17 && len == 2 && a[0] == 5301) have_cap_nu = 1;
        if (op == 17 && len == 2 && a[0] == 5307) have_cap_arr = 1;
        if (op == 10 && len >= 2 && !strncmp((const char *)a, "SPV_EXT_descriptor_indexing", (len - 1) * 4)) have_ext = 1;
        if (((op >= 19 && op <= 39) || op == 4456 || op == 5358) && len >= 2 && a[0] < bound) {   // OpType*, cooperative matrices
            f[a[0]] |= NU_TYPE;
            // an image that is sampled (Sampled 1), a sampler, a sampled image
            if ((op == 25 && len >= 9 && a[6] == 1) || op == 26 || op == 27) imgtype[a[0]] = 1;
            if ((op == 28 || op == 29) && len >= 3 && a[1] < bound && imgtype[a[1]]) arrtype[a[0]] = 1;
            if (op == 32 && len >= 4 && a[2] < bound && arrtype[a[2]]) ptrarr[a[0]] = 1;
        }
        if (op >= 41 && op <= 52 && len >= 3 && a[1] < bound) f[a[1]] |= NU_CONST;   // constants, spec constants
        if (op == OP_VARIABLE && len >= 4 && a[1] < bound) {
            if (a[0] < bound && ptrarr[a[0]]) f[a[1]] |= NU_ARRVAR;
            if (a[2] == SC_INPUT) f[a[1]] |= NU_TAINT;
            if (a[2] == 7 /* Function */ || a[2] == 6 /* Private */ || a[2] == SC_OUTPUT) f[a[1]] |= NU_LOCAL;
        }
        if (op == 54 && len >= 5) {
            cur_fn = a[1] < bound ? a[1] : 0;
            if (!first_fn) first_fn = i;
            if (cur_fn) pfirst[cur_fn] = nparams;
        }
        if (op == 55 && len >= 3 && cur_fn && a[1] < bound && nparams < 4096) params[nparams++] = a[1], pcount[cur_fn]++;
        if ((op == 65 || op == 66) && len >= 4 && a[1] < bound && a[2] < bound)   // the variable an access chain is into
            base[a[1]] = base[a[2]] ? base[a[2]] : a[2];
        i += len;
    }
    if (!first_fn) goto out;
    // Taint: forward over the function bodies until nothing changes (loops carry values back).
    for (int pass = 0, changed = 1; changed && pass < 32; pass++) {
        changed = 0;
        for (uint64_t i = first_fn; i < n;) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            const uint32_t *a = w + i + 1;
            if (op == 54) cur_fn = a[1] < bound ? a[1] : 0;
            if (op == 62 && len >= 3 && a[0] < bound && a[1] < bound && (f[a[1]] & NU_TAINT)) {   // OpStore
                uint32_t v = base[a[0]] ? base[a[0]] : a[0];
                if ((f[v] & (NU_LOCAL | NU_TAINT)) == NU_LOCAL) f[v] |= NU_TAINT, changed = 1;
            }
            if (op == 254 && len >= 2 && cur_fn && a[0] < bound && (f[a[0]] & NU_TAINT) && !(f[cur_fn] & NU_RET))
                f[cur_fn] |= NU_RET, changed = 1;
            if (len >= 3 && a[0] < bound && (f[a[0]] & NU_TYPE) && a[1] < bound && !(f[a[1]] & NU_TAINT)) {
                uint32_t res = a[1], from = 2, to = len - 1;   // operand words a[from..to)
                int t = 0;
                switch (op) {
                case 81: to = 3; break;                 // OpCompositeExtract: the composite, then literals
                case 82: case 79: to = 4; break;        // OpCompositeInsert, OpVectorShuffle: two ids, then literals
                case 12: from = 4; break;               // OpExtInst: set and instruction number are not values
                case OP_VARIABLE: to = from; break;     // a function variable: its contents taint it, by stores
                case 61: to = 3; break;                 // OpLoad: the pointer (then memory operands)
                case 57:                                // OpFunctionCall: the callee's result, or any argument
                    t = a[2] < bound && (f[a[2]] & NU_RET);
                    from = 3;
                    break;
                case 333: t = 1; break;                 // OpGroupNonUniformElect
                default:
                    if ((op >= 227 && op <= 242) || op == 6035) t = 1;   // atomics: each lane gets its own old value
                }
                for (uint32_t k = from; !t && k < to; k++) t = a[k] < bound && (f[a[k]] & NU_TAINT);
                if (t) {
                    f[res] |= NU_TAINT, changed = 1;
                    if (op == 57 && a[2] < bound)   // the callee's parameters, all of them (conservative)
                        for (uint32_t k = 0; k < pcount[a[2]]; k++)
                            if (!(f[params[pfirst[a[2]] + k]] & NU_TAINT)) f[params[pfirst[a[2]] + k]] |= NU_TAINT;
                }
            }
            i += len;
        }
    }
    // The accesses, then what is made from them.
    uint32_t nchain = 0, nmark = 0;
    for (uint64_t i = first_fn; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if ((op == 65 || op == 66) && len >= 5 && a[1] < bound && a[2] < bound && (f[a[2]] & NU_ARRVAR) && a[3] < bound &&
            !(f[a[3]] & NU_CONST) && (mode == 2 || (f[a[3]] & NU_TAINT)))
            f[a[1]] |= NU_MARK, nchain++;
        i += len;
    }
    if (!nchain) goto out;
    for (int pass = 0; pass < 2; pass++)
        for (uint64_t i = first_fn; i < n;) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            const uint32_t *a = w + i + 1;
            if (len >= 4 && a[1] < bound && !(f[a[1]] & NU_MARK) &&
                (((op == 61 || op == 100 || op == 83) && a[2] < bound && (f[a[2]] & NU_MARK)) ||   // load, OpImage, copy
                 (op == 86 && len >= 5 && ((a[2] < bound && (f[a[2]] & NU_MARK)) || (a[3] < bound && (f[a[3]] & NU_MARK))))))
                f[a[1]] |= NU_MARK;
            i += len;
        }
    for (uint32_t id = 1; id < bound; id++) nmark += (f[id] & NU_MARK) != 0;
    int need_ext = w[1] < 0x10500 && !have_ext;
    uint64_t extra = (uint64_t)(!have_cap_nu + !have_cap_arr) * 2 + (need_ext ? 8 : 0) + (uint64_t)nmark * 3;
    uint32_t *o = malloc((n + extra) * sizeof *o);
    if (!o) goto out;
    uint64_t k = 0;
    for (int j = 0; j < 5; j++) o[k++] = w[j];
    if (!have_cap_nu) o[k++] = 2u << 16 | 17, o[k++] = 5301;   // ShaderNonUniform
    if (!have_cap_arr) o[k++] = 2u << 16 | 17, o[k++] = 5307;  // SampledImageArrayNonUniformIndexing
    int ext_done = !need_ext, dec_done = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!ext_done && op != 17) {
            static const char name[28] = "SPV_EXT_descriptor_indexing";
            o[k++] = 8u << 16 | 10;
            memcpy(o + k, name, 28);
            k += 7, ext_done = 1;
        }
        if (!dec_done && !(op == 17 || op == 10 || op == 11 || op == 14 || op == 15 || op == 16 || op == 331 ||
                           (op >= 2 && op <= 8) || op == 330 || op == 317)) {
            for (uint32_t id = 1; id < bound; id++)
                if (f[id] & NU_MARK) o[k++] = 3u << 16 | OP_DECORATE, o[k++] = id, o[k++] = 5300;   // NonUniform
            dec_done = 1;
        }
        for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
        i += len;
    }
    if (!dec_done) { free(o); goto out; }
    free(s->spirv);
    s->spirv = o, s->words = k;
    static volatile int32_t n_logged;
    if (plat_inc32(&n_logged) <= 6)
        rt_log("gfx_shader: %u texture array accesses with a %s index decorated NonUniform (%u ids; REKARINA_NONUNIFORM)",
               nchain, mode == 2 ? "computed" : "per-invocation", nmark);
out:
    free(f), free(base), free(pfirst), free(pcount), free(params), free(imgtype), free(arrtype), free(ptrarr);
}

#ifdef GAME_NS2
// REKARINA_MESH_STRICT_FMUL=auto|0|1: in the mesh emulation's kernels (GFX_STAGE_MSC, GFX_STAGE_TSC) every 32-bit float
// multiply the translator marked NoContraction becomes fma(a, b, -0.0), still marked NoContraction: the same value,
// rounded once, that a compiler cannot fold into a neighbouring add. Another port of the same game (Longshot,
// gpu/vk/device_policy.h mesh_fallback_strict_fmul, emit_spirv_floating_point.cpp EmitFPMul32) found AMD's Windows
// compiler for RDNA 1 and 2 folding fma(t, v * rsq, add) into fma(rsq * t, v, add) in a depth-only kernel and not in
// the colour one, so the colour pass's EQUAL depth test failed at the grass blades' tips and the sky showed through as
// white triangles (an RX 6000 on driver 26.11.2). auto is off: here it did the opposite. A tester's RX 6800 (driver
// 26.11.2, the task draws on these kernels, vk_exec_draw.c mesh_emu_tasks) showed white spots with dark edges in the
// field on rc.7 and rc.8, where auto turned it on, in two runs with it on (all mesh draws emulated, and the task draws
// only), and none in two runs with REKARINA_MESH_STRICT_FMUL=0 (2026-11-26). Those runs had the fma without the
// NoContraction mark, which the one Longshot writes keeps: =1 now writes theirs. Scalar multiplies only (the translator
// writes no vector ones).
static int strict_fmul_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("REKARINA_MESH_STRICT_FMUL");
        on = e && *e && strcmp(e, "auto") ? atoi(e) != 0 : 0;
    }
    return on;
}
// Grass distance (REKARINA_GRASS_DISTANCE 1-4, read at start): how far the short grass blades reach, times the game's.
// A compute program picks the blade patches around the hero within word 75 of its scene buffer c3 (22 m), and where it
// does not run the game's GPU culling hands them out within the same word (30 m there); the task stage of the programs
// that draw the blades then thins them by distance with words 46 and 47 of its c3, reciprocals giving a fade from 12 to
// about 20 m. At n times the reach the radius is read n times as large and the fades n times as far (spv_scale.c, in
// those modules only; the game's buffers stay as they are). The programs and words are the ones the Longshot project's
// grass mod scales (game/mods/grass, GPL-3.0; read for behaviour). GRASS_KEYS holds our cache keys of those modules
// (the first 8 bytes, in the order the logs and the cache's names print them): the two compute programs found with
// DEBUG-LSKEY, and the eight task modules that read words 46 and 47 of c3 among the same 104 words: DEBUG-C3PROBE saw
// one of them (25fd2f2a...) draw with the 1,792-byte scene buffer that holds the 22 m, and the others are variants of
// it. A key the list misses keeps the game's reach.
static const struct {
    uint64_t key;
    int radius;   // 1: the radius program (word 75), 0: a drawing program (the fades, words 46 and 47)
} GRASS_KEYS[] = {
    {0x12ab89547139afa6ull, 1},
    {0x10604665df66859aull, 1},
    {0x25fd2f2afe003428ull, 0},
    {0x077659ef53a26902ull, 0},
    {0x2001b13c78a831b7ull, 0},
    {0x3160799841f1da28ull, 0},
    {0x523ceace3b0240e3ull, 0},
    {0x830b736cb818ba72ull, 0},
    {0xe4c51ebd4d7399f3ull, 0},
    {0xfd368cd488c7ea12ull, 0},
};

static int grass_reach(void) {
    static int n = -1;
    if (n < 0) {
        const char *e = cfg_get("REKARINA_GRASS_DISTANCE");
        n = e && *e ? atoi(e) : 1;
        if (n < 1 || n > 4) n = 1;
        if (n > 1) rt_log("gfx_shader: grass distance %dx (REKARINA_GRASS_DISTANCE)", n);
    }
    return n;
}

static void grass_scale(GfxShader *s) {
    int n = grass_reach();
    if (n <= 1) return;
    uint64_t k = 0;
    for (int i = 0; i < 8; i++) k = k << 8 | s->key[i];   // the key's first 8 bytes in the logs' order
    for (size_t i = 0; i < sizeof GRASS_KEYS / sizeof *GRASS_KEYS; i++) {
        if (GRASS_KEYS[i].key != k) continue;
        GfxSpvWord radius[] = {{75, (float)n}}, fades[] = {{46, 1.0f / (float)n}, {47, 1.0f / (float)n}};
        int got = GRASS_KEYS[i].radius ? gfx_spv_scale_words(&s->spirv, &s->words, 3, radius, 1)
                                       : gfx_spv_scale_words(&s->spirv, &s->words, 3, fades, 2);
        rt_log("gfx_shader: grass shader %016llx: %d reads of its %s scaled", (unsigned long long)k, got,
               GRASS_KEYS[i].radius ? "radius" : "fades");
        return;
    }
}

// gfx_spv_private_shrink on every module (REKARINA_PRIVATE_SHRINK=0 turns it off). On an RTX 5070 the driver held
// 435 MiB after the entry step with it against 650 without, and about 230 MiB less in play (the 4 GB tour's footprint
// lines, 2026-12-04): one mesh shader's 4 KiB array set the driver's local memory to 4,128 bytes a thread, reserved for
// every thread the GPU holds (48 SMs x 1,536 threads x the 2,960 bytes over the next shader's 1,168 is 208 MiB). A card
// with fewer SMs saves proportionally less. Only the modules with such an array change, so only their pipelines are built
// again by the driver once.
static int private_shrink_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("REKARINA_PRIVATE_SHRINK");
        on = e && *e ? atoi(e) != 0 : 1;
    }
    return on;
}
static void patch_strict_fmul(GfxShader *s) {
    enum { OP_EXT_INST_IMPORT = 11, OP_EXT_INST = 12, OP_MEMORY_MODEL = 14, OP_CONSTANT = 43, OP_FUNCTION = 54,
           OP_FMUL = 133, DEC_NO_CONTRACTION = 42, GLSL_FMA = 50 };
    uint32_t *w = s->spirv;
    uint64_t n = s->words;
    if (n < 5 || w[3] >= (1u << 22)) return;
    uint32_t bound = w[3], glsl = 0, f32 = 0, negzero = 0, nmul = 0;
    uint8_t *nc = calloc(bound, 1);
    if (!nc) return;
    uint64_t mm_at = 0, fn_at = 0;
    for (uint64_t i = 5; i < n;) {   // the import, the float type, a -0.0 constant, the NoContraction ids, multiplies
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) { free(nc); return; }
        const uint32_t *a = w + i + 1;
        if (op == OP_EXT_INST_IMPORT && len >= 3 && !strcmp((const char *)(a + 1), "GLSL.std.450")) glsl = a[0];
        if (op == OP_MEMORY_MODEL && !mm_at) mm_at = i;
        if (op == OP_TYPE_FLOAT && len == 3 && a[1] == 32 && !f32) f32 = a[0];
        if (op == OP_CONSTANT && len == 4 && f32 && a[0] == f32 && a[2] == 0x80000000u && !negzero) negzero = a[1];
        if (op == OP_DECORATE && len == 3 && a[1] == DEC_NO_CONTRACTION && a[0] < bound) nc[a[0]] = 1;
        if (op == OP_FUNCTION && !fn_at) fn_at = i;
        if (op == OP_FMUL && len == 5 && f32 && a[0] == f32 && a[1] < bound && nc[a[1]]) nmul++, nc[a[1]] = 2;
        i += len;
    }
    if (!nmul || !f32 || !mm_at || !fn_at) { free(nc); return; }
    // room: each multiply grows by 3 words, an import by 6, a constant by 4
    uint32_t *o = malloc((n + (uint64_t)nmul * 3 + 16) * 4);
    if (!o) { free(nc); return; }
    uint64_t k = 0;
    uint32_t nb = bound;
    if (!glsl) glsl = nb++;
    if (!negzero) negzero = nb++;
    for (int j = 0; j < 5; j++) o[k++] = w[j];
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (i == mm_at && glsl >= bound) {   // OpExtInstImport %glsl "GLSL.std.450" before the memory model
            static const char name[16] = "GLSL.std.450";
            o[k++] = 6u << 16 | OP_EXT_INST_IMPORT, o[k++] = glsl;
            memcpy(o + k, name, 16), k += 4;
        }
        if (i == fn_at && negzero >= bound)   // OpConstant %f32 %negzero -0.0, before the first function
            o[k++] = 4u << 16 | OP_CONSTANT, o[k++] = f32, o[k++] = negzero, o[k++] = 0x80000000u;
        if (op == OP_FMUL && len == 5 && a[0] == f32 && a[1] < bound && nc[a[1]] == 2) {   // the fma keeps its NoContraction
            o[k++] = 8u << 16 | OP_EXT_INST, o[k++] = f32, o[k++] = a[1], o[k++] = glsl, o[k++] = GLSL_FMA;
            o[k++] = a[2], o[k++] = a[3], o[k++] = negzero;
            i += len;
            continue;
        }
        for (uint32_t j = 0; j < len; j++) o[k++] = w[i + j];
        i += len;
    }
    o[3] = nb;
    free(s->spirv);
    s->spirv = o, s->words = k;
    free(nc);
    static volatile int32_t n_logged;
    if (plat_inc32(&n_logged) <= 4)
        rt_log("gfx_shader: a mesh emulation kernel's %u float multiplies are fma(a, b, -0.0), NoContraction (REKARINA_MESH_STRICT_FMUL=1)", nmul);
}
#endif

static void reflect(GfxShader *s) {
    static const char *const kinds[GFX_RES_KINDS] = {"cbufs", "sbufs", "textures", "images"};
    const char *js = s->reflection;
    char stage[8];
    json_str(js, js + strlen(js), "stage", stage, sizeof stage);
    s->stage = !strcmp(stage, "cs") ? GFX_STAGE_CS : !strcmp(stage, "ps") ? GFX_STAGE_FS : GFX_STAGE_VS;
#ifdef GAME_NS2
    if (!strcmp(stage, "gs")) s->stage = GFX_STAGE_GS;
    else if (!strcmp(stage, "ts")) s->stage = GFX_STAGE_TS;
    else if (!strcmp(stage, "ms")) s->stage = GFX_STAGE_MS;
    else if (!strcmp(stage, "tsc")) s->stage = GFX_STAGE_TSC;   // the task shader as compute (Program.cs)
    else if (!strcmp(stage, "msc")) {   // tools/xlate Program.cs: the mesh shader as compute, and its vertex layout
        s->stage = GFX_STAGE_MSC;
        const char *e = js + strlen(js), *p = json_key(js, e, "locations");
        s->emu_vec4s = (uint32_t)json_int(js, e, "vec4s", 0);
        s->emu_max = (uint32_t)json_int(js, e, "max_meshlets", 0);
        for (p = p && *p == '[' ? p + 1 : NULL; p && p < e && *p != ']' && s->emu_nloc < 32;) {
            char *q;
            long v = strtol(p, &q, 10);
            if (q == p) { p++; continue; }
            s->emu_loc[s->emu_nloc++] = (uint8_t)v;
            p = q;
        }
    }
#endif
    s->mvprev_banks = (uint32_t)json_int(js, js + strlen(js), "mvprev_banks", 0);
    for (int k = 0; k < GFX_RES_KINDS; k++) {
        int count = json_objects(js, kinds[k], NULL, s, k);
        s->res[k] = calloc(count ? count : 1, sizeof *s->res[k]);
        json_objects(js, kinds[k], add_res, s, k);
    }
    reflect_spirv(s);
    if (skin_motion_on()) reflect_palette(s);
    mark_fadd_ssbos(s);
    patch_txd_transpose(s);
    if (s->npool && !patch_pool_arrays(s)) {   // the arrays keep their bound-slot binding in set 0
        static volatile int32_t n_logged;
        if (plat_inc32(&n_logged) <= 3) rt_log("gfx_shader: texture pool arrays not moved to the pool set (module not as expected)");
        free(s->res[GFX_RES_TEX]);
        s->nres[GFX_RES_TEX] = s->npool = 0;
        no_pool = 1;
        int count = json_objects(js, "textures", NULL, s, GFX_RES_TEX);
        s->res[GFX_RES_TEX] = calloc(count ? count : 1, sizeof *s->res[GFX_RES_TEX]);
        json_objects(js, "textures", add_res, s, GFX_RES_TEX);
        no_pool = 0;
    }
    patch_nonuniform(s);
    if (private_shrink_on()) {   // spv_private.c: the guest's local memory array cut to the words the shader reaches
        uint32_t from[16], to[16];
        int c = gfx_spv_private_shrink(&s->spirv, &s->words, from, to);
        static volatile int32_t n_cut;
        if (c && plat_inc32(&n_cut) <= 4)
            rt_log("gfx_shader: a local memory array cut from %u to %u words (REKARINA_PRIVATE_SHRINK)", from[0], to[0]);
    }
    grass_scale(s);
#ifdef GAME_NS2
    if ((s->stage == GFX_STAGE_MSC || s->stage == GFX_STAGE_TSC) && strict_fmul_on()) patch_strict_fmul(s);
#endif
    {   // DEBUG-NODISCARD: REKARINA_NO_DISCARD=<hash>[,...]: those fragment shaders (SPIR-V FNV-1a, as the dump names them) never discard
        const char *e = cfg_env("REKARINA_NO_DISCARD");
        uint64_t h = 0xcbf29ce484222325ull;
        const uint8_t *w8 = (const uint8_t *)s->spirv;
        for (uint64_t i = 0; e && s->stage == GFX_STAGE_FS && i < s->words * 4; i++) h = (h ^ w8[i]) * 0x100000001b3ull;
        int hit = 0;
        while (e && *e && s->stage == GFX_STAGE_FS) {
            char *q;
            hit |= strtoull(e, &q, 16) == h;
            e = q;
            while (*e == ',') e++;
        }
        uint32_t *w = (uint32_t *)s->spirv;
        for (uint64_t i = 5; hit && i < s->words;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
            if (!n) break;
            if (op == 252 || op == 4416) w[i] = (1u << 16) | 253;   // OpKill / OpTerminateInvocation -> OpReturn
            else if (op == 5380) w[i] = (1u << 16) | 0;             // OpDemoteToHelperInvocation -> OpNop
            i += n;
        }
        if (hit) rt_log("NO_DISCARD: fragment shader %016llx never discards", (unsigned long long)h);
        // DEBUG-FORCE: REKARINA_SPV_NOT=<hash>:<operand id>:<new id>[,...]: in that module, every OpLogicalNot of the operand
        // takes the new id instead (a culling kernel's "culled" flag replaced by a constant false appends everything)
        // The ground fog sheet (fs 4838c412d5329961) lights a pixel from froxels when a point raised from its hit lands in front of the
        // scene and per pixel otherwise. The two disagree here, so that test drew the seam at the screen edges and around characters
        // (brown layer, white silhouettes, a ghost of the hero on rocks). Default: always per pixel. REKARINA_SPV_NOT= (empty) restores the test.
        // The hash and ids belong to this translator build; another build leaves the shader unpatched and logs nothing.
        const char *fe = cfg_env("REKARINA_SPV_NOT");
        if (!fe) fe = "4838c412d5329961:4442:3446";
        if (fe && *fe) {
            uint64_t h3 = 0xcbf29ce484222325ull;
            for (uint64_t i = 0; i < s->words * 4; i++) h3 = (h3 ^ w8[i]) * 0x100000001b3ull;
            while (*fe) {
                char *q;
                uint64_t want = strtoull(fe, &q, 16);
                uint32_t from = *q == ':' ? (uint32_t)strtoul(q + 1, &q, 0) : 0, to = *q == ':' ? (uint32_t)strtoul(q + 1, &q, 0) : 0;
                if (want == h3 && from && to) {
                    int k = 0;
                    for (uint64_t i = 5; i < s->words;) {
                        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
                        if (!n) break;
                        if (op == 168 && n == 4 && w[i + 3] == from) w[i + 3] = to, k++;   // OpLogicalNot
                        i += n;
                    }
                    rt_log("SPV_NOT: %016llx: %d OpLogicalNot of %u now take %u", (unsigned long long)h3, k, from, to);
                }
                fe = q;
                while (*fe == ',') fe++;
                if (q == fe && *fe && !(*fe >= '0' && *fe <= '9') && !(*fe >= 'a' && *fe <= 'f')) break;
            }
        }
        // DEBUG-UVDEBUG: REKARINA_FS_UVDEBUG=1: the leaf alpha test c04246304e60b175 never discards and writes (u, v, alpha)
        // instead of 1 (ids of that module, as spvdis.py lists them)
        if (s->stage == GFX_STAGE_FS && cfg_env("REKARINA_FS_UVDEBUG") && (e = "c04246304e60b175", 1)) {
            uint64_t h2 = 0xcbf29ce484222325ull;
            for (uint64_t i = 0; i < s->words * 4; i++) h2 = (h2 ^ w8[i]) * 0x100000001b3ull;
            const char *mode = cfg_env("REKARINA_FS_UVDEBUG");
            if (h2 == strtoull(e, NULL, 16) && (*mode == 'u' || *mode == 'v')) {   // =u / =v: the alpha test compares u / v
                for (uint64_t i = 5; i < s->words;) {                              // with the threshold instead of alpha
                    uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
                    if (!n) break;
                    if (op == 190 && w[i + 2] == 109 && w[i + 3] == 107) w[i + 3] = *mode == 'u' ? 73 : 81;   // OpFOrdGreaterThanEqual
                    i += n;
                }
                rt_log("FS_UVDEBUG: %016llx alpha test on %c", (unsigned long long)h2, *mode);
            } else if (h2 == strtoull(e, NULL, 16)) {
                int done = 0;
                for (uint64_t i = 5; i < s->words;) {
                    uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
                    if (!n) break;
                    if (op == 247 && w[i + 1] == 145 && i + 7 <= s->words && (w[i + 3] & 0xffff) == 250 && w[i + 4] == 129) {
                        for (int k = 0; k < 5; k++) w[i + k] = (1u << 16) | 0;   // OpNop
                        w[i + 5] = (2u << 16) | 249, w[i + 6] = 130;            // OpBranch 130
                        done |= 1;
                        i += 7;
                        continue;
                    }
                    if (op == 62 && w[i + 1] == 132 && w[i + 2] == 134) w[i + 2] = 73, done |= 2;
                    if (op == 62 && w[i + 1] == 135 && w[i + 2] == 137) w[i + 2] = 81, done |= 4;
                    if (op == 62 && w[i + 1] == 139 && w[i + 2] == 141) w[i + 2] = 90, done |= 8;
                    i += n;
                }
                s->dbg = 1;
                rt_log("FS_UVDEBUG: %016llx patched (%#x of 0xf)", (unsigned long long)h2, done);
            }
        }
    }
    {   // DEBUG-SPVFILE: REKARINA_SPV_FILE=<hash>=<path>[;...]: the module with that hash (as the frame dump names it) is
        // replaced by the file's words, for probing what a shader computes (a copy of sh_<hash>.spv edited elsewhere)
        const char *e = cfg_env("REKARINA_SPV_FILE");
        if (e && *e) {
            uint64_t h = 0xcbf29ce484222325ull;
            const uint8_t *w8 = (const uint8_t *)s->spirv;
            for (uint64_t i = 0; i < s->words * 4; i++) h = (h ^ w8[i]) * 0x100000001b3ull;
            while (*e) {
                char *q;
                uint64_t want = strtoull(e, &q, 16);
                const char *path = *q == '=' ? q + 1 : q;
                size_t len = strcspn(path, ";");
                if (want == h && len && len < 600) {
                    char p[600];
                    memcpy(p, path, len), p[len] = 0;
                    FILE *f = fopen(p, "rb");
                    long sz = 0;
                    if (f && !fseek(f, 0, SEEK_END) && (sz = ftell(f)) > 20 && !(sz & 3) && !fseek(f, 0, SEEK_SET)) {
                        uint32_t *o = malloc((size_t)sz);
                        if (o && fread(o, 1, (size_t)sz, f) == (size_t)sz) {
                            free(s->spirv);
                            s->spirv = o, s->words = (uint64_t)sz / 4, s->dbg = 1;
                            rt_log("SPV_FILE: %016llx replaced by %s (%ld words)", (unsigned long long)h, p, sz / 4);
                        } else free(o);
                    } else rt_log("SPV_FILE: %s cannot be read", p);
                    if (f) fclose(f);
                }
                e = path + len;
                if (*e == ';') e++;
            }
        }
    }
}

uint32_t gfx_shader_pool_mask(const GfxShader *s) { return s ? s->pool_mask : 0; }
int gfx_shader_debug_mark(const GfxShader *s) { return s ? s->dbg : 0; }   // DEBUG-UVDEBUG

// ---- use masks (see the cache key at the top)

// The slots of the int array `"name": [...]` below 32 as a mask.
static uint32_t json_slot_mask(const char *js, const char *name) {
    const char *end = js + strlen(js), *p = json_key(js, end, name);
    uint32_t m = 0;
    if (!p || *p != '[') return 0;
    for (p++; p < end && *p != ']';) {
        char *q;
        long v = strtol(p, &q, 10);
        if (q == p) {
            p++;
            continue;
        }
        if (v >= 0 && v < 32) m |= 1u << v;
        p = q;
    }
    return m;
}

static UseMask use_of(const GfxShader *s) {
    UseMask m = {json_slot_mask(s->reflection, "tex_queried") | json_slot_mask(s->reflection, "img_queried"), 0, 0};
    if (s->stage == GFX_STAGE_VS) m.attrs = s->in_mask;
    else if (s->stage == GFX_STAGE_FS) m.fouts = s->out_mask & 0xff;
    return m;
}

// <sha256("TKSU", translator identity, code hash)>.use: masks are per translator.
static void use_name(const uint8_t h[32], uint8_t name[32]) {
    uint8_t buf[4 + 32 + 32];
    memcpy(buf, "TKSU", 4), memcpy(buf + 4, xlate_id, 32), memcpy(buf + 36, h, 32);
    rt_sha256(buf, sizeof buf, name);
}

static void use_path_of(const uint8_t name[32], char *p) {   // where a mask is written (its folder made)
    char hex[65];
    key_hex(name, hex);
    shard_make(0, hex);
    loose_path(0, hex, ".use", p);
}

static uint8_t *use_read(const uint8_t name[32], uint64_t *n) {   // a loose mask: its folder, then the one of before
    char hex[65];
    key_hex(name, hex);
    return loose_read(0, hex, ".use", n);
}

// Every use mask of the cache in one table by file name, filled by a background thread when the paths are set
// (use_preload): a lookup on the render thread then opens no file. Opening one took 0.1 ms alone but 11-40 ms in play,
// behind the translator's and the pipeline cache's writes and flushes on the same volume, and each new shader of a draw
// opened one. Sources in order: the pack's masks, the mask log (below), the loose .use files neither of them named;
// use_store adds the masks found later. The table only grows: writers hold use_files_lock, readers walk the chains
// without a lock, as an entry is complete before the release store that links it.
// use_files_ready: 0 while the pack and the log are read (a name not in the table may be on the disk), 1 once they are
// in (a name not in it may still have a loose file), 2 when the loose files are in too (a name not in it has no file).
//
// The mask log, <cache>/use-masks.bin: 48-byte records (UseRec) that every run appends for the masks it finds, and the
// preload for each loose file it had to open, so a later start lists the loose files' names and opens none of them. A
// development folder held 90,703 packed masks and 86,159 loose .use files: read one by one they took a background
// thread 11-13 s with a warm file cache and 83 s with a cold one, a sixth of a four-processor machine while the first
// scene played (2026-11-19). The masks also go into the store (or loose .use files without one), where
// tools/pack_shader_cache.py takes them into the pack. A record that fails its check (a write cut short by a crash) is skipped byte
// by byte up to the next one that passes.
#define USE_FILE_BUCKETS 65536
typedef struct UseFile { struct UseFile *next; uint8_t name[32]; UseMask m; } UseFile;
static UseFile *use_files[USE_FILE_BUCKETS];
static volatile int32_t use_files_ready;
static PlatMutex use_files_lock = PLAT_MUTEX_INIT;        // adding to use_files; the log handle

typedef struct { uint8_t name[32]; uint32_t slots, attrs, fouts, check; } UseRec;
_Static_assert(sizeof(UseRec) == 48, "use-masks.bin record layout");
static PlatAppend *use_log;
static int use_log_failed;

static UseFile **use_file_slot(const uint8_t name[32]) {
    UseFile **e = &use_files[(name[0] | name[1] << 8) % USE_FILE_BUCKETS], *x;
    while ((x = __atomic_load_n(e, __ATOMIC_ACQUIRE)) && memcmp(x->name, name, 32)) e = &x->next;
    return e;
}

static UseFile *use_file_find(const uint8_t name[32]) { return __atomic_load_n(use_file_slot(name), __ATOMIC_ACQUIRE); }

// name -> m into the table unless the name is there; 1 when added. Caller holds use_files_lock.
static int use_file_add(const uint8_t name[32], const UseMask *m) {
    UseFile **slot = use_file_slot(name), *x;
    if (*slot || !(x = malloc(sizeof *x))) return 0;
    memcpy(x->name, name, 32), x->m = *m, x->next = NULL;
    __atomic_store_n(slot, x, __ATOMIC_RELEASE);
    return 1;
}

static uint32_t use_rec_check(const UseRec *r) {           // FNV-1a over the record's first 44 bytes, seeded with the magic
    const uint8_t *p = (const uint8_t *)r;
    uint32_t h = 2166136261u ^ USE_MAGIC;
    for (size_t i = 0; i < offsetof(UseRec, check); i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void use_rec_fill(UseRec *r, const uint8_t name[32], const UseMask *m) {
    memcpy(r->name, name, 32), r->slots = m->slots, r->attrs = m->attrs, r->fouts = m->fouts;
    r->check = use_rec_check(r);
}

// n records to the end of the log, opened at the first call. Caller holds use_files_lock.
static void use_log_append(const UseRec *r, size_t n) {
    if (!n || use_log_failed || !cache_dir[0]) return;
    if (!use_log) {
        char p[PATH_CAP + 32];
        snprintf(p, sizeof p, "%s/use-masks.bin", cache_dir);
        if (!(use_log = plat_append_shared(p))) {
            use_log_failed = 1;
            rt_log("gfx_shader: cannot open %s for writing: masks go to the loose .use files only", p);
            return;
        }
    }
    if (!plat_append_write(use_log, r, n * sizeof *r)) use_log_failed = 1;
}

static int hex_byte(const char *c) {
    int v = 0;
    for (int i = 0; i < 2; i++) {
        int d = isdigit((unsigned char)c[i]) ? c[i] - '0' : c[i] >= 'a' && c[i] <= 'f' ? c[i] - 'a' + 10 : -1;
        if (d < 0) return -1;
        v = v << 4 | d;
    }
    return v;
}

#define USE_LOG_BATCH 1024                                 // records the preload appends to the log at a time
typedef struct { int n, bad, listed; size_t nrec; const char *dir; UseRec rec[USE_LOG_BATCH]; } UsePreload;

static int use_add_locked(const uint8_t name[32], const UseMask *m) {
    plat_mutex_lock(&use_files_lock);
    int added = use_file_add(name, m);
    plat_mutex_unlock(&use_files_lock);
    return added;
}

// The pack's masks. The tool writes the data in index order, so they lie in one stretch of the file: one read for
// all of them (20 bytes each) instead of one read each. A pack of 90,703 masks: 5 ms, where the reads one by one
// and the loose files after them took 11-13 s with a warm file cache (2026-11-19).
static void use_preload_pack(int *n, int *bad) {
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint32_t i = 0; i < pack_n; i++)
        if (pack_ix[i].kind == PACK_USE) {   // never compressed: 20 bytes
            if (pack_ix[i].offset < lo) lo = pack_ix[i].offset;
            if (pack_ix[i].offset + pack_ix[i].size > hi) hi = pack_ix[i].offset + pack_ix[i].size;
        }
    if (lo >= hi) return;
    uint8_t *span = hi - lo <= (64u << 20) ? malloc((size_t)(hi - lo)) : NULL;
    if (span && !pack_read_at(lo, span, (uint32_t)(hi - lo))) free(span), span = NULL;
    for (uint32_t i = 0; i < pack_n; i++) {
        uint32_t u[5];
        if (pack_ix[i].kind != PACK_USE) continue;
        int got = pack_ix[i].size == sizeof u &&
                  (span ? (memcpy(u, span + (pack_ix[i].offset - lo), sizeof u), 1) : pack_read_at(pack_ix[i].offset, u, sizeof u));
        if (!got || u[0] != USE_MAGIC || u[1] != USE_VERSION) {
            ++*bad;
            continue;
        }
        UseMask m = {u[2], u[3], u[4]};
        *n += use_add_locked(pack_ix[i].name, &m);
    }
    free(span);
}

// The mask log's records; *skipped: bytes that held no valid record.
static void use_preload_log(int *n, uint64_t *skipped) {
    char p[PATH_CAP + 32];
    snprintf(p, sizeof p, "%s/use-masks.bin", cache_dir);
    uint64_t len = 0;
    uint8_t *f = read_file(p, &len);
    if (!f) return;
    for (uint64_t o = 0; o + sizeof(UseRec) <= len;) {
        UseRec r;
        memcpy(&r, f + o, sizeof r);
        if (r.check != use_rec_check(&r)) {
            ++*skipped, o++;
            continue;
        }
        UseMask m = {r.slots, r.attrs, r.fouts};
        *n += use_add_locked(r.name, &m);
        o += sizeof r;
    }
    free(f);
}

static void use_preload_flush(UsePreload *st) {
    plat_mutex_lock(&use_files_lock);
    use_log_append(st->rec, st->nrec);
    plat_mutex_unlock(&use_files_lock);
    st->nrec = 0;
}

// One <64 hex digits>.use file of st->dir (a folder of the cache's loose files) into the table, and into the log: read
// only when the pack and the log did not name it.
static int use_preload_file(const char *name, void *ctx) {
    UsePreload *st = ctx;
    char p[PATH_CAP + 160];
    uint8_t nm[32];
    int ok = strlen(name) == 68;
    for (int i = 0; ok && i < 32; i++) {
        int v = hex_byte(name + 2 * i);
        ok = v >= 0, nm[i] = (uint8_t)v;
    }
    if (!ok) {
        st->bad++;
        return 1;
    }
    st->listed++;
    if (use_file_find(nm)) return 1;
    uint64_t len = 0;
    snprintf(p, sizeof p, "%s/%s", st->dir, name);
    uint32_t *u = (uint32_t *)read_file(p, &len);
    if (u && len == 20 && u[0] == USE_MAGIC && u[1] == USE_VERSION) {
        UseMask m = {u[2], u[3], u[4]};
        if (use_add_locked(nm, &m)) {
            st->n++;
            use_rec_fill(&st->rec[st->nrec++], nm, &m);
            if (st->nrec == USE_LOG_BATCH) use_preload_flush(st);
        }
    } else {
        st->bad++;
    }
    free(u);
    return 1;
}

static void use_preload(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    uint64_t t0 = plat_now_ns(), skipped = 0;
    int npack = 0, nlog = 0, bad = 0;
    use_preload_pack(&npack, &bad);
    use_preload_log(&nlog, &skipped);
    __atomic_store_n(&use_files_ready, 1, __ATOMIC_RELEASE);
    uint64_t t1 = plat_now_ns();
    UsePreload *st = calloc(1, sizeof *st);
    if (st) {
        char d[PATH_CAP + 80];
        st->dir = cache_dir;   // the one folder of older versions, then the 256 of the loose files now
        plat_file_list(cache_dir, ".use", use_preload_file, st);
        for (int b = 0; b < 256; b++) {
            char hex[3];
            snprintf(hex, sizeof hex, "%02x", b);
            shard_dir(0, hex, d);
            st->dir = d;
            plat_file_list(d, ".use", use_preload_file, st);
        }
        use_preload_flush(st);
        bad += st->bad;
    }
    __atomic_store_n(&use_files_ready, 2, __ATOMIC_RELEASE);
    rt_log("gfx_shader: use masks on a background thread: %d from the pack and %d from the log in %.0f ms (%llu bytes "
           "of the log skipped), then %d loose files listed, %d of them read, in %.0f ms (%d unreadable)",
           npack, nlog, (t1 - t0) / 1e6, (unsigned long long)skipped, st ? st->listed : 0, st ? st->n : 0,
           (plat_now_ns() - t1) / 1e6, bad);
    free(st);
}

static void use_preload_start(void) {
    if (!cache_dir[0]) return;
    plat_thread_spawn(use_preload, NULL, "use preload", 0);
}

static UseEnt **use_slot(const uint8_t h[32]) {         // caller holds cache_lock
    UseEnt **e = &use_buckets[(h[0] | h[1] << 8) % BUCKETS];
    while (*e && memcmp((*e)->code_hash, h, 32)) e = &(*e)->next;
    return e;
}

// Sets or adds the entry for h. Caller holds cache_lock exclusively.
static void use_put(const uint8_t h[32], int known, const UseMask *m) {
    UseEnt **e = use_slot(h);
    if (!*e && !(*e = calloc(1, sizeof **e))) return;
    memcpy((*e)->code_hash, h, 32);
    if (known) (*e)->known = 1, (*e)->m = *m;
}

// 1 with *m when the use mask of h is known (memory, then <hash>.use; a disk miss is remembered).
static int use_find(const uint8_t h[32], UseMask *m) {
    plat_mutex_lock_shared(&cache_lock);
    UseEnt *e = *use_slot(h);
    int seen = e != NULL, known = e && e->known;
    if (known) *m = e->m;
    plat_mutex_unlock_shared(&cache_lock);
    if (seen) return known;
    uint8_t name[32];
    use_name(h, name);
    int ready = __atomic_load_n(&use_files_ready, __ATOMIC_ACQUIRE);
    UseFile *u = use_file_find(name);
    if (u) {
        known = 1, *m = u->m;
    } else if (ready == 2) {   // complete: a name not in it has no file
        known = 0;
    } else {
        uint64_t n = 0;
        uint32_t *f = ready ? NULL : (uint32_t *)pack_read(PACK_USE, name, &n);   // from 1 on the pack is in the table
        if (!f && store_on) f = (uint32_t *)store_read(PACK_USE, name, &n);
        if (!f) f = (uint32_t *)use_read(name, &n);
        known = f && n == 20 && f[0] == USE_MAGIC && f[1] == USE_VERSION;
        if (known) m->slots = f[2], m->attrs = f[3], m->fouts = f[4];
        free(f);
    }
    plat_mutex_lock(&cache_lock);
    use_put(h, known, m);
    plat_mutex_unlock(&cache_lock);
    return known;
}

// Whether the cache's files are flushed to the disk as they are written (gfx_shader_cache_flush). Every reader checks
// what it reads (reflection_valid, spirv_complete, the use and input files' magic), so a file a power cut left
// zero-filled is translated again; the flushes, four FlushFileBuffers and four write-through renames a translation,
// each a wait for the disk, held a player's setup to 9 shaders a second on a slow disk with the processor idle.
static int cache_flush = 1;
void gfx_shader_cache_flush(int on) { cache_flush = on; }

static int cache_write(const char *path, const void *data, size_t n) {
    return cache_flush ? plat_file_write_atomic(path, data, n) : plat_file_write_lazy(path, data, n);
}

static void use_store(const uint8_t h[32], const UseMask *m) {
    char p[PATH_CAP + 80];
    uint8_t name[32];
    use_name(h, name);
    uint32_t f[5] = {USE_MAGIC, USE_VERSION, m->slots, m->attrs, m->fouts};
    if (!store_put(PACK_USE, name, f, sizeof f)) {         // the store, else a loose file
        use_path_of(name, p);
        cache_write(p, f, sizeof f);
    }
    UseRec r;
    use_rec_fill(&r, name, m);
    plat_mutex_lock(&use_files_lock);
    if (use_file_add(name, m)) use_log_append(&r, 1);
    plat_mutex_unlock(&use_files_lock);
    plat_mutex_lock(&cache_lock);
    use_put(h, 1, m);
    plat_mutex_unlock(&cache_lock);
}

static void put_u32(uint8_t **p, uint32_t v) { memcpy(*p, &v, 4), *p += 4; }

// Fixed-layout answers for hashing; returns the byte count (at most 256).
static size_t pack_answers(uint8_t *o, const GfxShaderAnswers *a) {
    uint8_t *p = o;
    GfxShaderAnswers zero = {0};
    if (!a) a = &zero;
    memcpy(p, a->tex_type, 32), p += 32;
    memcpy(p, a->img_type, 32), p += 32;
    memcpy(p, a->img_format, 32), p += 32;
    memcpy(p, a->attr_type, 32), p += 32;
    memcpy(p, a->frag_out_type, 8), p += 8;
    for (int i = 0; i < 3; i++) *p++ = (uint8_t)a->local[i], *p++ = (uint8_t)(a->local[i] >> 8);
    put_u32(&p, a->shared_bytes);
    *p++ = (uint8_t)(a->depth_minus_w | (a->mvprev ? 0x80 : 0));
    return (size_t)(p - o);
}

// A mesh program that outputs points or a point size ends with a tag (tools/prepare_shaders.py code_hash does the
// same). Until translator patch 0040 those were translated as triangles of position and attributes; the patch changes
// no other translation and keeps the translator identity (tools/build_xlate.py SAME_AS), so every player's cache stays
// valid, and the tag gives exactly these programs new ids: what the cache holds for them from before is never found.
// 2: a triangle naming a vertex past the meshlet's last is dropped, as the mesh stage drops it; 3: the buffer's layout
// with room for the tasks (vertices from 8 MiB), and the task kernels; 4: the buffer's address from push constants
// (translator patch 0045) instead of two constants the runtime patched in
#define MESHC_REVISION 4u

// The subgroup lanes a stage's programs are translated for (the request's "subgroup", build_request): the vertex,
// compute or fragment stage's answer, which task and mesh stages and their kernels share unless they are pinned.
static uint32_t xlate_lanes(int stage) {
    uint32_t lanes = host_sg[stage == GFX_STAGE_VS ? 0 : stage == GFX_STAGE_CS ? 2 : 1];
#ifdef GAME_NS2
    if (gfx_shader_mesh_subgroup &&
        (stage == GFX_STAGE_TS || stage == GFX_STAGE_MS || stage == GFX_STAGE_MSC || stage == GFX_STAGE_TSC))
        lanes = gfx_shader_mesh_subgroup;
#endif
    return lanes;
}

static int build_code_hash(int stage, const uint8_t *control, const uint8_t *code, uint64_t code_size,
                           const uint8_t *c1, uint32_t c1_len, uint8_t hash[32]) {
    static const char tag[8] = "TKMP\1", tag_whole[8] = "TKMW\1", tag_voteu[8] = "TKVU\1", tag_wide[8] = "TKWL\1",
                      tag_prim[8] = "TKPP\1";
    int tagged = stage == GFX_STAGE_MS && nvn2_ctl_mesh_points(control, code, code_size);
    // A program whose VOTEU writes a uniform predicate is another translation since patch 0042 (the eye shaders'
    // probe light): a tag keeps the earlier translator identity for every other program
    int voteu = nvn2_ctl_voteu_pred(control, code, code_size);
    // A compute program with REDUX, MATCH or a per-lane HMMA, LDSM or MOVM is another translation since patch 0044 where
    // compute is translated for subgroups wider than 32 lanes (AMD GCN): a tag there only. Every other device keeps
    // every key; this one's entries for those programs, made with the first warp's lanes, are not found any more.
    int wide = stage == GFX_STAGE_CS && xlate_lanes(stage) > 32 && nvn2_ctl_warp_lanes(control, code, code_size);
    // Where mesh shaders are asked for with whole index vectors (gfx_shader_mesh_whole, patch 0041: every device but
    // NVIDIA's) they are other translations of the same programs: a second tag, there only, keeps the two apart
    // without another translator identity for everything else the device has cached.
    int whole = 0;
#ifdef GAME_NS2
    whole = gfx_shader_mesh_whole && stage == GFX_STAGE_MS && nvn2_ctl(control);
#endif
    // A mesh program with per-primitive outputs (a per-primitive SPH: control +0x68 bit 7), and its emulation kernel, is
    // another translation since patch 0046 (the outputs read after the vertex blocks): a tag gives exactly those new
    // keys and keeps the earlier translator identity, and every player's cache, for everything else
    int prim = 0;
#ifdef GAME_NS2
    prim = (stage == GFX_STAGE_MS || stage == GFX_STAGE_MSC) && nvn2_ctl(control) && (control[0x68] & 0x80);
#endif
    size_t total = 4 + CONTROL_SIZE + 8 + (size_t)code_size + 4 + c1_len + (tagged ? sizeof tag : 0) + (whole ? sizeof tag_whole : 0) +
                   (voteu ? sizeof tag_voteu : 0) + (wide ? sizeof tag_wide : 0) + (prim ? sizeof tag_prim : 0);
    uint8_t *buf = malloc(total), *p = buf;
    if (!buf) return 0;
    // a mesh emulation kernel carries its layout's revision: a change of the kernel (tools/xlate MeshStageWrapper
    // GenerateAsCompute) raises MESHC_REVISION, and kernels cached from an earlier one are not found
    put_u32(&p, (uint32_t)stage | (stage == GFX_STAGE_MSC || stage == GFX_STAGE_TSC ? MESHC_REVISION << 16 : 0));
    memcpy(p, control, CONTROL_SIZE), p += CONTROL_SIZE;
    memcpy(p, &code_size, 8), p += 8;
    memcpy(p, code, (size_t)code_size), p += code_size;
    put_u32(&p, c1_len);
    if (c1_len) memcpy(p, c1, c1_len), p += c1_len;
    if (tagged) memcpy(p, tag, sizeof tag), p += sizeof tag;
    if (whole) memcpy(p, tag_whole, sizeof tag_whole), p += sizeof tag_whole;
    if (voteu) memcpy(p, tag_voteu, sizeof tag_voteu), p += sizeof tag_voteu;
    if (wide) memcpy(p, tag_wide, sizeof tag_wide), p += sizeof tag_wide;
    if (prim) memcpy(p, tag_prim, sizeof tag_prim);
    rt_sha256(buf, total, hash);
    free(buf);
    return 1;
}

// The answers with everything outside the mask zeroed; the translator ignores depth_minus_w (Program.cs).
static void mask_answers(const GfxShaderAnswers *a, const UseMask *m, GfxShaderAnswers *o) {
    memset(o, 0, sizeof *o);
    if (!a) return;
    for (int i = 0; i < 32; i++) {
        if (m->slots >> i & 1) o->tex_type[i] = a->tex_type[i], o->img_type[i] = a->img_type[i], o->img_format[i] = a->img_format[i];
        if (m->attrs >> i & 1) o->attr_type[i] = a->attr_type[i];
    }
    for (int i = 0; i < 8; i++)
        if (m->fouts >> i & 1) o->frag_out_type[i] = a->frag_out_type[i];
    memcpy(o->local, a->local, sizeof o->local);
    o->shared_bytes = a->shared_bytes;
    o->mvprev = a->mvprev;   // another translation, not an answer the use mask covers
}

// The cache key of an input id under the current translator.
static void key_of_input(const uint8_t iid[32], uint8_t key[32]) {
    uint8_t buf[8 + 32 + 32], *p = buf;
    memcpy(p, "TKSK", 4), p += 4;
    put_u32(&p, KEY_VERSION);
    memcpy(p, xlate_id, 32), p += 32;
    memcpy(p, iid, 32), p += 32;
    rt_sha256(buf, (size_t)(p - buf), key);
}

// The input id and cache key (m given), or the provisional key (m NULL: full answers; iid untouched).
// With REKARINA_SKIN_MOTION=1 an NVN2 vertex program's last-frame variant (answers mvprev) is another translation
// (translator patch 0049, asked for with "mvprev_ampere"); before it the translator gave the plain translation, which
// the cache holds under the variant's key. This tag, in the keys of those variants only and only with the setting on,
// gives them new keys. Off: nothing is written and every key is as before. Returns the bytes written at p.
// Adapted from arnaudcouturier/rekarina c3e6f9c (GPL-3.0).
static size_t put_mvprev_tag(uint8_t *p, const GfxShaderAnswers *a) {
#ifdef GAME_NS2
    static const char tag_mvprev[8] = "TKMV\1";
    if (a && a->mvprev && skin_motion_on()) return memcpy(p, tag_mvprev, sizeof tag_mvprev), sizeof tag_mvprev;
#else
    (void)p, (void)a;
#endif
    return 0;
}

static void build_key(const uint8_t code_hash[32], const GfxShaderAnswers *a, const UseMask *m, uint8_t key[32],
                      uint8_t iid[32]) {
    GfxShaderAnswers masked;
    uint8_t buf[8 + 32 + 32 + 256], *p = buf;
    if (m) {
        memcpy(p, "TKSI", 4), p += 4;
        put_u32(&p, IN_VERSION);
        memcpy(p, code_hash, 32), p += 32;
        mask_answers(a, m, &masked);
        p += pack_answers(p, &masked);
        p += put_mvprev_tag(p, &masked);
        rt_sha256(buf, (size_t)(p - buf), iid);
        key_of_input(iid, key);
        return;
    }
    memcpy(p, "TKSP", 4), p += 4;
    put_u32(&p, KEY_VERSION);
    memcpy(p, xlate_id, 32), p += 32;
    memcpy(p, code_hash, 32), p += 32;
    p += pack_answers(p, a);
    p += put_mvprev_tag(p, a);
    rt_sha256(buf, (size_t)(p - buf), key);
}

#ifdef GAME_NS2
// ---- Switch 2 (NVN2) shaders
// An NVN2 control section (nvn_ctl.h) is 0xd0 to 0xd8 bytes; everything here hashes, stores and copies CONTROL_SIZE
// bytes of a control section. Each entry point therefore reads an NVN2 section as its first NVN2_CTL_READ bytes, with
// +0x30 (the section's own length in files, 0 in memory and in agl's BAHS files) as 0 and the rest 0, so the cache key
// of a shader is the same from every source and nothing is read past the section.
static const uint8_t *ctl_normalize(const uint8_t *c, uint8_t *buf) {
    if (!nvn2_ctl(c)) return c;
    memset(buf, 0, CONTROL_SIZE);
    memcpy(buf, c, NVN2_CTL_READ);
    memset(buf + 0x30, 0, 4);
    return buf;
}
#define CTL_NORM(control)                                                                                              \
    uint8_t ctl_norm_[CONTROL_SIZE];                                                                                    \
    control = ctl_normalize(control, ctl_norm_)

// The request fields of an NVN2 shader: Ampere code, which the translator's Ampere frontend reads (job "arch": "sm86";
// MacNativeGames totk_shader_rt.m variant_request, seedds/nxnative dmsh_build.py job_for, MIT). The translator's side is
// another worker's (tools/xlate, documented in docs/oot-xlate.md when it is done); every field the runtime sends for
// NVN2 is written here and nowhere else, so that contract is filled in at this one place:
//   - compute: "nvn2_cs": [uniform buffer entries +0xb1, storage buffer entries +0xb2, texture entries +0xb3, c[0]
//     layout size +0xba (u16), push-constant bytes (+0xa9 words x 4)] (MacNativeGames' five, which tools/xlate takes;
//     nxnative also sends the separate texture and sampler entries +0xb4, +0xb5); "shared" (+0x64 rounded up to 16
//     bytes) and "local" (+0x58) come through the answers (vk_exec_draw.c answers_for);
//   - every stage: "gmem_map": true when the device has buffer device addresses (gfx_shader_gmem): the replay binds the
//     memory pool table and its write log at the reflection's sbufs with cb_slot 255 (vk_exec_draw.c gmem_info);
//   - task and mesh ("stage" "ts" / "ms"): "local": [+0x58 threads, 1, 1] and "mesh": {payload +0x5a, task +0x5e,
//     max_vertices +0x60, max_primitives +0x62, primitive_sph +0x64 when +0x68 bit 7, prim_verts +0x5f (3 triangles,
//     1 points), whole_indices (gfx_shader_mesh_whole)}; the replay puts the draw's first
//     workgroup at c0 + VK_C0_MESH_FIRST (vk_exec.h) for the shader to add to its workgroup number;
//   - every stage: push constants are read as c[24] (NVN2_PUSH_BANK), which the replay binds (vk_exec_draw.c ubo_info).
static char *ns2_request(char *o, const char *stage, const uint8_t *control) {
    if (!nvn2_ctl(control)) return o;
    o += sprintf(o, ",\"arch\":\"sm86\"");
    // global memory at loaded addresses through the pool table (vk_memory.c vk_mem_gmem_table, vk_exec_draw.c gmem_info);
    // the translator uses it only where an access traces to no storage buffer, so every Ampere job may ask
    if (gfx_shader_gmem) o += sprintf(o, ",\"gmem_map\":true");
    if (!strcmp(stage, "cs")) {
        uint16_t c0;
        memcpy(&c0, control + 0xba, 2);
        o += sprintf(o, ",\"nvn2_cs\":[%u,%u,%u,%u,%u]", control[0xb1], control[0xb2], control[0xb3], c0,
                     control[0xa9] * 4u);
    } else if (!strcmp(stage, "ts") || !strcmp(stage, "ms") || !strcmp(stage, "msc") || !strcmp(stage, "tsc")) {
        uint16_t f[6];
        memcpy(f, control + 0x58, sizeof f);   // threads, payload, (pad), task, max vertices, max primitives
        uint32_t psph;
        memcpy(&psph, control + 0x64, 4);
        o += sprintf(o, ",\"local\":[%u,1,1],\"mesh\":{\"payload\":%u,\"task\":%u,\"max_vertices\":%u,"
                        "\"max_primitives\":%u,\"primitive_sph\":%u,\"prim_verts\":%u,\"whole_indices\":%d%s}",
                     nvn2_ctl_mesh_threads(control), f[1], control[0x5e], f[4], f[5], control[0x68] & 0x80 ? psph : 0,
                     control[0x5f] ? control[0x5f] : 3u, gfx_shader_mesh_whole,
                     !strcmp(stage, "msc") || !strcmp(stage, "tsc") ? ",\"as_compute\":1" : "");
    }
    return o;
}
#else
#define CTL_NORM(control) (void)0
#endif

// out: the folder the translator writes <hex>.spv and <hex>.res.json into (the request's "out").
// nvn2_early: an NVN2 fragment program that asks for early depth and stencil tests (nvn2_ctl_early_tests, which needs the
// code and so is found by the caller).
static size_t build_request(char *o0, const char *hex, const char *stage, const char *code_path, const uint8_t *c1,
                            uint32_t c1_len, const GfxShaderAnswers *a, const uint8_t *control, const char *out,
                            int nvn2_early) {
    char *o = o0;
    o += sprintf(o, "{\"job\":{\"key\":\"");
    json_esc(&o, hex);
    o += sprintf(o, "\",\"stage\":\"%s\",\"debug\":false,\"code\":\"", !strcmp(stage, "msc") ? "ms" : !strcmp(stage, "tsc") ? "ts" : stage);
    json_esc(&o, code_path);
    o += sprintf(o, "\",\"c1\":\"");
    for (uint32_t i = 0; i < c1_len; i++) o += sprintf(o, "%02x", c1[i]);
    o += sprintf(o, "\"");
    if (a) {
        const char *sep = "";
        o += sprintf(o, ",\"tex\":{");
        for (int i = 0; i < 32; i++)
            if (a->tex_type[i] && a->tex_type[i] < COUNT(tex_names)) o += sprintf(o, "%s\"%d\":\"%s\"", sep, i, tex_names[a->tex_type[i]]), sep = ",";
        sep = "";
        o += sprintf(o, "},\"img\":{");
        for (int i = 0; i < 32; i++)
            if (a->img_type[i] && a->img_type[i] < COUNT(tex_names)) {
                const char *f = a->img_format[i] && a->img_format[i] < COUNT(fmt_names) ? fmt_names[a->img_format[i]] : "R8G8B8A8Unorm";
                o += sprintf(o, "%s\"%d\":{\"type\":\"%s\",\"fmt\":\"%s\"}", sep, i, tex_names[a->img_type[i]], f), sep = ",";
            }
        sep = "";
        o += sprintf(o, "},\"attr\":{");
        for (int i = 0; i < 32; i++)
            if (a->attr_type[i]) o += sprintf(o, "%s\"%d\":\"%s\"", sep, i, attr_name(a->attr_type[i])), sep = ",";
        sep = "";
        o += sprintf(o, "},\"fout\":{");
        for (int i = 0; i < 8; i++)
            if (a->frag_out_type[i]) o += sprintf(o, "%s\"%d\":\"%s\"", sep, i, attr_name(a->frag_out_type[i])), sep = ",";
        o += sprintf(o, "},\"shared\":%u", a->shared_bytes);
    }
    if (!strcmp(stage, "cs")) {
        uint32_t l[3] = {1, 1, 1};
        if (a && (a->local[0] | a->local[1] | a->local[2])) l[0] = a->local[0], l[1] = a->local[1], l[2] = a->local[2];
#ifdef GAME_NS2
        else nvn_ctl_local(control, l);
#else
        else memcpy(l, control + 0x748, 12);
#endif
        o += sprintf(o, ",\"local\":[%u,%u,%u]", l[0], l[1], l[2]);
    }
    /* Control byte +0x718 of a fragment shader: early fragment tests (the NVN driver's early-Z-force, MacNativeGames
       ae8f4f4). Without it a shader that stores to memory is depth-tested late, and the G-buffer draws' EQUAL test
       after the depth prepass fails along contour lines. Already part of the code hash (the whole control section).
       NVN2 keeps the flag at +0x5b (nvn2_early). Without it the fade-count passes (the hero drawn into an 80x45 target,
       then each object that may hide the hero, counting with atomics its fragments on the hero's pixels that pass the
       depth test) counted the fragments of a fence behind the hero too: at 1080 lines 32 of the hero's 172 pixels, so
       the game faded that fence and drew it after the fog and the warp's light, sharp over the glow. */
    if (!strcmp(stage, "ps") && (nvn2_ctl(control) ? nvn2_early : (control[0x718] & 1)))
        o += sprintf(o, ",\"early_fragment_tests\":true");
#ifdef GAME_NS2
    o = ns2_request(o, stage, control);
#endif
    int si = !strcmp(stage, "vs") ? 0 : !strcmp(stage, "cs") ? 2 : 1;   // gfx_shader_set_host answers (as xlate_lanes)
    if (!host_f64) o += sprintf(o, ",\"softfloat64\":true");
    if (a && a->mvprev && !strcmp(stage, "vs")) o += sprintf(o, ",\"mvprev\":true");
#ifdef GAME_NS2
    if (a && a->mvprev && !strcmp(stage, "vs") && skin_motion_on()) o += sprintf(o, ",\"mvprev_ampere\":true");
#endif
    if (host_sbuf) o += sprintf(o, ",\"sbuf_align\":%u", host_sbuf);
    uint32_t lanes = host_sg[si];
    if (gfx_shader_mesh_subgroup && (!strcmp(stage, "ts") || !strcmp(stage, "ms") || !strcmp(stage, "msc") || !strcmp(stage, "tsc")))
        lanes = gfx_shader_mesh_subgroup;
    if (lanes != 32) o += sprintf(o, ",\"subgroup\":%u", lanes);
    if (host_gather) o += sprintf(o, ",\"gather_bias\":%u", host_gather);
    if (host_zero_locals) o += sprintf(o, ",\"zero_locals\":true");
#ifdef GAME_NS2
    if (gfx_shader_float_atomics) o += sprintf(o, ",\"float_atomics\":true");
    if (gfx_shader_coop_matrix) o += sprintf(o, ",\"coop_matrix\":%s", gfx_shader_coop_matrix == 2 ? "\"khr\"" : "true");
#endif
    o += sprintf(o, "},\"out\":\"");
    json_esc(&o, out);
    o += sprintf(o, "\"}");
    return (size_t)(o - o0);
}

// ---- public

// Raw line exchange for the probe: one line to the service, its reply in `reply`. Starts the service if needed.
int gfx_shader_raw_request(const char *line, char *reply, size_t reply_size) {
    int away = kern_core_away();
    Svc *v = svc_get();
    int ok = child_exchange(v, line, reply, reply_size);
    if (!ok) child_stop(v);
    svc_put(v);
    kern_core_back(&away);
    return ok;
}

uint64_t gfx_shader_failures(void) { return (uint64_t)n_failures; }
uint64_t gfx_shader_requests(void) { return (uint64_t)n_requests; }   // lines sent to the service
uint64_t gfx_shader_cache_hits(void) { return (uint64_t)n_hits; }     // gets answered from memory or disk

// Drops the memory cache (the probe uses it to prove the disk cache). Pointers handed out before are invalid.
void gfx_shader_drop_memory(void) {
    plat_mutex_lock(&cache_lock);
    for (int i = 0; i < BUCKETS; i++) {
        for (GfxShader *s = buckets[i], *n; s; s = n) {
            n = s->next;
            shader_free(s);
        }
        buckets[i] = NULL;
        n_keys = 0;
        for (UseEnt *e = use_buckets[i], *n; e; e = n) n = e->next, free(e);
        use_buckets[i] = NULL;
    }
    // use_files stays: it holds what the disk holds, the masks this run wrote included (use_store)
    plat_mutex_unlock(&cache_lock);
}

static const GfxShader *fail(const char *why, const char *hex) {
    plat_inc64(&n_failures);
    rt_log("gfx_shader: translation failed (%s): %s", hex ? hex : "-", why);
    return NULL;
}

// A validated request: the program's code length, its c1 constants and the cache key. 0 (failure counted) when invalid.
typedef struct {
    const char *stage_name;
    uint32_t length, c1_len;
#ifdef GAME_NS2
    uint32_t xskip, xlen;                                  // the code the translator reads: [xskip, xlen) of the area
#endif
    const uint8_t *c1;
    uint8_t code_hash[32];
    uint8_t key[32];                                       // cache key, or the provisional one with final 0
    uint8_t iid[32];                                       // input id with final 1
    int final;
} Req;

static int req_init(Req *r, int stage, const uint8_t *control, const uint8_t *code, uint64_t code_size, const uint8_t *c1,
                    const GfxShaderAnswers *a) {
    r->stage_name = stage == GFX_STAGE_VS ? "vs" : stage == GFX_STAGE_FS ? "ps" : stage == GFX_STAGE_CS ? "cs" : NULL;
#ifdef GAME_NS2
    if (stage == GFX_STAGE_GS) r->stage_name = "gs";
    else if (stage == GFX_STAGE_TS) r->stage_name = "ts";
    else if (stage == GFX_STAGE_MS) r->stage_name = "ms";
    else if (stage == GFX_STAGE_MSC) r->stage_name = "msc";
    else if (stage == GFX_STAGE_TSC) r->stage_name = "tsc";
#endif
    if (!r->stage_name) return fail("stage is not translated", NULL), 0;
#ifdef GAME_NS2
    uint32_t c1_off = nvn_ctl_c1_off(control);
    r->length = nvn_ctl_code_len(control);
    r->xlen = nvn_ctl_xlate_span(control, stage == GFX_STAGE_CS, &r->xskip);
    if (!code || r->length > code_size || c1_off > r->length || r->xskip >= r->xlen || r->xlen > r->length)
        return fail("bad control section", NULL), 0;
#else
    uint32_t c1_off;
    memcpy(&c1_off, control + 0x700, 4), memcpy(&r->length, control + 0x704, 4);
    uint64_t skip = stage == GFX_STAGE_CS ? 0 : CODE_SKIP;
    if (!code || r->length > code_size || c1_off > r->length || skip >= r->length) return fail("bad control section", NULL), 0;
#endif
    r->c1_len = r->length - c1_off;
    r->c1 = c1 ? c1 : code + c1_off;
    if (!build_code_hash(stage, control, code, r->length, r->c1, r->c1_len, r->code_hash))
        return fail("out of memory", NULL), 0;
    paths();
    UseMask m;
    r->final = use_find(r->code_hash, &m);
    build_key(r->code_hash, a, r->final ? &m : NULL, r->key, r->iid);
    return 1;
}

static const GfxShader *translate(const Req *r, int stage, const uint8_t *control, const uint8_t *code,
                                  const GfxShaderAnswers *a);

static void ans_note(const Req *r, int stage, const uint8_t *control, const uint8_t *code, const GfxShaderAnswers *a,
                     const GfxShader *s);
static const GfxShader *get_async_one(Req r, int stage, const uint8_t *control, const uint8_t *code,
                                      const GfxShaderAnswers *a, int *pending);

static const GfxShader *get_one(const Req *r, int stage, const uint8_t *control, const uint8_t *code,
                                const GfxShaderAnswers *a) {
    GfxShader *s = mem_find(r->key);
    if (s) return plat_inc64(&n_hits), s;
    paths();
    if (!cache_dir[0]) return fail("no cache directory", NULL);
    if (r->final && (s = disk_load(r->key, r->iid, early_of(stage, control, code, r->length))))
        return plat_inc64(&n_hits), mem_insert(s);
    return translate(r, stage, control, code, a);
}

// DEBUG-LSKEY: REKARINA_LSKEY_LOG=<hex>[,<hex>...]: our key of each shader whose Longshot program key (FNV-1a over the
// raw control section's first 0xd8 bytes, then over the code area's +0x44 bytes) is listed, logged once a pair.
static uint64_t lskey_want[16];
static int lskey_n = -1;
static uint64_t lskey_of(const uint8_t *control, const uint8_t *code, uint64_t code_size) {
    if (lskey_n < 0) {
        int n = 0;
        const char *e = cfg_env("REKARINA_LSKEY_LOG");
        while (e && *e && n < 16) {
            char *end;
            uint64_t v = strtoull(e, &end, 16);
            if (end == e) break;
            lskey_want[n++] = v;
            e = *end ? end + 1 : end;
        }
        lskey_n = n;
    }
    if (!lskey_n || !control || !code || !nvn2_ctl(control)) return 0;
    static _Thread_local struct { const uint8_t *c; uint64_t h; } seen[1024];
    uint32_t j = (uint32_t)(((uintptr_t)control >> 4) * 0x9E3779B97F4A7C15ull >> 54);
    if (seen[j].c == control) return seen[j].h;
    uint32_t end = nvn_ctl_u32(control, 0x44);
    uint64_t h = 0;
    if (end <= code_size) {
        uint64_t f = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < 0xd8; i++) f = (f ^ control[i]) * 0x100000001b3ull;
        for (uint32_t i = 0; i < end; i++) f = (f ^ code[i]) * 0x100000001b3ull;
        for (int i = 0; i < lskey_n; i++)
            if (lskey_want[i] == f) h = f;
    }
    seen[j].c = control, seen[j].h = h;
    return h;
}
static void lskey_note(uint64_t ls, int stage, const uint8_t key[32]) {
    static PlatMutex lock = PLAT_MUTEX_INIT;
    static struct { uint64_t ls; uint8_t k[32]; } logged[64];
    static int n;
    int fresh = 1;
    plat_mutex_lock(&lock);
    for (int i = 0; i < n; i++)
        if (logged[i].ls == ls && !memcmp(logged[i].k, key, 32)) fresh = 0;
    if (fresh && n < 64) logged[n].ls = ls, memcpy(logged[n].k, key, 32), n++;
    plat_mutex_unlock(&lock);
    if (!fresh) return;
    char hex[65];
    key_hex(key, hex);
    rt_log("gfx_shader: LSKEY %016llx is our %s (stage %d)", (unsigned long long)ls, hex, stage);
}

const GfxShader *gfx_shader_get(int stage, const uint8_t *control, const uint8_t *code, uint64_t code_size,
                                const uint8_t *c1, const GfxShaderAnswers *a) {
    uint64_t lskey = lskey_of(control, code, code_size);   // DEBUG-LSKEY
    CTL_NORM(control);
    Req r;
    if (!req_init(&r, stage, control, code, code_size, c1, a)) return NULL;
    if (lskey) lskey_note(lskey, stage, r.key);   // DEBUG-LSKEY
    const GfxShader *s = get_one(&r, stage, control, code, a);
    if (s) ans_note(&r, stage, control, code, a, s);
    return s;
}

// ---- stored inputs (<cache>/in/<input id>.in, see the top)

typedef struct {
    uint32_t magic, version, stage, length, c1_len, answers_size;
} InHeader;                                                // then GfxShaderAnswers, control, code[length], c1[c1_len]

typedef struct {
    uint8_t *buf;                                          // the file; the pointers below point into it
    int stage;
    uint32_t length, c1_len;
    const uint8_t *control, *code, *c1;
    GfxShaderAnswers a;
} Inputs;

// shader_of's early for a program whose control section and code the caller has (0 on NVN, whose request asks the
// translator itself)
static int early_of(int stage, const uint8_t *control, const uint8_t *code, uint64_t length) {
    return stage == GFX_STAGE_FS && nvn2_ctl_early_tests(control, code, length);
}

// Stores the inputs of a translation unless they are stored already; the file appears whole (written, then renamed).
static void in_store(const uint8_t iid[32], int stage, const uint8_t *control, const uint8_t *code, const Req *r,
                     const GfxShaderAnswers *a) {
    char p[PATH_CAP + 80], hex[65];
    PackEnt se;
    key_hex(iid, hex);
    if (pack_find(PACK_IN, iid) || store_find(PACK_IN, iid, &se) || loose_exists(1, hex, ".in")) return;
    GfxShaderAnswers zero = {0};
    InHeader h = {IN_MAGIC, IN_VERSION, (uint32_t)stage, r->length, r->c1_len, sizeof(GfxShaderAnswers)};
    size_t n = sizeof h + sizeof zero + CONTROL_SIZE + r->length + r->c1_len;
    uint8_t *buf = malloc(n), *o = buf;
    if (!buf) return;
    memcpy(o, &h, sizeof h), o += sizeof h;
    memcpy(o, a ? a : &zero, sizeof zero), o += sizeof zero;
    memcpy(o, control, CONTROL_SIZE), o += CONTROL_SIZE;
    memcpy(o, code, r->length), o += r->length;
    if (r->c1_len) memcpy(o, r->c1, r->c1_len);
    if (!store_put(PACK_IN, iid, buf, n)) {                // the store, else a loose file
        shard_make(1, hex);
        loose_path(1, hex, ".in", p);
        cache_write(p, buf, n);
    }
    free(buf);
}

// Reads stored inputs into *in (free in->buf); 0 when absent or malformed.
static int in_load(const uint8_t iid[32], Inputs *in) {
    char hex[65];
    key_hex(iid, hex);
    uint64_t n = 0;
    uint8_t *f = pack_read(PACK_IN, iid, &n);
    if (!f && store_on) f = store_read(PACK_IN, iid, &n);
    if (!f) f = loose_read(1, hex, ".in", &n);
    InHeader h;
    if (!f || n < sizeof h) return free(f), 0;
    memcpy(&h, f, sizeof h);
    if (h.magic != IN_MAGIC || h.version != IN_VERSION || h.answers_size != sizeof(GfxShaderAnswers) ||
        n != sizeof h + sizeof(GfxShaderAnswers) + CONTROL_SIZE + (uint64_t)h.length + h.c1_len)
        return free(f), 0;
    const uint8_t *o = f + sizeof h;
    memcpy(&in->a, o, sizeof in->a), o += sizeof in->a;
    in->control = o, o += CONTROL_SIZE;
    in->code = o, o += h.length;
    in->c1 = o;
    in->buf = f, in->stage = (int)h.stage, in->length = h.length, in->c1_len = h.c1_len;
    return 1;
}

// ---- the early-tests answers, <cache>/early-tests.bin
// shader_of's early for a fragment program loaded by input id alone (the boot prewarm, the library prebuild) comes from
// its stored inputs: a read and an unpack of the whole input per program, which made the boot prewarm of 8,387 shaders
// 185 ms longer on 16 threads with the file cache warm, at every start, and costs a seek each on a hard disk. The answer
// goes into this log once per input id, and later starts take it from there: an input id is a hash of the control section
// and the code, so its answer never changes. 40-byte records (EarlyRec) checked the mask log's way (use-masks.bin): one
// that fails its check (a write cut short by a crash) is skipped byte by byte up to the next one that passes. Other
// processes (the launcher's background build) may append at the same time; an id twice is harmless.
typedef struct { uint8_t iid[32]; uint32_t early, check; } EarlyRec;
_Static_assert(sizeof(EarlyRec) == 40, "early-tests.bin record layout");
#define EARLY_MAGIC 0x52454654u                            // "TFER"
static PlatMutex early_lock = PLAT_MUTEX_INIT;             // the table, the log handle
static uint64_t *early_tab;   // open addressing on the id's first 8 bytes with bit 0 cleared, the answer in bit 0; 0 free
static uint32_t early_cap, early_n;
static int early_read, early_log_failed;
static PlatAppend *early_log;

static uint32_t early_rec_check(const EarlyRec *r) {       // FNV-1a over the record's first 36 bytes, seeded with the magic
    const uint8_t *p = (const uint8_t *)r;
    uint32_t h = 2166136261u ^ EARLY_MAGIC;
    for (size_t i = 0; i < offsetof(EarlyRec, check); i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static uint64_t early_tag(const uint8_t iid[32]) {
    uint64_t h;
    memcpy(&h, iid, 8);
    h &= ~1ull;
    return h ? h : 2;
}

// The answer for tag, -1 when the table has none. Caller holds early_lock.
static int early_find(uint64_t tag) {
    if (!early_cap) return -1;
    for (uint32_t j = (uint32_t)(tag >> 8) & (early_cap - 1); early_tab[j]; j = (j + 1) & (early_cap - 1))
        if ((early_tab[j] & ~1ull) == tag) return (int)(early_tab[j] & 1);
    return -1;
}

// Caller holds early_lock and found no answer for tag. Without memory to grow the answer is not kept (asked again).
static void early_insert(uint64_t tag, int early) {
    if ((early_n + 1) * 2 > early_cap) {
        uint32_t cap = early_cap ? early_cap * 2 : 16384;
        uint64_t *t = calloc(cap, sizeof *t);
        if (!t) return;
        for (uint32_t i = 0; i < early_cap; i++) {
            if (!early_tab[i]) continue;
            uint32_t j = (uint32_t)(early_tab[i] >> 8) & (cap - 1);
            while (t[j]) j = (j + 1) & (cap - 1);
            t[j] = early_tab[i];
        }
        free(early_tab);
        early_tab = t, early_cap = cap;
    }
    uint32_t j = (uint32_t)(tag >> 8) & (early_cap - 1);
    while (early_tab[j]) j = (j + 1) & (early_cap - 1);
    early_tab[j] = tag | (early ? 1 : 0), early_n++;
}

// The log's answers into the table, at the first question of the run. Caller holds early_lock.
static void early_load(void) {
    early_read = 1;
    char p[PATH_CAP + 32];
    snprintf(p, sizeof p, "%s/early-tests.bin", cache_dir);
    uint64_t len = 0, skipped = 0;
    uint8_t *f = read_file(p, &len);
    for (uint64_t o = 0; f && o + sizeof(EarlyRec) <= len;) {
        EarlyRec r;
        memcpy(&r, f + o, sizeof r);
        if (r.check != early_rec_check(&r) || r.early > 1) {
            skipped++, o++;
            continue;
        }
        uint64_t tag = early_tag(r.iid);
        if (early_find(tag) < 0) early_insert(tag, (int)r.early);
        o += sizeof r;
    }
    free(f);
    rt_log("gfx_shader: early-tests.bin: %u fragment programs' answers%s", early_n,
           skipped ? " (bytes without a valid record skipped)" : "");
}

// shader_of's early for a program loaded by input id alone: the log's answer, else from its stored inputs (then logged);
// 0 when they are not stored.
static int input_early_tests(const uint8_t iid[32]) {
    uint64_t tag = early_tag(iid);
    plat_mutex_lock(&early_lock);
    if (!early_read) early_load();
    int e = early_find(tag);
    plat_mutex_unlock(&early_lock);
    if (e >= 0) return e;
    Inputs in;
    if (!in_load(iid, &in)) return 0;
    e = early_of(in.stage, in.control, in.code, in.length);
    free(in.buf);
    EarlyRec r = {.early = (uint32_t)e};
    memcpy(r.iid, iid, 32);
    r.check = early_rec_check(&r);
    plat_mutex_lock(&early_lock);
    if (early_find(tag) < 0) {
        early_insert(tag, e);
        if (!early_log && !early_log_failed) {
            char p[PATH_CAP + 32];
            snprintf(p, sizeof p, "%s/early-tests.bin", cache_dir);
            if (!(early_log = plat_append_shared(p))) {
                early_log_failed = 1;
                rt_log("gfx_shader: cannot open %s for writing: the next start reads the inputs again", p);
            }
        }
        if (early_log && !plat_append_write(early_log, &r, sizeof r)) early_log_failed = 1;
    }
    plat_mutex_unlock(&early_lock);
    return e;
}

// ---- translation

// Keys the translator answered but could not translate (an error reply, or output disk_load rejects): not asked again
// in this run. A draw that needs one is skipped each frame instead of waiting for the same failed translation, which
// costs a translator round trip of up to a second per shader per frame. A missing translator is not remembered.
#define FAILED_CAP 4096
static uint64_t failed_keys[FAILED_CAP];   // open addressing on the key's first 8 bytes (0 = free)
static int failed_n;

static uint64_t failed_tag(const uint8_t key[32]) {
    uint64_t t;
    memcpy(&t, key, 8);
    return t ? t : 1;
}
static int failed_has(const uint8_t key[32]) {
    uint64_t t = failed_tag(key);
    int hit = 0;
    plat_mutex_lock(&cache_lock);
    for (unsigned i = (unsigned)t % FAILED_CAP, n = 0; n < FAILED_CAP && failed_keys[i]; i = (i + 1) % FAILED_CAP, n++)
        if (failed_keys[i] == t) { hit = 1; break; }
    plat_mutex_unlock(&cache_lock);
    return hit;
}
static const GfxShader *fail_keep(const uint8_t key[32], const char *why, const char *hex) {
    uint64_t t = failed_tag(key);
    plat_mutex_lock(&cache_lock);
    if (failed_n < FAILED_CAP * 3 / 4) {
        unsigned i = (unsigned)t % FAILED_CAP;
        while (failed_keys[i] && failed_keys[i] != t) i = (i + 1) % FAILED_CAP;
        if (!failed_keys[i]) failed_keys[i] = t, failed_n++;
    }
    plat_mutex_unlock(&cache_lock);
    return fail(why, hex);
}

// The translator's two files in the work folder as a shader, put into the store under the cache key (and its use
// mask, for a provisional key), the files removed; NULL when they are missing or malformed. A store that cannot be
// written any more gets loose files instead.
static GfxShader *translated_into_store(const Req *r, const GfxShaderAnswers *a, const char *spv_path,
                                        const char *res_path) {
    uint64_t spv_size = 0, res_size = 0;
    uint8_t *res = read_file(res_path, &res_size), *spv = read_file(spv_path, &spv_size);
    plat_file_delete(spv_path), plat_file_delete(res_path);
    // copies for the store: the shader takes the buffers over, and a fragment shader's own SPIR-V changes in memory
    // (vk_hdr_shader_swap) while the cache keeps the translator's
    uint8_t *spv_kept = res && spv ? malloc(spv_size) : NULL, *res_kept = spv_kept ? malloc(res_size) : NULL;
    if (res_kept) memcpy(spv_kept, spv, spv_size), memcpy(res_kept, res, res_size);
#ifdef GAME_NS2
    if (res_kept && strlen((const char *)res) == res_size) gmem_rev_fresh((const char *)res);   // (NUL after the last byte)
#endif
    // (0: a translation made now has the tests if its request asked for them, build_request)
    GfxShader *s = res_kept ? shader_of(r->key, r->iid, res, res_size, spv, spv_size, 0) : (free(res), free(spv), NULL);
    if (!s) return free(spv_kept), free(res_kept), NULL;
    UseMask m;
    uint8_t mk[32], miid[32];
    const uint8_t *name = r->key;
    if (!r->final) {                                       // named after the cache key, its mask remembered
        m = use_of(s);
        build_key(r->code_hash, a, &m, mk, miid);
        name = mk;
    }
    if (!store_put(PACK_SPV, name, spv_kept, spv_size) || !store_put(PACK_RES, name, res_kept, res_size)) {
        char nhex[65], p[PATH_CAP + 80];
        key_hex(name, nhex);
        shard_make(0, nhex);
        loose_path(0, nhex, ".spv", p);
        cache_write(p, spv_kept, spv_size);
        loose_path(0, nhex, ".res.json", p);
        cache_write(p, res_kept, res_size);
    }
    free(spv_kept), free(res_kept);
    if (!r->final) {
        use_store(r->code_hash, &m);
        memcpy(s->key, mk, 32), memcpy(s->iid, miid, 32);
    }
    return s;
}

static const GfxShader *translate_one(const Req *r, int stage, const uint8_t *control, const uint8_t *code,
                                      const GfxShaderAnswers *a) {
    const uint8_t *key = r->key;
    GfxShader *s;
    UseMask m;
    uint8_t mk[32], miid[32];
    // Another thread may have translated it while this one waited in flight_enter.
    const uint8_t *look = r->final ? key : NULL, *look_iid = r->iid;
    if (!r->final && use_find(r->code_hash, &m)) build_key(r->code_hash, a, &m, mk, miid), look = mk, look_iid = miid;
    if (look && (s = mem_find(look))) return plat_inc64(&n_hits), s;
    if (look && (s = disk_load(look, look_iid, early_of(stage, control, code, r->length)))) return plat_inc64(&n_hits), mem_insert(s);
    if (failed_has(key)) return NULL;   // failed before in this run (fail_keep)

#ifndef GAME_NS2
    uint64_t skip = stage == GFX_STAGE_CS ? 0 : CODE_SKIP;
#endif
    char hex[65], dir[PATH_CAP + 80], code_path[PATH_CAP + 200], spv_path[PATH_CAP + 200], res_path[PATH_CAP + 200];
    key_hex(key, hex);
    // The code file and the translator's two files. With the store they only pass through the work folder, which holds
    // a few at a time, and what they hold goes into the store (section "the store"); without it they stay as loose files.
    int stored = store_write;
    if (stored) {
        snprintf(dir, sizeof dir, "%s", work_dir);
    } else {
        shard_make(0, hex);
        shard_dir(0, hex, dir);
    }
    snprintf(code_path, sizeof code_path, "%s/%s.code", dir, hex);
    snprintf(spv_path, sizeof spv_path, "%s/%s.spv", dir, hex);
    snprintf(res_path, sizeof res_path, "%s/%s.res.json", dir, hex);
#ifdef GAME_NS2
    if (!write_file(code_path, code + r->xskip, (size_t)(r->xlen - r->xskip))) return fail("cannot write the code file", hex);
#else
    if (!write_file(code_path, code + skip, (size_t)(r->length - skip))) return fail("cannot write the code file", hex);
#endif
    size_t cap = 2 * PATH_CAP * 6 + 2 * r->c1_len + 8192;
    char *req = malloc(cap), reply[LINE_MAX_LEN];
    if (!req) return plat_file_delete(code_path), fail("out of memory", hex);
    build_request(req, hex, r->stage_name, code_path, r->c1, r->c1_len, a, control, dir,
                  early_of(stage, control, code, r->length));
    int ok = svc_request(req, reply, sizeof reply);
    // REKARINA_XLATE_KEEP=1: a last-frame variant's job stays as <key>.job (one request line) with its code, to run the
    // translator on by hand (totk_xlate --serve < <key>.job)
    static int keep = -1;
    if (keep < 0) keep = rt_knob("XLATE_KEEP", "0");
    int kept = keep && a && a->mvprev;
    if (kept) {
        char job_path[PATH_CAP + 200];
        snprintf(job_path, sizeof job_path, "%s/%s.job", dir, hex);
        write_file(job_path, req, strlen(req));
    }
    free(req);
    if (!kept) plat_file_delete(code_path);
    if (!ok) return fail("translator unavailable", hex);
    if (strncmp(reply, "ok ", 3)) {
        plat_file_delete(spv_path), plat_file_delete(res_path);
        return fail_keep(key, reply, hex);
    }
    if (stored) {
        s = translated_into_store(r, a, spv_path, res_path);
        if (!s) return fail_keep(key, "translator output missing or malformed", hex);
        in_store(s->iid, stage, control, code, r, a);
        plat_inc64(&n_xlated);
        return mem_insert(s);
    }
    if (cache_flush) plat_file_flush(spv_path), plat_file_flush(res_path);   // the translator wrote them: on disk first
    fresh_read = 1;   // the loose files it just wrote, not an older copy in the pack (gmem_rev_stale)
    s = disk_load_from(key, r->iid, FROM_LOOSE, 0);   // (0: as translated_into_store)
    fresh_read = 0;
    if (!s) return fail_keep(key, "translator output missing or malformed", hex);
    if (!r->final) {                                       // name the files after the cache key, remember the mask
        m = use_of(s);
        build_key(r->code_hash, a, &m, mk, miid);
        char mhex[65], to[PATH_CAP + 80];
        key_hex(mk, mhex);
        shard_make(0, mhex);                               // the cache key's folder, which may be another one
        loose_path(0, mhex, ".spv", to);
        int (*move)(const char *, const char *) = cache_flush ? plat_file_replace : plat_file_replace_lazy;
        int moved = move(spv_path, to);
        loose_path(0, mhex, ".res.json", to);
        moved = moved && move(res_path, to);
        if (moved) {
            use_store(r->code_hash, &m);
        } else {                                           // keep the mask for this run only
            plat_file_delete(spv_path), plat_file_delete(res_path), rt_log("gfx_shader: cannot rename %s", hex);
            plat_mutex_lock(&cache_lock);
            use_put(r->code_hash, 1, &m);
            plat_mutex_unlock(&cache_lock);
        }
        memcpy(s->key, mk, 32), memcpy(s->iid, miid, 32);
    }
    in_store(s->iid, stage, control, code, r, a);
    plat_inc64(&n_xlated);
    return mem_insert(s);
}

// The service round trip for a request that is in neither cache. One translation per cache key (per code hash while
// the use mask is unknown) runs at a time; different shaders run in parallel on the children.
static const GfxShader *translate(const Req *r, int stage, const uint8_t *control, const uint8_t *code,
                                  const GfxShaderAnswers *a) {
    int away = kern_core_away();
    const uint8_t *id = r->final ? r->key : r->code_hash;
    uint64_t tf = plat_now_ns();
    flight_enter(id);
    uint64_t t0 = plat_now_ns(), x0 = (uint64_t)n_xlated;
    const GfxShader *s = translate_one(r, stage, control, code, a);
    uint64_t t1 = plat_now_ns();
    plat_add64(&tm_flight, (int64_t)(t0 - tf)), plat_add64(&tm_one, (int64_t)(t1 - t0)), plat_inc64(&tm_n);
    if ((uint64_t)n_xlated != x0)   // translated here, not found in a cache: in play it goes into the ledger (prep.c)
        prep_note(PREP_XLATE, 0, (double)(t1 - t0) / 1e6);
    flight_leave(id);
    kern_core_back(&away);
    return s;
}

// ---- background translation (gfx_shader_get_async)
// svc_runtime_limit() workers, one per translator child. A job owns copies of the control section and the code, so the
// guest may free or rewrite its program while the job waits. A key stays in X.waits while its job is queued or running,
// and for good when the translation failed, so a failing shader is not sent again on every draw.
typedef struct XJob {
    struct XJob *next;
    int stage;
    Req r;                                                 // r.c1 points into code
    uint8_t *control, *code;
    GfxShaderAnswers a;
} XJob;

typedef struct XWait {
    struct XWait *next;
    uint8_t key[32];
    int failed;
} XWait;

static struct {
    PlatMutex lock;
    PlatCond work, done;                         // done: a job finished (gfx_shader_await)
    XJob *head, *tail;
    XWait *waits[256];
    int started;                                           // 1 running, -1 no thread could be created
} X = {PLAT_MUTEX_INIT, PLAT_COND_INIT, PLAT_COND_INIT};

static volatile int64_t n_async;

// Caller holds X.lock.
static XWait **wait_slot(const uint8_t key[32]) {
    XWait **w = &X.waits[key[0]];
    while (*w && memcmp((*w)->key, key, 32)) w = &(*w)->next;
    return w;
}

static void xlate_worker(void *arg) {
    (void)arg;
    for (;;) {
        plat_mutex_lock(&X.lock);
        while (!X.head) plat_cond_wait(&X.work, &X.lock);
        XJob *j = X.head;
        if (!(X.head = j->next)) X.tail = NULL;
        plat_mutex_unlock(&X.lock);
        const GfxShader *s = translate(&j->r, j->stage, j->control, j->code, &j->a);
        plat_mutex_lock(&X.lock);
        XWait **w = wait_slot(j->r.key), *e = *w;
        if (e && s) *w = e->next, free(e);
        else if (e) e->failed = 1;
        plat_mutex_unlock(&X.lock);
        plat_cond_broadcast(&X.done);
        if (s) plat_inc64(&n_async);
        free(j->control), free(j->code), free(j);
    }
    return;
}
const GfxShader *gfx_shader_get_async(int stage, const uint8_t *control, const uint8_t *code, uint64_t code_size,
                                      const GfxShaderAnswers *a, int *pending) {
    *pending = 0;
    uint64_t lskey = lskey_of(control, code, code_size);   // DEBUG-LSKEY
    CTL_NORM(control);
    Req r;
    if (!req_init(&r, stage, control, code, code_size, NULL, a)) return NULL;
    if (lskey) lskey_note(lskey, stage, r.key);   // DEBUG-LSKEY
    const GfxShader *s = get_async_one(r, stage, control, code, a, pending);
    if (s) ans_note(&r, stage, control, code, a, s);
    return s;
}

static const GfxShader *get_async_one(Req r, int stage, const uint8_t *control, const uint8_t *code,
                                      const GfxShaderAnswers *a, int *pending) {
    GfxShader *s = mem_find(r.key);
    if (s) return plat_inc64(&n_hits), s;
    plat_mutex_lock_shared(&X.lock);
    XWait *w = *wait_slot(r.key);
    int failed = w && w->failed;
    plat_mutex_unlock_shared(&X.lock);
    if (w) return *pending = !failed, NULL;
    paths();
    if (!cache_dir[0]) return fail("no cache directory", NULL);
    if (r.final && (s = disk_load(r.key, r.iid, early_of(stage, control, code, r.length)))) return plat_inc64(&n_hits), mem_insert(s);

    XJob *j = calloc(1, sizeof *j);
    XWait *e = calloc(1, sizeof *e);
    uint8_t *ctl = malloc(CONTROL_SIZE), *cd = malloc(r.length);
    plat_mutex_lock(&X.lock);
    if (!X.started) {
        int n = 0;
        for (int i = 0; i < svc_runtime_limit(); i++) {
            if (plat_thread_spawn(xlate_worker, NULL, "xlate", 0)) n++;
        }
        X.started = n ? 1 : -1;
        if (n) rt_log("gfx_shader: graphics shaders are translated by %d background workers (REKARINA_XLATE_PROCS)", n);
        else rt_log("gfx_shader: cannot start the translation workers; translating synchronously");
    }
    XWait **slot = wait_slot(r.key);
    int raced = *slot != NULL;                             // another thread queued it between the checks
    int queued = !raced && X.started == 1 && j && e && ctl && cd;
    if (queued) {
        memcpy(ctl, control, CONTROL_SIZE), memcpy(cd, code, r.length);
        *j = (XJob){.stage = stage, .r = r, .control = ctl, .code = cd, .a = *a};
        j->r.c1 = cd + (r.length - r.c1_len);
        memcpy(e->key, r.key, 32);
        *slot = e;
        if (X.tail) X.tail->next = j;
        else X.head = j;
        X.tail = j;
        plat_cond_signal(&X.work);
    }
    plat_mutex_unlock(&X.lock);
    if (queued) return *pending = 1, NULL;
    free(j), free(e), free(ctl), free(cd);
    if (raced) return *pending = 1, NULL;
    return translate(&r, stage, control, code, a);         // no worker or out of memory
}

const GfxShader *gfx_shader_await(int stage, const uint8_t *control, const uint8_t *code, uint64_t code_size,
                                  const GfxShaderAnswers *a) {
    int pending;
    CTL_NORM(control);
    const GfxShader *s = gfx_shader_get_async(stage, control, code, code_size, a, &pending);
    Req r;
    if (!pending || !req_init(&r, stage, control, code, code_size, NULL, a)) return s;
    uint64_t p0 = perf_begin();   // the wait counts as the render thread's translation time
    plat_mutex_lock(&X.lock);
    for (XJob *j = X.head, *prev = NULL; j; prev = j, j = j->next)
        if (!memcmp(j->r.key, r.key, 32)) {                // queued: to the front, the worker takes it next
            if (prev) {
                prev->next = j->next;
                if (X.tail == j) X.tail = prev;
                j->next = X.head, X.head = j;
            }
            break;
        }
    XWait *w;
    while ((w = *wait_slot(r.key)) && !w->failed) plat_cond_wait(&X.done, &X.lock);
    plat_mutex_unlock(&X.lock);
    perf_end(PERF_XLATE, p0);
    if (w) return NULL;                                    // failed: logged by the worker
    s = gfx_shader_get_async(stage, control, code, code_size, a, &pending);
    return pending ? NULL : s;
}

uint64_t gfx_shader_async_done(void) { return (uint64_t)n_async; }

void gfx_shader_counts(uint64_t *keys, uint64_t *translated) { *keys = (uint64_t)n_keys, *translated = (uint64_t)n_xlated; }

const uint8_t *gfx_shader_key(const GfxShader *s) { return s->key; }

const uint8_t *gfx_shader_input_id(const GfxShader *s) { return s->iid; }

// By input id: memory, then the disk cache under the current translator, then (xlate 1) a translation from the stored
// inputs. NULL when none has it; a failed translation is counted as a failure.
const GfxShader *gfx_shader_load_input(const uint8_t iid[32], int xlate) {
    paths();
    if (!cache_dir[0]) return NULL;
    uint8_t key[32];
    key_of_input(iid, key);
    GfxShader *s = mem_find(key);
    if (s) return s;
    if ((s = disk_load(key, iid, EARLY_UNKNOWN))) return mem_insert(s);
    Inputs in;
    if (!xlate || !in_load(iid, &in)) return NULL;
    const GfxShader *t = gfx_shader_get(in.stage, in.control, in.code, in.length, in.c1, &in.a);
    free(in.buf);
    return t;
}

// From the disk cache only, as a shader the caller owns and releases with gfx_shader_release_private (the boot library
// prebuild warms the driver's pipeline cache with it without keeping 40 KB per shader in memory). When the memory
// cache has it, that entry is returned with *owned 0 and must not be released. NULL when not cached.
const GfxShader *gfx_shader_load_private(const uint8_t iid[32], int *owned) {
    *owned = 0;
    paths();
    if (!cache_dir[0]) return NULL;
    uint8_t key[32];
    key_of_input(iid, key);
    GfxShader *s = mem_find(key);
    if (s) return s;
    if ((s = disk_load(key, iid, EARLY_UNKNOWN))) *owned = 1;
    return s;
}

void gfx_shader_release_private(const GfxShader *s) {
    if (s) shader_free((GfxShader *)s);
}

// ---- boot prewarm (gfx_shader_prewarm)

typedef struct {
    const uint8_t (*named)[32];                            // loaded into memory, results in out
    size_t n_named;
    const GfxShader **out;
    uint8_t (*other)[32];                                  // other stored inputs: translated when not cached, not loaded
    size_t n_other;
    volatile int64_t next, done;
    volatile int32_t missing, other_cached;
} Warm;

static void warm_worker(void *arg) {
    Warm *w = arg;
    for (;;) {
        size_t i = (size_t)plat_inc64(&w->next) - 1;
        if (i >= w->n_named + w->n_other) return;
        if (i < w->n_named) {
            if (!(w->out[i] = gfx_shader_load_input(w->named[i], 1))) plat_inc32(&w->missing);
        } else {
            const uint8_t *iid = w->other[i - w->n_named];
            uint8_t key[32];
            char hex[65];
            key_of_input(iid, key);
            key_hex(key, hex);
            PackEnt se;
            if (pack_find(PACK_SPV, key) || store_find(PACK_SPV, key, &se) || loose_exists(0, hex, ".spv"))
                plat_inc32(&w->other_cached);
            else gfx_shader_load_input(iid, 1);
        }
        plat_inc64(&w->done);
    }
}

static int iid_cmp(const void *x, const void *y) { return memcmp(x, y, 32); }

typedef struct {
    const uint8_t (*named)[32];
    size_t n_named, n, cap;
    uint8_t (*v)[32];
} InList;

static int in_collect(const char *file, void *ctx) {
    InList *l = ctx;
    char name[80];
    uint8_t iid[32];
    if (strlen(file) != 67) return 1;                      // 64 hex digits + ".in"
    memcpy(name, file, 64);
    name[64] = 0;
    if (!hex32(name, iid) || (l->n_named && bsearch(iid, l->named, l->n_named, 32, iid_cmp))) return 1;
    if (l->n == l->cap) {
        size_t c = l->cap ? l->cap * 2 : 1024;
        uint8_t (*t)[32] = realloc(l->v, c * 32);
        if (!t) return 0;
        l->v = t, l->cap = c;
    }
    memcpy(l->v[l->n++], iid, 32);
    return 1;
}

// The stored inputs not in named (sorted): ids parsed from the in/ file names.
static size_t other_inputs(const uint8_t (*named)[32], size_t n_named, uint8_t (**out)[32]) {
    char dir[PATH_CAP + 80];
    snprintf(dir, sizeof dir, "%s/in", cache_dir);
    InList l = {.named = named, .n_named = n_named};
    char name[68];
    for (uint32_t i = 0; i < pack_n; i++) {   // the packed inputs, under the name their loose file would have
        if ((pack_ix[i].kind & PACK_KIND) != PACK_IN) continue;
        key_hex(pack_ix[i].name, name);
        memcpy(name + 64, ".in", 4);
        if (!in_collect(name, &l)) break;
    }
    if (store_on) {   // the stored ones the pack does not hold (in_store adds none the pack has)
        plat_mutex_lock_shared(&store_lock);
        for (uint32_t i = 0; i < store_n; i++) {
            if ((store_ix[i].kind & PACK_KIND) != PACK_IN || pack_find(PACK_IN, store_ix[i].name) ||
                store_hash[store_probe(PACK_IN, store_ix[i].name)] != i + 1)   // (a later entry of the same name)
                continue;
            key_hex(store_ix[i].name, name);
            memcpy(name + 64, ".in", 4);
            if (!in_collect(name, &l)) break;
        }
        plat_mutex_unlock_shared(&store_lock);
    }
    // in_store writes no loose file for a packed input or one already loose in either place: no duplicates
    plat_file_list(dir, ".in", in_collect, &l);   // the one folder of older versions
    for (int b = 0; b < 256; b++) {
        char hex[3], d[PATH_CAP + 80];
        snprintf(hex, sizeof hex, "%02x", b);
        shard_dir(1, hex, d);
        plat_file_list(d, ".in", in_collect, &l);
    }
    return *out = l.v, l.n;
}

void gfx_shader_prewarm(const uint8_t (*iids)[32], size_t n, const GfxShader **out, int threads, int procs) {
    paths();
    double t0 = (double)plat_now_ms();
    memset(out, 0, n * sizeof *out);
    if (!cache_dir[0]) return;
    uint64_t xl0 = (uint64_t)n_xlated, fail0 = (uint64_t)n_failures;
    uint8_t (*sorted)[32] = n ? malloc(n * 32) : NULL;
    if (sorted) memcpy(sorted, iids, n * 32), qsort(sorted, n, 32, iid_cmp);
    Warm w = {.named = iids, .n_named = n, .out = out};
    w.n_other = other_inputs(sorted, sorted ? n : 0, &w.other);
    free(sorted);
    size_t total = w.n_named + w.n_other;
    threads = threads < 1 ? 1 : threads > 64 ? 64 : threads;
    if ((size_t)threads > total) threads = (int)(total ? total : 1);
    svc_set_limit(procs);
    PlatThread *t[64];
    int k = 0;
    for (int i = 0; i < threads; i++)
        if ((t[k] = plat_thread_new(warm_worker, &w, "shader prewarm"))) k++;
    if (!k) warm_worker(&w);
    for (int m = 0; m < k; m++)
        while (!plat_thread_join_ns(t[m], 2000000000u))
            rt_log("gfx_shader: prewarm: %lld of %zu shaders, %llu translated, %.0f ms", (long long)w.done, total,
                   (unsigned long long)((uint64_t)n_xlated - xl0), (double)plat_now_ms() - t0);
    svc_set_limit(svc_runtime_limit());
    rt_log("gfx_shader: prewarm: %zu shaders named by pipeline keys (%ld not available), %zu other stored inputs (%ld "
           "cached); %llu translated, %llu failed, with up to %d translators and %d threads, in %.0f ms", w.n_named,
           (long)w.missing, w.n_other, (long)w.other_cached, (unsigned long long)((uint64_t)n_xlated - xl0),
           (unsigned long long)((uint64_t)n_failures - fail0), procs, k, (double)plat_now_ms() - t0);
    free(w.other);
    {   // what the memory cache holds now (the process's memory on a 16 GB PC)
        uint64_t n = 0, spv = 0, refl = 0;
        plat_mutex_lock_shared(&cache_lock);
        for (int i = 0; i < BUCKETS; i++)
            for (const GfxShader *s = buckets[i]; s; s = s->next) n++, spv += s->spirv ? s->words * 4 : 0, refl += s->reflection_size;
        plat_mutex_unlock_shared(&cache_lock);
        rt_log("gfx_shader: memory cache after the prewarm: %llu shaders, %.1f MiB of SPIR-V, %.1f MiB of reflection text",
               (unsigned long long)n, spv / 1048576.0, refl / 1048576.0);
    }
}
// ---- Shader code parked (REKARINA_CODE_PARK, default 1)
// The memory cache holds every shader the pipeline keys name, and until 2026-11-24 each kept its SPIR-V for the whole
// run: 1,069 MiB on a player's 16 GB laptop ("memory cache after the prewarm"), all of it commit and most of it
// working set, kept for pipeline builds that may come: a build reads the words for a moment and the driver keeps its
// own copy. Now a cached shader whose words no one read for PARK_IDLE_S seconds is parked: the words are packed once
// with zstd (level 1; the pack's own ratio for these modules is about 6:1), kept packed and freed; the next reader
// unpacks them (a 100 KiB module in a fraction of a millisecond, beside a build of milliseconds to seconds).
// - gfx_shader_spirv pins the shader for the calling thread and notes it in the thread's list; nothing parks a pinned
//   shader. gfx_shader_code_release drops the calling thread's pins: the pipeline builders call it between two jobs,
//   when no pointer is held. A thread that never calls it (a debug reader on the replay thread) keeps its shaders
//   unpacked for good, as before; so does a thread whose list is full.
// - The parking thread (gfx_shader_park_start, after the entry step) walks the cache, takes its lock only to collect
//   candidates, and parks them outside it: a cached shader is never freed in a game run.
// - Shaders outside the cache (private loads, the runtime's own, depth-conversion twins) are never parked.
// REKARINA_CODE_PARK=0: every shader keeps its words, as before.
#define PARK_BUSY (-1)
#define PARK_IDLE_S 20u
static int park_on_ = -1;
static PlatMutex park_lock = PLAT_MUTEX_INIT;   // unpacking, one shader at a time
static volatile int64_t park_n, park_raw, park_packed, park_unpacks, park_unpack_ns, park_made;
static _Thread_local struct { GfxShader **s; int n, cap; } park_pins;   // the calling thread's pins (never freed: a thread's few KiB)
static int park_on(void) {
    if (park_on_ < 0) park_on_ = rt_knob("CODE_PARK", "1") != 0;
    return park_on_;
}
static uint32_t park_now_s(void) { return (uint32_t)(plat_now_ms() / 1000u) + 1; }

const uint32_t *gfx_shader_spirv(const GfxShader *cs, uint64_t *words) {
    GfxShader *s = (GfxShader *)cs;
    if (words) *words = s->words;
    if (!s->parkable || !park_on()) return s->spirv;
    for (;;) {
        int32_t p = __atomic_load_n(&s->pins, __ATOMIC_ACQUIRE);
        if (p == PARK_BUSY) { plat_yield(); continue; }   // being parked: a fraction of a millisecond
        if (__atomic_compare_exchange_n(&s->pins, &p, p + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
    }
    __atomic_store_n(&s->code_used, park_now_s(), __ATOMIC_RELAXED);
    if (park_pins.n == park_pins.cap) {
        int cap = park_pins.cap ? park_pins.cap * 2 : 64;
        GfxShader **g = realloc(park_pins.s, sizeof *g * (size_t)cap);
        if (g) park_pins.s = g, park_pins.cap = cap;
    }
    if (park_pins.n < park_pins.cap) park_pins.s[park_pins.n++] = s;   // no memory for the list: the pin stays for good
    uint32_t *w = __atomic_load_n(&s->spirv, __ATOMIC_ACQUIRE);
    if (!w) {
        uint64_t t0 = plat_now_ns();
        plat_mutex_lock(&park_lock);
        if (!(w = s->spirv)) {
            size_t bytes = (size_t)s->words * 4;
            if (!(w = malloc(bytes))) rt_fatal("gfx_shader: out of memory (a parked shader's %zu bytes)", bytes);
            size_t got = ZSTD_decompress(w, bytes, s->zcode, s->zsize);
            if (ZSTD_isError(got) || got != bytes)
                rt_fatal("gfx_shader: a parked shader does not unpack (%zu of %zu bytes)", ZSTD_isError(got) ? (size_t)0 : got, bytes);
            __atomic_store_n(&s->spirv, w, __ATOMIC_RELEASE);
            plat_add64(&park_n, -1), plat_add64(&park_raw, -(int64_t)bytes);
            plat_add64(&park_unpacks, 1), plat_add64(&park_unpack_ns, (int64_t)(plat_now_ns() - t0));
        }
        plat_mutex_unlock(&park_lock);
    }
    return w;
}

uint64_t gfx_shader_words(const GfxShader *s) { return s->words; }   // the size alone: nothing is unpacked or pinned

void gfx_shader_code_release(void) {
    for (int i = 0; i < park_pins.n; i++) __atomic_sub_fetch(&park_pins.s[i]->pins, 1, __ATOMIC_RELEASE);
    park_pins.n = 0;
}

static int park_one(GfxShader *s, uint32_t now) {   // the parking thread; 1 when it parked s
    if (!s->spirv || __atomic_load_n(&s->pins, __ATOMIC_ACQUIRE) != 0 ||
        now - __atomic_load_n(&s->code_used, __ATOMIC_RELAXED) < PARK_IDLE_S)
        return 0;
    int32_t free_ = 0;
    if (!__atomic_compare_exchange_n(&s->pins, &free_, PARK_BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    size_t bytes = (size_t)s->words * 4;
    int ok = 1;
    if (!s->zcode) {
        size_t cap = ZSTD_compressBound(bytes);
        uint8_t *z = malloc(cap);
        size_t n = z ? ZSTD_compress(z, cap, s->spirv, bytes, 1) : 0;
        if (!z || ZSTD_isError(n) || n >= bytes || n > UINT32_MAX) free(z), ok = 0;   // does not pack: it stays as it is
        else {
            uint8_t *fit = realloc(z, n);
            s->zcode = fit ? fit : z, s->zsize = (uint32_t)n;
            plat_add64(&park_packed, (int64_t)n), plat_add64(&park_made, 1);
        }
    }
    if (ok) {
        uint32_t *old = s->spirv;
        __atomic_store_n(&s->spirv, NULL, __ATOMIC_RELEASE);
        free(old);
        plat_add64(&park_n, 1), plat_add64(&park_raw, (int64_t)bytes);
    } else {
        s->parkable = 0;
    }
    __atomic_store_n(&s->pins, 0, __ATOMIC_RELEASE);
    return ok;
}

static void park_main(void *arg) {
    (void)arg;   // at normal priority: a reader spins while a shader is being parked, so this thread must not be starved
    int64_t said = -1;
    uint32_t said_s = 0;
    int sweep = 0;
    {   // REKARINA_CODE_PARK_DELAY_S=<s> (a test): the first sweep waits that long, so that it runs in a scene at rest and
        // the commit line around it shows what the parking gives back
        const char *e = cfg_get("REKARINA_CODE_PARK_DELAY_S");
        if (e && atoi(e) > 0) plat_sleep_ms((uint32_t)atoi(e) * 1000u);
    }
    for (;;) {
        plat_sleep_ms(2000);
        uint32_t now = park_now_s();
        double proc0 = 0, proc1 = 0, used, limit;
        int64_t raw0 = park_raw;
        if (!sweep) plat_commit_info(&proc0, &used, &limit);
        for (int b = 0; b < BUCKETS; b++) {
            GfxShader *c[32];
            int n = 0;
            plat_mutex_lock_shared(&cache_lock);
            for (GfxShader *s = buckets[b]; s && n < 32; s = s->next)
                if (s->parkable && s->spirv && !s->pins && now - s->code_used >= PARK_IDLE_S) c[n++] = s;
            plat_mutex_unlock_shared(&cache_lock);
            int did = 0;
            for (int i = 0; i < n; i++) did += park_one(c[i], now);
            if (did) plat_sleep_ms(1);   // a few hundred microseconds of packing at a time, then the core goes back
        }
        if (!sweep++ && park_raw > raw0) {   // the first sweep takes what the entry step never read: the process's commit around it
            plat_commit_info(&proc1, &used, &limit);
            rt_log("gfx_shader: shader code parked, the first sweep: %.1f MiB of SPIR-V freed in %.1f s; the process's commit %.0f MB "
                   "before it, %.0f MB after", (park_raw - raw0) / 1048576.0, (double)(park_now_s() - now), proc0, proc1);
        }
        int64_t pn = park_n;
        if (pn != said && now - said_s >= 30) {
            said = pn, said_s = now;
            int64_t u = park_unpacks;
            rt_log("gfx_shader: shader code parked: %lld shaders, %.1f MiB of SPIR-V freed, %.1f MiB kept packed for %lld "
                   "shaders; unpacked again so far %lld times, %.3f ms each (REKARINA_CODE_PARK)", (long long)pn,
                   park_raw / 1048576.0, park_packed / 1048576.0, (long long)park_made, (long long)u,
                   u ? park_unpack_ns / 1e6 / (double)u : 0.0);
        }
    }
}

void gfx_shader_park_start(void) {
    static int32_t started;
    if (!park_on() || plat_xchg32(&started, 1)) return;
    if (!plat_thread_spawn(park_main, NULL, "shader code park", 0)) rt_log("gfx_shader: the parking thread did not start: shader code stays unpacked");
}

int gfx_shader_stage(const GfxShader *s) { return s->stage; }

int gfx_shader_resources(const GfxShader *s, int kind, const GfxShaderRes **res) {
    if (kind < 0 || kind >= GFX_RES_KINDS) return 0;
    if (res) *res = s->res[kind];
    return s->nres[kind];
}

// The slots of the use mask: answers outside it select the same translation (mask_answers), so a caller may leave
// their texture and image types zero. Parses the reflection: callers keep the result.
uint32_t gfx_shader_slot_mask(const GfxShader *s) { return use_of(s).slots; }

uint32_t gfx_shader_inputs(const GfxShader *s, GfxShaderIo io[32]) {
    if (io) memcpy(io, s->in, sizeof s->in);
    return s->in_mask;
}

uint32_t gfx_shader_mvprev_banks(const GfxShader *s) { return s->mvprev_banks; }

int gfx_shader_palette(const GfxShader *s, int *slot, int *storage, uint32_t *joints, uint32_t *raw_joints) {
    if (!s->pal_stride) return 0;
    *slot = s->pal_slot, *storage = s->pal_storage, *joints = s->pal_joints, *raw_joints = s->pal_raw_joints;
    return s->pal_stride;
}

uint32_t gfx_shader_outputs(const GfxShader *s, GfxShaderIo io[32]) {
    if (io) memcpy(io, s->out, sizeof s->out);
    return s->out_mask;
}

void gfx_shader_local_size(const GfxShader *s, uint32_t local[3]) { memcpy(local, s->local, sizeof s->local); }
int gfx_shader_mesh_prim(const GfxShader *s) { return s->mesh_prim; }

// ---- answers met in play
// The translated-shader key includes the answers a draw's state implies, so a translation made without play (the
// census) does not match the keys play asks for. Every (program, answers) that a gfx_shader_get* call resolves is
// recorded next to pipeline-keys.bin, so the first-start preparation (Task 2.6, here the REKARINA_TEST_PREPARE_SHADERS hook)
// translates exactly the variants play needs, from these files alone:
//   shader-answers.bin  "TOTKSANS", version, record size; records: stage (u32), code hash, input id, pack_answers bytes
//                       of the full answers, zero padding. One record per input id: answers outside the shader's use
//                       mask do not change its SPIR-V, are out of its input id and cache key (mask_answers) and so do
//                       not make records of their own (a fight run meets 4126 full pairs, 1238 input ids). The full
//                       answers are kept so a translator with a wider mask still gets them. Under a new translator
//                       the masks, hence the input ids, are new, and play appends records for them.
//   shader-programs.bin "TOTKSPRG", version, 0; records: stage, length, c1 length (u32 each), code hash, control section,
//                       code[length], c1. One per code hash; written before the answers that name it. Game content:
//                       it stays in the ignored pipeline cache directory.
// A file with another header is rewritten; a torn tail (killed process) is cut off at open.
#define ANS_VERSION 1
#define ANS_PACKED 147                                     // pack_answers' size
#define ANS_REC (4 + 32 + 32 + ANS_PACKED + 1)
#define PRG_VERSION 1
#define PRG_HEAD (12 + 32 + CONTROL_SIZE)
typedef struct { char magic[8]; uint32_t version, rec_size; } RecHeader;
typedef struct { uint64_t *v; uint32_t cap, n; } Set64;    // open addressing, 0 empty
typedef struct { uint8_t *p; size_t n, cap; } Bytes;

static struct {
    PlatMutex lock;
    volatile int32_t on;
    char ans_path[PATH_CAP], prg_path[PATH_CAP];
    Set64 pairs, progs;                                    // input ids, code hashes seen (in the files or this run)
    Bytes ans, prg;                                        // pending
    uint64_t pairs_new;                                    // added this run
} RC = {PLAT_MUTEX_INIT};

static int set_add(Set64 *s, uint64_t h) {                 // 1 if new
    h = h ? h : 1;
    if ((s->n + 1) * 2 > s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        if (!t) return 0;
        for (uint32_t i = 0; i < s->cap; i++)
            if (s->v[i]) {
                uint32_t j = (uint32_t)s->v[i] & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = s->v[i];
            }
        free(s->v), s->v = t, s->cap = cap;
    }
    uint32_t j = (uint32_t)h & (s->cap - 1);
    for (; s->v[j]; j = (j + 1) & (s->cap - 1))
        if (s->v[j] == h) return 0;
    s->v[j] = h, s->n++;
    return 1;
}

static int bytes_put(Bytes *b, const void *p, size_t n) {
    if (!n) return 1;
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 65536;
        while (cap < b->n + n) cap *= 2;
        uint8_t *t = realloc(b->p, cap);
        if (!t) return 0;
        b->p = t, b->cap = cap;
    }
    memcpy(b->p + b->n, p, n), b->n += n;
    return 1;
}

static uint64_t hash8(const uint8_t *sha) {
    uint64_t v;
    memcpy(&v, sha, 8);
    return v;
}

static void unpack_answers(const uint8_t *p, GfxShaderAnswers *a) {
    memset(a, 0, sizeof *a);
    memcpy(a->tex_type, p, 32), p += 32;
    memcpy(a->img_type, p, 32), p += 32;
    memcpy(a->img_format, p, 32), p += 32;
    memcpy(a->attr_type, p, 32), p += 32;
    memcpy(a->frag_out_type, p, 8), p += 8;
    for (int i = 0; i < 3; i++) a->local[i] = (uint16_t)(p[0] | p[1] << 8), p += 2;
    memcpy(&a->shared_bytes, p, 4), p += 4;
    a->depth_minus_w = *p & 0x7f, a->mvprev = *p >> 7;
}

// Reads a record file's body (after its header) into *body; 0 when absent, and a file with another header is removed.
static int rec_read(const char *path, const char *magic, uint32_t version, uint32_t rec_size, uint8_t **body, size_t *n) {
    *body = NULL, *n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    RecHeader h;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    int ok = len >= (long)sizeof h && fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, magic, 8) &&
             h.version == version && h.rec_size == rec_size;
    if (ok && len > (long)sizeof h) {
        *n = (size_t)len - sizeof h;
        ok = (*body = malloc(*n)) && fread(*body, 1, *n, f) == *n;
    }
    fclose(f);
    if (!ok) {
        free(*body), *body = NULL, *n = 0;
        if (len > 0) rt_log("gfx_shader: %s has another format or version; it is rewritten", path), remove(path);
    }
    return ok;
}

// Walks shader-programs.bin records; returns the byte length of the whole records. fn may be NULL.
static size_t prg_walk(const uint8_t *b, size_t n, void (*fn)(const uint8_t *rec, void *ctx), void *ctx) {
    size_t o = 0;
    while (n - o >= PRG_HEAD) {
        uint32_t len, c1;
        memcpy(&len, b + o + 4, 4), memcpy(&c1, b + o + 8, 4);
        size_t size = PRG_HEAD + (size_t)len + c1;
        if (len > (64u << 20) || c1 > len || size > n - o) break;
        if (fn) fn(b + o, ctx);
        o += size;
    }
    return o;
}

static void prg_seen(const uint8_t *rec, void *ctx) { set_add(ctx, hash8(rec + 12)); }

static void truncate_to(const char *path, size_t size) {
    if (!plat_file_truncate(path, size)) return;
    rt_log("gfx_shader: %s had a torn tail; cut to %zu bytes", path, size);
}

void gfx_shader_record_at(const char *keys_path) {
    if (!keys_path || !keys_path[0] || RC.on) return;
    plat_mutex_lock(&RC.lock);
    const char *slash = strrchr(keys_path, '\\'), *fs = strrchr(keys_path, '/');
    if (fs > slash) slash = fs;
    int dir = slash ? (int)(slash + 1 - keys_path) : 0;
    snprintf(RC.ans_path, sizeof RC.ans_path, "%.*sshader-answers.bin", dir, keys_path);
    snprintf(RC.prg_path, sizeof RC.prg_path, "%.*sshader-programs.bin", dir, keys_path);
    uint8_t *b;
    size_t n;
    if (rec_read(RC.ans_path, "TOTKSANS", ANS_VERSION, ANS_REC, &b, &n)) {
        for (size_t o = 0; o + ANS_REC <= n; o += ANS_REC) set_add(&RC.pairs, hash8(b + o + 36));
        if (n % ANS_REC) truncate_to(RC.ans_path, sizeof(RecHeader) + n / ANS_REC * ANS_REC);
    }
    free(b);
    if (rec_read(RC.prg_path, "TOTKSPRG", PRG_VERSION, 0, &b, &n)) {
        size_t whole = prg_walk(b, n, prg_seen, &RC.progs);
        if (whole != n) truncate_to(RC.prg_path, sizeof(RecHeader) + whole);
    }
    free(b);
    rt_log("gfx_shader: recording answers met in play to %s (%u records, %u programs recorded before)", RC.ans_path,
           RC.pairs.n, RC.progs.n);
    plat_xchg32(&RC.on, 1);
    plat_mutex_unlock(&RC.lock);
}

// A get resolved (r, a) to s: queue the record when its input id is new, and its program when new. Cost: a set
// lookup under a lock per call; gets happen per (program, answers) change in vk_exec_draw's shader table, not per draw.
static void ans_note(const Req *r, int stage, const uint8_t *control, const uint8_t *code, const GfxShaderAnswers *a,
                     const GfxShader *s) {
    if (!RC.on) return;
    uint32_t st = (uint32_t)stage;
    plat_mutex_lock(&RC.lock);
    if (set_add(&RC.pairs, hash8(s->iid))) {
        uint8_t rec[ANS_REC] = {0};
        memcpy(rec, &st, 4), memcpy(rec + 4, r->code_hash, 32), memcpy(rec + 36, s->iid, 32);
        pack_answers(rec + 68, a);
        if (set_add(&RC.progs, hash8(r->code_hash))) {
            uint32_t head[3] = {st, r->length, r->c1_len};
            bytes_put(&RC.prg, head, 12), bytes_put(&RC.prg, r->code_hash, 32);
            bytes_put(&RC.prg, control, CONTROL_SIZE), bytes_put(&RC.prg, code, r->length);
            bytes_put(&RC.prg, r->c1, r->c1_len);
        }
        bytes_put(&RC.ans, rec, sizeof rec);
        RC.pairs_new++;
    }
    plat_mutex_unlock(&RC.lock);
}

static int rec_append(const char *path, const char *magic, uint32_t version, uint32_t rec_size, const Bytes *b) {
    FILE *f = fopen(path, "ab");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    int ok = 1;
    if (ftell(f) == 0) {
        RecHeader h = {{0}, version, rec_size};
        memcpy(h.magic, magic, 8);
        ok = fwrite(&h, sizeof h, 1, f) == 1;
    }
    ok = ok && fwrite(b->p, 1, b->n, f) == b->n;
    return !fclose(f) && ok;
}

static PlatMutex rec_io = PLAT_MUTEX_INIT;   // the record files: appends in order, no read during an append

void gfx_shader_record_flush(int force) {
    static volatile int64_t last;
    int64_t now = (int64_t)plat_now_ms();
    if (!RC.on || (!force && now - last < 2000)) return;
    last = now;
    // The files are written outside RC.lock, which the render thread takes to record a new answer.
    plat_mutex_lock(&rec_io);
    plat_mutex_lock(&RC.lock);
    Bytes ans = RC.ans, prg = RC.prg;
    RC.ans = (Bytes){0}, RC.prg = (Bytes){0};
    uint64_t total = RC.pairs.n, added = RC.pairs_new;
    plat_mutex_unlock(&RC.lock);
    if (prg.n && !rec_append(RC.prg_path, "TOTKSPRG", PRG_VERSION, 0, &prg)) rt_log("gfx_shader: cannot write %s", RC.prg_path);
    if (ans.n && !rec_append(RC.ans_path, "TOTKSANS", ANS_VERSION, ANS_REC, &ans)) rt_log("gfx_shader: cannot write %s", RC.ans_path);
    plat_mutex_unlock(&rec_io);
    if (ans.n) rt_log("gfx_shader: answers: %zu new records appended (%llu new this run, %llu recorded)", ans.n / ANS_REC,
                      (unsigned long long)added, (unsigned long long)total);
    free(ans.p), free(prg.p);
}

// ---- preparation from record files: the answers met in play (REKARINA_TEST_PREPARE_SHADERS=1) or the seed that
// tools/prepare_shaders.py writes from the MacNativeGames shader list (rekarina.exe --prepare-shaders). Both use the record
// layouts above; a seed record has a zero input id (the use mask, hence the id, is the translator's to find) and its
// pad byte holds the list priority (0 title, 1 warm-up, 2 rest) and SEED_DEFAULT for a default variant, which
// gfx_shader_guess_refine may correct after its first translation.
#define SEED_DEFAULT 0x80
typedef struct { const uint8_t *rec; } PrgIdx;
typedef struct { PrgIdx *idx; size_t n; } PrgList;
typedef struct {
    PrgList progs;
    const uint8_t *ans;
    size_t n_ans;
    uint8_t (*iid)[32];                                    // per answers record: the resolved input id, zero on failure
    volatile int64_t next, done, missing, failed, refined;
} Prep;

static int prg_cmp(const void *x, const void *y) { return memcmp(((const PrgIdx *)x)->rec + 12, ((const PrgIdx *)y)->rec + 12, 32); }

static void prg_collect(const uint8_t *rec, void *ctx) {
    PrgList *l = ctx;
    l->idx[l->n++].rec = rec;
}

static void prep_worker(void *arg) {
    Prep *p = arg;
    for (;;) {
        size_t i = (size_t)plat_inc64(&p->next) - 1;
        if (i >= p->n_ans) return;
        const uint8_t *r = p->ans + i * ANS_REC;
        uint8_t key_rec[12 + 32];
        memcpy(key_rec + 12, r + 4, 32);
        PrgIdx k = {key_rec}, *e = bsearch(&k, p->progs.idx, p->progs.n, sizeof k, prg_cmp);
        if (!e) {
            plat_inc64(&p->missing), plat_inc64(&p->done);
            continue;
        }
        uint32_t st, len;
        memcpy(&st, e->rec, 4), memcpy(&len, e->rec + 4, 4);
        const uint8_t *control = e->rec + 44, *code = control + CONTROL_SIZE, *c1 = code + len;
        GfxShaderAnswers a, b;
        unpack_answers(r + 68, &a);
        const GfxShader *s = gfx_shader_get((int)st, control, code, len, c1, &a), *t;
        if (s && r[ANS_REC - 1] & SEED_DEFAULT && gfx_shader_guess_refine(s, (int)st, &a, &b) &&
            (t = gfx_shader_get((int)st, control, code, len, c1, &b)))
            s = t, plat_inc64(&p->refined);
        if (!s) plat_inc64(&p->failed);
        else if (p->iid) memcpy(p->iid[i], s->iid, 32);
        plat_inc64(&p->done);
    }
}

// Translates every record of ans_path whose program is in prg_path on `threads` threads with up to `procs` translators.
// *ans_out, *iid_out (optional; free them): the answers records and the input id each resolved to (zero: failed).
// Returns the record count, -1 without the files.
static long long prepare_files(const char *ans_path, const char *prg_path, int threads, int procs, const char *what,
                               uint8_t **ans_out, uint8_t (**iid_out)[32]) {
    paths();
    double t0 = (double)plat_now_ms();
    uint8_t *ab = NULL, *pb = NULL;
    size_t an = 0, pn = 0;
    if (!rec_read(ans_path, "TOTKSANS", ANS_VERSION, ANS_REC, &ab, &an) ||
        !rec_read(prg_path, "TOTKSPRG", PRG_VERSION, 0, &pb, &pn)) {
        rt_log("gfx_shader: prepare: no %s (%s)", what, ans_path);
        free(ab), free(pb);
        return -1;
    }
    Prep p = {.progs = {calloc(pn / PRG_HEAD + 1, sizeof(PrgIdx)), 0}, .ans = ab, .n_ans = an / ANS_REC};
    if (iid_out) p.iid = calloc(p.n_ans + 1, 32);
    if (!p.progs.idx || (iid_out && !p.iid)) return free(p.progs.idx), free(p.iid), free(ab), free(pb), -1;
    prg_walk(pb, pn, prg_collect, &p.progs);
    qsort(p.progs.idx, p.progs.n, sizeof *p.progs.idx, prg_cmp);
    uint64_t xl0 = (uint64_t)n_xlated;
    threads = threads < 1 ? 1 : threads > 64 ? 64 : threads;
    svc_set_limit(procs);
    PlatThread *t[64];
    int k = 0;
    for (int i = 0; i < threads; i++)
        if ((t[k] = plat_thread_new(prep_worker, &p, "shader prepare"))) k++;
    if (!k) prep_worker(&p);
    int64_t was[5] = {tm_xchg, tm_svc_wait, tm_flight, tm_one, tm_n};
    double tw = (double)plat_now_ms();
    for (int m = 0; m < k; m++)
        while (!plat_thread_join_ns(t[m], 5000000000u)) {
            // the window since the line before: translators busy on average, and a translation's time by part (ms)
            int64_t now[5] = {tm_xchg, tm_svc_wait, tm_flight, tm_one, tm_n}, d[5];
            for (int j = 0; j < 5; j++) d[j] = now[j] - was[j], was[j] = now[j];
            double tn = (double)plat_now_ms(), per = d[4] ? 1e6 * (double)d[4] : 1;
            rt_log("gfx_shader: prepare: %lld of %zu pairs, %llu translated, %.0f ms; %.1f of %d translators busy, a "
                   "translation %.0f ms: translator %.0f, waiting for one %.0f, cache files %.0f, same program %.0f",
                   (long long)p.done, p.n_ans, (unsigned long long)((uint64_t)n_xlated - xl0), tn - t0,
                   (double)d[0] / 1e6 / (tn - tw > 1 ? tn - tw : 1), procs, (double)(d[3] + d[2]) / per,
                   (double)d[0] / per, (double)d[1] / per, (double)(d[3] - d[0] - d[1]) / per, (double)d[2] / per);
            tw = tn;
        }
    svc_set_limit(svc_runtime_limit());
    rt_log("gfx_shader: prepare: %zu %s of %zu programs: %llu translated, %lld failed, %lld without a program, the rest "
           "cached; %lld default variants refined; %.0f ms", p.n_ans, what, p.progs.n,
           (unsigned long long)((uint64_t)n_xlated - xl0), (long long)p.failed, (long long)p.missing, (long long)p.refined,
           (double)plat_now_ms() - t0);
    free(p.progs.idx), free(pb);
    if (ans_out) *ans_out = ab;
    else free(ab);
    if (iid_out) *iid_out = p.iid;
    return (long long)p.n_ans;
}

void gfx_shader_prepare_recorded(int threads, int procs) {
    if (!RC.on) {
        rt_log("gfx_shader: prepare: no recorded answers (not recording)");
        return;
    }
    prepare_files(RC.ans_path, RC.prg_path, threads, procs, "recorded pairs", NULL, NULL);
}

// ---- prepared variants (shader-prepared.bin next to pipeline-keys.bin)
// "TOTKSPRP", version, record size; records: stage, priority, 2 zero bytes, input id. gfx_shader_prepare_seed writes
// them in priority order, one per input id; gfx_shader_warm_list reads them at boot.
#define PRP_VERSION 1
#define PRP_REC 36

int gfx_shader_prepare_seed(const char *dir, int threads, int procs) {
    char ans[PATH_CAP + 32], prg[PATH_CAP + 32], out[PATH_CAP + 32];
    snprintf(ans, sizeof ans, "%s/seed-answers.bin", dir);
    snprintf(prg, sizeof prg, "%s/seed-programs.bin", dir);
    snprintf(out, sizeof out, "%s/shader-prepared.bin", dir);
    double t0 = (double)plat_now_ms();
    uint64_t fail0 = (uint64_t)n_failures;
    uint8_t *ab = NULL, (*iid)[32] = NULL;
    long long n = prepare_files(ans, prg, threads, procs, "seed variants", &ab, &iid);
    if (n < 0) return 1;
    uint8_t *recs = calloc((size_t)n + 1, PRP_REC);
    static const uint8_t zero[32];
    size_t u = 0, by[3] = {0}, stages[6] = {0};
    Set64 seen = {0};
    for (long long i = 0; recs && i < n; i++) {           // seed records come in priority order: the first id wins
        if (!memcmp(iid[i], zero, 32) || !set_add(&seen, hash8(iid[i]))) continue;
        uint8_t *r = recs + u * PRP_REC;
        const uint8_t *a = ab + (size_t)i * ANS_REC;
        r[0] = a[0] < 6 ? a[0] : 0, r[1] = (a[ANS_REC - 1] & 0x7f) > 2 ? 2 : a[ANS_REC - 1] & 0x7f;
        memcpy(r + 4, iid[i], 32);
        by[r[1]]++, stages[r[0]]++, u++;
    }
    free(seen.v);
    RecHeader h = {{'T', 'O', 'T', 'K', 'S', 'P', 'R', 'P'}, PRP_VERSION, PRP_REC};
    uint8_t *file = recs ? malloc(sizeof h + u * PRP_REC + 1) : NULL;
    int ok = file != NULL;
    if (ok) {
        memcpy(file, &h, sizeof h), memcpy(file + sizeof h, recs, u * PRP_REC);
        ok = plat_file_write_atomic(out, file, sizeof h + u * PRP_REC);
    }
    char msg[640];
    snprintf(msg, sizeof msg, "gfx_shader: prepared %zu shader variants (vertex %zu, fragment %zu, compute %zu; title %zu, "
             "warm-up %zu, other %zu) from %lld seed records, %llu translations failed, in %.0f ms; %s %s", u,
             stages[GFX_STAGE_VS], stages[GFX_STAGE_FS], stages[GFX_STAGE_CS], by[0], by[1], by[2], n,
             (unsigned long long)((uint64_t)n_failures - fail0), (double)plat_now_ms() - t0,
             ok ? "wrote" : "cannot write", out);
    rt_log("%s", msg);
    printf("%s\n", msg);
    free(file), free(recs), free(iid), free(ab);
    return ok ? 0 : 1;
}

// The setup writes the prepared list into the game folder, beside pipeline-keys.bin and pipeline-cache.bin. A player
// who moved the caches elsewhere (rekarina.ini pipeline_cache and shader_cache) left it there: the runs looked for it in
// the new folder only, so neither the launcher's background build nor the game's entry step built a prepared variant's
// library, and every one waited for its first draw (a GTX 1650 after a driver change, 2026-12-04: draws held 4 s each
// at an arrival). The cache folder's own copy wins; the game folder's, which the setup's updates keep current, follows.
void gfx_shader_prepared_path(const char *dir, char *out, size_t cap) {
    snprintf(out, cap, "%s/shader-prepared.bin", dir);
    if (plat_file_exists(out)) return;
    char exe[PATH_CAP];
    if (!plat_exe_path(exe, sizeof exe)) return;
    char *cut = plat_last_sep(exe);
    if (!cut) return;
    *cut = 0;
    char alt[PATH_CAP + 32];
    snprintf(alt, sizeof alt, "%s/shader-prepared.bin", exe);
    if (!plat_file_exists(alt)) return;
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        rt_log("gfx_shader: no shader-prepared.bin in %s: the game folder's is read (the caches were moved)", dir);
    snprintf(out, cap, "%s", alt);
}

// The variants the boot prebuild warms, most likely first: every input id play recorded (shader-answers.bin, priority
// 0), then the prepared ones (shader-prepared.bin, priority 1 + their list priority). One entry per input id.
size_t gfx_shader_warm_list(GfxWarmEnt **out) {
    *out = NULL;
    if (!RC.on) return 0;
    char prp[PATH_CAP + 32], adir[PATH_CAP];
    size_t al = strlen(RC.ans_path) - strlen("shader-answers.bin");   // its folder with the separator, or nothing
    snprintf(adir, sizeof adir, "%.*s", al ? (int)al - 1 : 1, al ? RC.ans_path : ".");
    gfx_shader_prepared_path(adir, prp, sizeof prp);
    uint8_t *ab = NULL, *pb = NULL;
    size_t an = 0, pn = 0;
    plat_mutex_lock(&rec_io);                      // no append meanwhile
    rec_read(RC.ans_path, "TOTKSANS", ANS_VERSION, ANS_REC, &ab, &an);
    plat_mutex_unlock(&rec_io);
    rec_read(prp, "TOTKSPRP", PRP_VERSION, PRP_REC, &pb, &pn);
    size_t na = an / ANS_REC, np = pn / PRP_REC, n = 0;
    GfxWarmEnt *e = calloc(na + np + 1, sizeof *e);
    Set64 seen = {0};
    for (size_t i = 0; e && i < na; i++) {
        const uint8_t *r = ab + i * ANS_REC;
        if (!set_add(&seen, hash8(r + 36))) continue;
        memcpy(e[n].iid, r + 36, 32), e[n].stage = r[0], e[n].prio = 0, n++;
    }
    for (size_t i = 0; e && i < np; i++) {
        const uint8_t *r = pb + i * PRP_REC;
        if (!set_add(&seen, hash8(r + 4))) continue;
        memcpy(e[n].iid, r + 4, 32), e[n].stage = r[0], e[n].prio = (uint8_t)(1 + r[1]), n++;
    }
    free(seen.v), free(ab), free(pb);
    rt_log("gfx_shader: warm list: %zu variants (%zu met in play, %zu prepared)", n, na, np);
    *out = e;
    return n;
}
