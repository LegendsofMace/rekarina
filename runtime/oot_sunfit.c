// The sun's shadow (OoT 1.1.1, main build e0f3ccfa): the host halves of the patch set sunfit (recomp/patches-oot-v111.txt
// names the sites) behind the Screen tab's Shadow resolution row, and a probe of the cascades for tests.
//
// The game draws the shadows of its foliage (tree crowns, bushes, grass cards) into three sun cascades, one D16 array
// of three layers, 1600 texels a side at the quality level it runs; buildings, terrain and trunks come from a static
// map made at the load, characters and moving objects from square maps of their own. A screen-space mask (RGBA8 at the
// scene's size) gathers all of them before the lighting reads it. The cascades are fitted to the view every frame
// (main+0x713120, once per cascade): a light basis whose sideways axes follow the camera's direction (main+0x713620),
// then the tightest box around the cascade's slice of the view in that basis (main+0x713be0). Cascade 0 (the slice to
// about 10 m) is orthographic; cascades 1 and 2 (to about 32 and 160 m) carry a perspective warp along the view. So
// while the camera turns or the hero walks every cascade's texels slide and turn under the scene, a world point moves
// by one to two texels a frame (docs/oot-notes.md, "foliage shadows"), and every leaf's shadow lands on other texels
// each frame: the shimmer of foliage shadows in motion. The console's own temporal upscaler hides most of it.
//
// The objects: the scene [main+0x4e3e258], its renderer (+0x1e8), the sun's shadow object (+0xb30, its map's size at
// +0xe0), its state (+8), the sun's view (+0xd60), the cascades from [view+0x390] on, 0x628 bytes apart: the slice's near
// and far (+0x144, +0x154), the basis (+0x158, three rows of four: two sideways axes and the sun's direction, each with
// its origin), the warp after it (+0x188), the camera's view (+0x2e8, three rows of four) and projection (+0x318), the
// light's projection (+0x268, with the warp in cascades 1 and 2) and its whole world-to-texture matrix (+0x2a8). Where
// the fit is and what it does was worked out by the Longshot project (host/oot_shadow_fit.c, nx2/oot_shadow.py,
// GPL-3.0): read for what the game does, nothing of its code is here.
//
// Shadow resolution (REKARINA_SUN_SHADOW, read again whenever a setting changes, so a change applies at the next frame):
// the cascades' map is made at least that large through the game's own size (w23 at main+0x4729f0), so its render
// target, the shaders' texel size, the filter and the culling follow. game: the game's 1600; 2200 and 3072, the largest
// sizes of the game's two upper quality levels; auto (the default): by the card's own video memory, the game's below
// 7 GiB (cards of 4 and 6 GB) and on an integrated GPU, 2200 below 11 GiB (8 and 10 GB), 3072 from there (12 GB and up).
// Measured on an RTX 5070 at the village and the forest (docs/oot-notes.md): the larger maps cost no frame rate there
// and lower the shadow mask's flicker standing, turning and walking. A test may ask for any size from 1600 to 4096.
//
// At 3072 and more cascade 0 also keeps a basis fixed in the world and a square box of one size on whole texels, so a
// point in the world stays on its texel while the camera turns and the hero walks:
//  - the basis: the sun's direction and its origin stay the game's (so the depth range is the game's); the two
//    sideways axes start level (the world's up crossed with the sun) and from then on turn only as the sun turns, by
//    the smallest rotation that takes last fit's sun direction to this one (axes rebuilt from the world's up each fit
//    would spin about the sun as its bearing changes); a turn of more than a degree between fits starts them level
//    again. They measure from an anchor near the slice's middle that follows the view by whole texels along the two
//    axes (and freely along the sun), so the anchor's moves move no texel;
//  - the box: a square holding the slice's bounding sphere (which holds the slice however the camera turns) and the
//    game's own box, in half-metre steps; it grows at once and shrinks only after 90 fits in a row that could do with a
//    fifth less; its centre sits on whole texels.
// The square holds the slice in every direction, so it is larger than the game's box: below 3072 the nearest shadows
// standing still would be coarser than the game's own fit (at 1600 a 30.1 texels a metre square at the field's
// drawbridge against the game's 42.7), so there the game's fit stays, as Longshot decided too.
// REKARINA_SUN_STEADY (a test switch): 0 the game's fit at every size, 1 the steady cascade 0 at every size.
//
// With the steady cascade 0, the cascades' splits move out (sun_splits, before the fit of all cascades reads them):
// cascade 0 ends at 15 m instead of the game's 10.8 in the field (12 m on a 32:9 picture, between them along its
// shape) and cascade 1 at 45 m instead of 33.3. Cascades 1 and 2 bend with the view and are refitted every frame, so a
// shadow in them changes shape as the camera turns (two players' reports from the field, RX 9070 XT and RX 7600 XT,
// 2026-11-30 and 12-03): more of the near ground is now in the steady cascade, and cascade 2's slice is shorter, so its
// texels are finer in the middle distance. The longer slice costs cascade 0 about a quarter of its texels a metre,
// which at 3072 still leaves it as sharp as the game's own fit at 1600 (about 42 texels a metre at the field's
// drawbridge), so the move comes with the steady fit only. Where the splits sit
// and that the far cascades flickered less with them is from the Longshot project (game/mods/shadows, splits.rs,
// GPL-3.0; read for behaviour). REKARINA_SUN_SPLITS (a test switch): 0 the game's splits, <c0>,<c1> those ends in
// metres (with the steady fit or not).
//
// REKARINA_SUNFIT_DUMP=<file>[:<cascades>] (a test switch, oot_sunfit_probe): a record per pad read: "SFIT", the frame
// (u64), the view (u64), the map's size (u32), the cascade count dumped (u32), then each cascade's 0x628 bytes from
// [view+0x390] on (default 4).
#ifdef GAME_OOT
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "nvn_api.h"
#include "platform/platform.h"

#if __has_include("patches.h")
#include "layout.h"
#include "patches.h"
#endif

#define SCENE_SLOT 0x4e3e258u
#define SCENE_CLASS 0x4b895b0u
#define RENDERER_AT 0x1e8u
#define RENDERER_CLASS 0x4b8bc00u
#define SUN_AT 0xb30u
#define SUN_CLASS 0x4b8a0a8u
#define SUN_SIZE 0xe0u
#define SUN_STATE 8u
#define STATE_VIEW 0xd60u
#define VIEW_CASCADES 0x390u
#define CASCADE_BYTES 0x628u
#define C_NEAR 0x144u
#define C_FAR 0x154u
#define C_BASIS 0x158u
#define C_WARP 0x188u
#define C_VIEW 0x2e8u
#define C_PROJ 0x318u
#define VIEW_COUNT 0x250u      // the cascades asked for (the fit takes at least 1 and at most VIEW_HELD)
#define VIEW_HELD 0x388u       // the cascades the view has
#define VIEW_SPLITS 0x330u     // -> floats: the near plane, the splits, the far plane
#define VIEW_OVERLAPS 0x378u   // -> floats: each cascade's overlap with the next
#define SPLIT_MAX 4

#define GAME_SIZE 1600u     // the game's map at the quality level it runs
#define STEADY_FROM 3072u   // the steady cascade 0 from this size on (unless REKARINA_SUN_STEADY says otherwise)

static uint64_t g64(uint64_t a) {
    uint64_t v = 0;
    return a >= 0x10000 && a < RT_ADDRESS_LIMIT && !(a & 7) && plat_mem_read(a, &v, 8) ? v : 0;
}

static uint64_t linked(uint64_t at, uint64_t vtable) {
    uint64_t o = g64(at);
    return o && g64(o) == vtable ? o : 0;
}

// The sun's shadow object, or 0.
static uint64_t sun_object(uint64_t base) {
    uint64_t scene = linked(base + SCENE_SLOT, base + SCENE_CLASS);
    uint64_t renderer = scene ? linked(scene + RENDERER_AT, base + RENDERER_CLASS) : 0;
    return renderer ? linked(renderer + SUN_AT, base + SUN_CLASS) : 0;
}

// The sun's view and its map's size, or 0.
static uint64_t sun_view(uint64_t base, uint32_t *size) {
    uint64_t sun = sun_object(base);
    uint64_t state = sun ? g64(sun + SUN_STATE) : 0;
    uint64_t view = state ? g64(state + STATE_VIEW) : 0;
    if (!view || !plat_mem_read(sun + SUN_SIZE, size, 4)) return 0;
    return view;
}

// DEBUG-SUNFIT: REKARINA_SUNFIT_DUMP (above), called at each pad read (oot_warp.c oot_warp_tick).
void oot_sunfit_probe(uint64_t base) {
    static int state;   // 0 not read, 1 on, -1 off
    static FILE *f;
    static uint32_t n = 4;
    if (state < 0) return;
    if (!state) {
        const char *e = cfg_env("REKARINA_SUNFIT_DUMP");
        state = -1;
        if (!e || !*e) return;
        char path[512];
        snprintf(path, sizeof path, "%s", e);
        char *colon = strrchr(path, ':');
        if (colon && colon > path + 1 && colon[1] >= '0' && colon[1] <= '9') n = (uint32_t)atoi(colon + 1), *colon = 0;
        if (n < 1 || n > 8) n = 4;
        if (!(f = fopen(path, "wb"))) return;
        state = 1;
        rt_log("sunfit: the sun's view and %u cascades go to %s at each pad read", n, path);
    }
    uint32_t size = 0;
    uint64_t view = sun_view(base, &size), c0 = view ? g64(view + VIEW_CASCADES) : 0;
    if (!c0) return;
    static uint8_t buf[8 * CASCADE_BYTES];
    if (!plat_mem_read(c0, buf, n * CASCADE_BYTES)) return;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    fwrite("SFIT", 1, 4, f), fwrite(&frame, 8, 1, f), fwrite(&view, 8, 1, f), fwrite(&size, 4, 1, f), fwrite(&n, 4, 1, f);
    fwrite(buf, 1, n * CASCADE_BYTES, f);
    fflush(f);
}

#if defined(RT_PATCH_PAGE)
#define HOST_SUN_SIZE (RT_PATCH_PAGE + 0xd80)
#define HOST_SUN_BASIS (RT_PATCH_PAGE + 0xd90)
#define HOST_SUN_BOX (RT_PATCH_PAGE + 0xda0)
#define HOST_SUN_SPLITS (RT_PATCH_PAGE + 0xce0)

// ---- Shadow resolution: the size the row asks for (0: the game's), read again when the settings' version moves.
double vk_mem_card_gib(void);   // vk_memory.c: the card's own video memory, 0 on an integrated GPU, -1 before the device

static PlatMutex want_lock = PLAT_MUTEX_INIT;
static unsigned want_seen = ~0u;   // cfg_version() at the last read
static uint32_t want_size;         // texels a side, 0 the game's (atomic)
static int steady_mode = -2;       // REKARINA_SUN_STEADY: -1 unset (from STEADY_FROM on), 0 never, 1 at every size

// auto: the size for the card's own memory (0 the game's); -1 while the device is not there yet.
static int auto_size(double *gib) {
    *gib = vk_mem_card_gib();
    if (*gib < 0) return -1;
    return *gib >= 11.0 ? 3072 : *gib >= 7.0 ? 2200 : 0;
}

static uint32_t sun_wanted(void) {
    unsigned v = cfg_version();
    if (v == __atomic_load_n(&want_seen, __ATOMIC_ACQUIRE)) return __atomic_load_n(&want_size, __ATOMIC_RELAXED);
    plat_mutex_lock(&want_lock);
    if (steady_mode == -2) {
        const char *s = cfg_env("REKARINA_SUN_STEADY");
        steady_mode = s && *s ? strcmp(s, "0") != 0 : -1;
    }
    const char *e = cfg_value("REKARINA_SUN_SHADOW");
    int n = 0, settled = 1;
    double gib = -1;
    char why[96] = "";
    if (!strcmp(e, "auto")) {
        n = auto_size(&gib);
        if (n < 0) n = 0, settled = 0;   // no device yet: the game's until it is there
        else snprintf(why, sizeof why, " (automatic: %.1f GiB of video memory%s)", gib, gib == 0 ? ", or an integrated GPU" : "");
    } else if (strcmp(e, "game")) {
        n = atoi(e);
        if (n < (int)GAME_SIZE || n > 4096) {
            rt_log("sunfit: REKARINA_SUN_SHADOW=%s is not auto, game or a size from 1600 to 4096: the game's", e);
            n = 0;
        }
        n = (n + 7) & ~7;
    }
    uint32_t was = __atomic_load_n(&want_size, __ATOMIC_RELAXED);
    __atomic_store_n(&want_size, (uint32_t)n, __ATOMIC_RELAXED);
    if (settled) __atomic_store_n(&want_seen, v, __ATOMIC_RELEASE);
    static int logged;
    if (settled && ((uint32_t)n != was || !logged)) {
        logged = 1;
        uint32_t eff = n ? (uint32_t)n : GAME_SIZE;
        int steady = steady_mode == 1 || (steady_mode < 0 && eff >= STEADY_FROM);
        rt_log("sunfit: the sun's cascades at %u texels a side%s%s, cascade 0 %s%s", eff, n ? "" : " (the game's)", why,
               steady ? "kept steady" : "fitted by the game", steady_mode >= 0 ? " (REKARINA_SUN_STEADY)" : "");
    }
    plat_mutex_unlock(&want_lock);
    return (uint32_t)n;
}

// The map's size the row puts in effect, for the menu's note: 0 while unknown (before the device).
uint32_t oot_sun_shadow_size(void) {
    uint32_t n = sun_wanted();
    return __atomic_load_n(&want_seen, __ATOMIC_ACQUIRE) == ~0u ? 0 : n ? n : GAME_SIZE;
}

static float rdf(uint64_t a) {
    float v = 0;
    return plat_mem_read(a, &v, 4) ? v : NAN;
}
static void wrf(uint64_t a, float v) { memcpy((void *)(uintptr_t)a, &v, 4); }
static float vget(const Cpu *c, int n) { float f; uint32_t b = (uint32_t)c->v[n]; memcpy(&f, &b, 4); return f; }
static void vset(Cpu *c, int n, float f) { uint32_t b; memcpy(&b, &f, 4); c->v[n] = b; }   // a scalar write clears the rest

// After the game rounded this frame's cascade size into w23 (x19 the shadow object): at least the size asked for,
// for the sun's object only. The size is raised, never lowered, and nothing is written to the game's memory: the
// game's own size comes back at the next frame when the row goes back to it.
static void sun_size(Cpu *c) {
    uint32_t want = sun_wanted();
    if (!want || (uint32_t)c->x[23] >= want) return;
    const RtLoaded *m = ldr_module(0);
    if (!m || g64(c->x[19]) != m->base + SUN_CLASS) return;
    c->x[23] = want;
}

// ---- cascade 0, steady. The state is kept between fits under fit_lock: the game fits cascade 0 on whichever worker
// thread, one fit after another as far as seen, but nothing promises it.
static PlatMutex fit_lock = PLAT_MUTEX_INIT;
static struct {
    int have;              // axes, sun and anchor hold a fit
    double x[3], y[3];     // the sideways axes (rows 0 and 1)
    double sun[3];         // row 2 at the last fit
    double anchor[3];      // the point the rows measure from (world, metres)
    double half;           // the box's half side kept (light units, metres); 0 before the first box
    int under;             // fits in a row that could do with a box a fifth smaller
    float rows[2][4];      // rows 0 and 1 as the basis hook last wrote them
    int wrote;
    uint32_t size;         // the map's size at the last fit
    uint64_t fits, boxes;  // for the log
} F;

static double dot3(const double *a, const double *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// The cascade's map size when it is the sun's cascade 0 on the orthographic path and the steady fit is on at that
// size, else 0.
static uint32_t cascade0(uint64_t cascade) {
    const RtLoaded *m = ldr_module(0);
    if (!m || !cascade) return 0;
    uint64_t sun = sun_object(m->base);
    uint64_t state = sun ? g64(sun + SUN_STATE) : 0, view = state ? g64(state + STATE_VIEW) : 0;
    if (!view || g64(view + VIEW_CASCADES) != cascade) return 0;
    uint32_t size = 0;
    if (!plat_mem_read(sun + SUN_SIZE, &size, 4) || size < 64 || size > 16384) return 0;
    sun_wanted();   // steady_mode read
    if (!(steady_mode == 1 || (steady_mode < 0 && size >= STEADY_FROM))) return 0;
    static const float plain[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1};
    float w[16];
    if (!plat_mem_read(cascade + C_WARP, w, sizeof w)) return 0;
    for (int i = 0; i < 16; i++)
        if (w[i] != plain[i]) return 0;
    return size;
}

// The slice's bounding sphere radius, from its near and far and the camera's projection (p00, p11 of +0x318): the
// smallest sphere around the frustum between near n and far f has its centre on the view axis at
// m = (n + f)(1 + k) / 2, k = 1 / p00^2 + 1 / p11^2 (equal distance to the near and the far corners), or at f when m
// lies beyond it. 0 when the values do not make a slice.
static double slice_radius(uint64_t cascade) {
    double n = rdf(cascade + C_NEAR), f = rdf(cascade + C_FAR), p00 = rdf(cascade + C_PROJ), p11 = rdf(cascade + C_PROJ + 20);
    if (!(f > n && n >= 0 && f < 1e4 && p00 > 1e-3 && p11 > 1e-3)) return 0;
    double k = 1 / (p00 * p00) + 1 / (p11 * p11), m = 0.5 * (n + f) * (1 + k);
    return m >= f ? f * sqrt(k) : sqrt((f - m) * (f - m) + f * f * k);
}

static void steady_basis(uint64_t cascade, uint32_t size) {
    double z[3] = {rdf(cascade + C_BASIS + 32), rdf(cascade + C_BASIS + 36), rdf(cascade + C_BASIS + 40)};
    double zl = sqrt(dot3(z, z));
    if (!(fabs(zl - 1) < 1e-3)) return;
    for (int j = 0; j < 3; j++) z[j] /= zl;
    // the slice's middle along the view, in the world: the eye and its forward (-Z) from the camera's view rows
    double v[12];
    for (int i = 0; i < 12; i++) v[i] = rdf(cascade + C_VIEW + 4u * (unsigned)i);
    double n = rdf(cascade + C_NEAR), f = rdf(cascade + C_FAR), mid[3];
    if (!(f > n && n >= 0 && f < 1e4)) return;
    for (int j = 0; j < 3; j++) {
        double eye = -(v[j] * v[3] + v[4 + j] * v[7] + v[8 + j] * v[11]);
        mid[j] = eye - v[8 + j] * 0.5 * (n + f);
        if (!(fabs(mid[j]) < 1e6)) return;
    }
    double x[3];
    double turn = F.have ? dot3(F.sun, z) : -1;
    int fresh = !F.have || !(turn > 0.99985) || size != F.size;   // cos 1 degree; a new size starts afresh
    if (fresh) {
        double h = z[0] * z[0] + z[2] * z[2];   // the world's up (0, 1, 0) crossed with the sun: (z.z, 0, -z.x)
        if (!(h > 1e-4)) { F.have = 0, F.wrote = 0; return; }   // the sun overhead: the game's basis
        x[0] = z[2] / sqrt(h), x[1] = 0, x[2] = -z[0] / sqrt(h);
        F.half = 0, F.under = 0;
    } else {   // last fit's axis turned with the sun: about k = sun_was x sun by the angle between them (Rodrigues)
        double k[3] = {F.sun[1] * z[2] - F.sun[2] * z[1], F.sun[2] * z[0] - F.sun[0] * z[2], F.sun[0] * z[1] - F.sun[1] * z[0]};
        double s = sqrt(dot3(k, k));
        memcpy(x, F.x, sizeof x);
        if (s > 1e-12) {
            for (int j = 0; j < 3; j++) k[j] /= s;
            double kx[3] = {k[1] * x[2] - k[2] * x[1], k[2] * x[0] - k[0] * x[2], k[0] * x[1] - k[1] * x[0]}, kd = dot3(k, x);
            for (int j = 0; j < 3; j++) x[j] = x[j] * turn + kx[j] * s + k[j] * kd * (1 - turn);
        }
        double xz = dot3(x, z);
        for (int j = 0; j < 3; j++) x[j] -= xz * z[j];
        double xl = sqrt(dot3(x, x));
        if (!(xl > 0.5)) { F.have = 0, F.wrote = 0; return; }
        for (int j = 0; j < 3; j++) x[j] /= xl;
    }
    double y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};   // x, y, z right-handed
    if (fresh || F.half <= 0) {
        memcpy(F.anchor, mid, sizeof mid);
    } else {   // whole texels along x and y, all the way along the sun
        double d[3] = {mid[0] - F.anchor[0], mid[1] - F.anchor[1], mid[2] - F.anchor[2]}, texel = 2 * F.half / size;
        double sx = floor(dot3(x, d) / texel + 0.5) * texel, sy = floor(dot3(y, d) / texel + 0.5) * texel, sz = dot3(z, d);
        for (int j = 0; j < 3; j++) F.anchor[j] += sx * x[j] + sy * y[j] + sz * z[j];
    }
    memcpy(F.x, x, sizeof x), memcpy(F.y, y, sizeof y), memcpy(F.sun, z, sizeof z);
    F.have = 1, F.size = size;
    const double *axis[2] = {x, y};
    for (int r = 0; r < 2; r++) {
        for (int j = 0; j < 3; j++) F.rows[r][j] = (float)axis[r][j];
        F.rows[r][3] = (float)-dot3(axis[r], F.anchor);
        for (int j = 0; j < 4; j++) wrf(cascade + C_BASIS + 16u * (unsigned)r + 4u * (unsigned)j, F.rows[r][j]);
    }
    F.wrote = 1, F.fits++;
}

// After the light basis of a cascade (x19 the cascade).
static void sun_basis(Cpu *c) {
    uint32_t size = cascade0(c->x[19]);
    if (!size) return;
    plat_mutex_lock(&fit_lock);
    steady_basis(c->x[19], size);
    plat_mutex_unlock(&fit_lock);
}

// In the box fit, the bounds in s5 / s4 (x) and s2 / s3 (y), the cascade in x20: the steady square when the cascade's
// rows 0 and 1 are the ones sun_basis wrote.
static void sun_box(Cpu *c) {
    uint64_t cascade = c->x[20];
    uint32_t size = cascade0(cascade);
    if (!size) return;
    plat_mutex_lock(&fit_lock);
    float rows[8];
    int ours = F.wrote && F.size == size && plat_mem_read(cascade + C_BASIS, rows, sizeof rows) &&
               !memcmp(rows, F.rows[0], 16) && !memcmp(rows + 4, F.rows[1], 16);
    double x0 = vget(c, 5), x1 = vget(c, 4), y0 = vget(c, 2), y1 = vget(c, 3), r = ours ? slice_radius(cascade) : 0;
    if (ours && r > 0 && x1 >= x0 && y1 >= y0) {
        double need = r;
        if ((x1 - x0) * 0.5 > need) need = (x1 - x0) * 0.5;
        if ((y1 - y0) * 0.5 > need) need = (y1 - y0) * 0.5;
        double q = ceil(need * 1.01 / 0.5) * 0.5;
        if (q > 0 && q < 1e4) {
            if (q > F.half) {
                F.half = q, F.under = 0;
                rt_log("sunfit: cascade 0 is %.1f m a side (%u texels)", 2 * F.half, size);
            } else if (q <= F.half * 0.8) {
                if (++F.under >= 90) {
                    F.half = q, F.under = 0;
                    rt_log("sunfit: cascade 0 is %.1f m a side (%u texels)", 2 * F.half, size);
                }
            } else {
                F.under = 0;
            }
            double texel = 2 * F.half / size;
            double cx = floor(0.5 * (x0 + x1) / texel + 0.5) * texel, cy = floor(0.5 * (y0 + y1) / texel + 0.5) * texel;
            vset(c, 5, (float)(cx - F.half)), vset(c, 4, (float)(cx + F.half));
            vset(c, 2, (float)(cy - F.half)), vset(c, 3, (float)(cy + F.half));
            F.boxes++;
        }
    }
    plat_mutex_unlock(&fit_lock);
}

// ---- the splits (header): where cascades 0 and 1 end, the game's own values kept apart from the ones written here, as
// the game may copy them in every frame or once at the area's load. Under fit_lock.
static struct {
    int mode;                        // -2 unread; -1 with the steady fit; 0 never; 1 always (REKARINA_SUN_SPLITS)
    double end[2];                   // REKARINA_SUN_SPLITS's ends (mode 1)
    float game[SPLIT_MAX + 1];       // the game's values last seen
    float put[SPLIT_MAX + 1];        // the values written here
    unsigned put_mask;               // which of put hold a value written
    uint64_t array;                  // the array written to
    int refused;                     // the moved splits did not make ordered slices here (logged once an area)
    double said[2];                  // the ends last logged
} SP = {.mode = -2};

// Where cascades 0 and 1 should end, in metres; 0 for the game's.
static void split_ends(uint32_t size, double end[2]) {
    end[0] = end[1] = 0;
    if (SP.mode == -2) {
        const char *e = cfg_env("REKARINA_SUN_SPLITS");
        SP.mode = -1;
        if (e && *e) {
            double a = 0, b = 0;
            if (!strcmp(e, "0")) SP.mode = 0;
            else if (sscanf(e, "%lf,%lf", &a, &b) == 2 && a >= 1 && b > a && b <= 1000) SP.mode = 1, SP.end[0] = a, SP.end[1] = b;
            else rt_log("sunfit: REKARINA_SUN_SPLITS=%s is not 0 or <cascade 0's end>,<cascade 1's end> in metres: the default", e);
        }
    }
    if (SP.mode == 0) return;
    if (SP.mode == 1) {
        end[0] = SP.end[0], end[1] = SP.end[1];
        return;
    }
    if (!(steady_mode == 1 || (steady_mode < 0 && size >= STEADY_FROM))) return;
    unsigned w = 0, h = 0;
    wide_picture(&w, &h);
    double a = w && h ? (double)w / h : 16.0 / 9.0, lo = 16.0 / 9.0, hi = 32.0 / 9.0;
    double t = a <= lo ? 0 : a >= hi ? 1 : (a - lo) / (hi - lo);
    end[0] = 15.0 - 3.0 * t;   // a wider picture's slice is wider too: a shorter one keeps cascade 0's texels
    end[1] = 45.0;
}

// At the fit of all cascades, before it reads the splits (x19 the view): the sun's view only.
static void sun_splits(Cpu *c) {
    const RtLoaded *m = ldr_module(0);
    uint32_t size = 0;
    uint64_t view = m ? sun_view(m->base, &size) : 0;
    if (!view || view != c->x[19]) return;
    sun_wanted();   // steady_mode read
    int32_t asked = 0, held = 0;
    if (!plat_mem_read(view + VIEW_COUNT, &asked, 4) || !plat_mem_read(view + VIEW_HELD, &held, 4)) return;
    int n = asked < 1 ? 1 : asked;
    if (n > held) n = held;
    uint64_t sa = g64(view + VIEW_SPLITS), oa = g64(view + VIEW_OVERLAPS);
    if (n < 2 || n > SPLIT_MAX || !sa || !oa) return;
    float s[SPLIT_MAX + 1], o[SPLIT_MAX];
    if (!plat_mem_read(sa, s, 4u * (unsigned)(n + 1)) || !plat_mem_read(oa, o, 4u * (unsigned)n)) return;
    plat_mutex_lock(&fit_lock);
    if (sa != SP.array) SP.array = sa, SP.put_mask = 0, SP.refused = 0;
    for (int k = 0; k <= n; k++)
        if (!(SP.put_mask >> k & 1) || s[k] != SP.put[k]) SP.game[k] = s[k], SP.put_mask &= ~(1u << k);   // the game's, new
    double end[2];
    split_ends(size, end);
    float want[SPLIT_MAX + 1];
    memcpy(want, SP.game, sizeof want);
    for (int j = 0; j < 2; j++)   // cascade j runs to split j+1 plus its overlap
        if (j + 1 < n && end[j] > 0) want[j + 1] = (float)(end[j] - o[j]);
    // each slice: cascade 0 from the near plane, cascade k from split k less its overlap, to split k+1 plus its overlap
    // (the last to the far plane); each must be longer and lie further than the one before, overlapping it
    int ok = 1;
    double plo = 0, phi = 0;
    for (int k = 0; k < n && ok; k++) {
        double lo = k ? want[k] - o[k] : want[0], hi = k == n - 1 ? want[n] : want[k + 1] + o[k];
        if (!(lo < hi) || (k && !(lo > plo && hi > phi && lo < phi + 1e-3))) ok = 0;
        plo = lo, phi = hi;
    }
    if (!ok) {
        if (!SP.refused++)
            rt_log("sunfit: the moved cascade splits would leave a slice empty or out of order here (far plane %.1f m, "
                   "overlap %.2f m): the game's", SP.game[n], o[0]);
        memcpy(want, SP.game, sizeof want);
    }
    for (int k = 1; k < n; k++) {
        if (want[k] == s[k]) continue;
        wrf(sa + 4u * (unsigned)k, want[k]);
        if (want[k] != SP.game[k]) SP.put[k] = want[k], SP.put_mask |= 1u << k;
        else SP.put_mask &= ~(1u << k);
    }
    if (ok && (end[0] != SP.said[0] || end[1] != SP.said[1])) {
        SP.said[0] = end[0], SP.said[1] = end[1];
        if (end[0] > 0 || end[1] > 0)
            rt_log("sunfit: cascade 0 ends at %.2f m, cascade 1 at %.2f m (the game's %.2f and %.2f here)%s",
                   end[0] > 0 ? end[0] : SP.game[1] + o[0], end[1] > 0 ? end[1] : SP.game[2] + o[1], SP.game[1] + o[0],
                   SP.game[2] + o[1], SP.mode == 1 ? " (REKARINA_SUN_SPLITS)" : "");
        else
            rt_log("sunfit: the cascades' splits are the game's");
    }
    plat_mutex_unlock(&fit_lock);
}

__attribute__((constructor)) static void oot_sunfit_register(void) {
    rt_register_host(HOST_SUN_SIZE, sun_size);
    rt_register_host(HOST_SUN_BASIS, sun_basis);
    rt_register_host(HOST_SUN_BOX, sun_box);
    rt_register_host(HOST_SUN_SPLITS, sun_splits);
}
#else
uint32_t oot_sun_shadow_size(void) { return 0; }   // the generated C of another game version: no sunfit set
#endif
#endif
