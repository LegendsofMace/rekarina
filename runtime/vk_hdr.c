// HDR output (REKARINA_HDR=1): an HDR10 swapchain (Rec. 2020 primaries, PQ) and a game picture with highlights above the
// SDR white. Settings: REKARINA_HDR (read at start), REKARINA_HDR_PEAK_NITS (the display's peak), REKARINA_HDR_GAME_NITS (the
// picture's white, "paper white") and REKARINA_HDR_UI_NITS (the HUD's and this menu's white), the three read when the
// settings change. With REKARINA_HDR=0 nothing here runs and the present is what it was.
//
// The game's picture (docs/architecture.md, "HDR"). The game tonemaps its scene into an r11g11b10f target, upscales it
// and draws the HUD into a second one (float, nothing in these passes clamps), and one last draw copies that into the
// 8-bit sRGB window texture it presents. So:
// 1. vk_hdr_shader_swap: the tonemap's fragment shader becomes shaders/hdr_tonemap.frag, which keeps values above 1
//    (relative to the HUD's white) and rolls off at the peak. It is recognised by its constants and resources, not by
//    a hash, so another game version or translator still finds it; its SPIR-V is replaced in memory only. The game's
//    FSR 1 upscale after it would clamp the picture to 1 again; fsr_unclamp drops that clamp in its SPIR-V.
// 2. vk_hdr_draw / vk_hdr_present_source: a draw into a presented window texture that samples one float texture of
//    its size is that copy; the present then reads the float texture instead of the window texture. Any other last
//    draw into it leaves the window texture, decoded from sRGB: menus and movies stay SDR at the HUD's white.
//    The present is queued before the next frame's work (vk_backend.c), so the float target is read before the game
//    draws into it again.
// 3. vk_hdr_encode: on the present, the crop rectangle goes to PQ code values in an RGBA16F image (shaders/hdr_encode.comp)
//    that FSR 1 or the blit scale into the swapchain; the colour profile (vk_color.c) is graded there, before the
//    encode. vk_hdr_ui_*: the in-game menu draws into an RGBA8 image and shaders/hdr_ui.frag blends it onto the
//    swapchain at the HUD's white.
// The tonemap's approach is RenoDX's TotK mod by souperman9 and Musa on ShortFuse's RenoDX (github.com/clshortfuse/renodx,
// src/games/totk, MIT); the code is ours.
//
// OoT (docs/architecture.md, "HDR"): its tonemap is ACES, which the swap in 1. does not match, and told SDR its curve
// clamps the scene to 0..1. So it is told the display is HDR10 (vk_hdr_game) and renders its own HDR picture;
// 2. and 3. then work as above, and 1b. swaps its scene mapping shaders for ours, which keep the game's mapping and add
// RenoDX's PsychoV (ShortFuse's, MIT; shaders/hdr_scene.glsl), picked by REKARINA_HDR_TONEMAP.
#include "vk.h"

#include <math.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "hdr_encode_spv.h"
#include "hdr_fullscreen_spv.h"
#include "hdr_scene_hdr_spv.h"
#include "hdr_scene_hdrle_spv.h"
#include "hdr_scene_hdrspot_spv.h"
#include "hdr_scene_sdr_spv.h"
#include "hdr_scene_sdrle_spv.h"
#include "hdr_tonemap_spv.h"
#include "hdr_ui_spv.h"
#include "host.h"
#include "nvn_api.h"
#include "vk_exec.h"
#include "vk_fg.h"
#include "platform/platform.h"

#define SLOTS 8

// ---- settings

#ifdef GAME_OOT
static int g_disabled;

int vk_hdr_wanted(void) {
    static _Thread_local unsigned seen = ~0u;
    static _Thread_local int wanted;
    if (g_disabled) return 0;
    unsigned v = cfg_version();
    if (seen != v) {
        wanted = cfg_bool("REKARINA_HDR");
        seen = v;
    }
    return wanted;
}

int vk_hdr_psychov(void) {
    static _Thread_local unsigned seen = ~0u;
    static _Thread_local int pv;
    unsigned v = cfg_version();
    if (seen != v) {
        const char *tm = cfg_value("REKARINA_HDR_TONEMAP");
        pv = !strcmp(tm, "psychov") || !strcmp(tm, "psychov35");
        seen = v;
    }
    return pv;
}

int vk_hdr_sdr_psychov(void) {
    static _Thread_local unsigned seen = ~0u;
    static _Thread_local int pv;
    unsigned v = cfg_version();
    if (seen != v) {
        const char *tm = cfg_value("REKARINA_SDR_TONEMAP");
        pv = !strcmp(tm, "psychov") || !strcmp(tm, "psychov35");
        seen = v;
    }
    return pv;
}

int vk_hdr_adaptation_supported(void) {
    const VkCtx *ctx = vk_ctx();
    return ctx && ctx->has_fragment_stores;
}

void vk_hdr_off(void) { g_disabled = 1; }
#else
static int g_wanted = -1;

int vk_hdr_wanted(void) {
    if (g_wanted < 0) g_wanted = cfg_bool("REKARINA_HDR");
    return g_wanted;
}

int vk_hdr_psychov(void) { return 0; }
int vk_hdr_sdr_psychov(void) { return 0; }
int vk_hdr_adaptation_supported(void) { return 0; }
void vk_hdr_off(void) { g_wanted = 0; }
#endif

// The game's own HDR (OoT). Live on OoT: ns2_host.c pushes OE_MSG_OPERATION_MODE_CHANGED when HDR or the signed
// compositor patch changes so the game re-queries vi_hdr_status and switches between SDR and HDR10 without restarting.
static volatile int32_t g_game_logged = -1;

static int hdr_game_test(void) {
    static int on = -1;
    if (on < 0) {
        const char *t = cfg_env("REKARINA_HDR_GAME_TEST");
        on = t && *t && strcmp(t, "0") != 0;
    }
    return on;
}

int vk_hdr_game(void) {
    int test = hdr_game_test(), surf = gfx_surface_hdr10(), disp = surf < 0 ? gfx_display_hdr() : -1;
    int on = test || (vk_hdr_wanted() && surf != 0 && disp != 0);
    if (plat_xchg32(&g_game_logged, on) != on)
        rt_log("hdr: the game is told the display is %s (hdr %d, surface HDR10 %d, Windows HDR %d, test %d; peak %d, "
               "white %d nits)", on ? "HDR10" : "SDR", vk_hdr_wanted(), surf, disp, test, vk_hdr_game_nits(0),
               vk_hdr_game_nits(1));
    return on;
}

int vk_hdr_game_nits(int white) {
    double v = cfg_double(white ? "REKARINA_HDR_GAME_NITS" : "REKARINA_HDR_PEAK_NITS");
    double lo = white ? 48.0 : 80.0, hi = white ? 500.0 : 10000.0;
    return v < lo ? (int)lo : v > hi ? (int)hi : (int)(v + 0.5);
}

static float clampf(float v, float lo, float hi) { return fminf(fmaxf(v, lo), hi); }

static float eotf_code(const char *setting) {
    return !strcmp(setting, "off") || !strcmp(setting, "0") ? 0.0f : !strcmp(setting, "2.4") ? 2.0f : 1.0f;
}

// HDR/SDR scene parameters (VK_HDR_PARAMS vec4 starting at byte VK_HDR_PARAMS_AT), refreshed on cfg_version().
typedef struct {
    float peak, game, ui;
    float gamma;
#ifdef GAME_OOT
    float ui_eotf;
    float adaptation_target, adaptation_min, adaptation_max;
#endif
    float tm[4 * VK_HDR_PARAMS];
} Nits;

static void nits_read(Nits *n) {
    memset(n, 0, sizeof *n);
    n->peak = clampf((float)cfg_double("REKARINA_HDR_PEAK_NITS"), 80.0f, 10000.0f);
    n->game = clampf((float)cfg_double("REKARINA_HDR_GAME_NITS"), 48.0f, 500.0f);
    n->ui = clampf((float)cfg_double("REKARINA_HDR_UI_NITS"), 48.0f, 500.0f);
#ifdef GAME_OOT
    n->gamma = eotf_code(cfg_value("REKARINA_HDR_GAMMA"));
    n->ui_eotf = eotf_code(cfg_value("REKARINA_HDR_UI_EOTF"));
    float mapper = vk_hdr_psychov() ? 9.0f : 0.0f;
    float *t = n->tm;
    t[0] = n->peak, t[1] = n->game, t[2] = n->ui, t[3] = mapper;
    t[4] = clampf((float)cfg_double("REKARINA_HDR_EXPOSURE"), 0.0f, 800.0f) / 100.0f;
    t[5] = clampf((float)cfg_double("REKARINA_HDR_HIGHLIGHTS"), 0.0f, 100.0f) / 50.0f;
    t[6] = clampf((float)cfg_double("REKARINA_HDR_SHADOWS"), 0.0f, 100.0f) / 50.0f;
    t[7] = clampf((float)cfg_double("REKARINA_HDR_CONTRAST"), 0.0f, 100.0f) / 50.0f;
    t[8] = clampf((float)cfg_double("REKARINA_HDR_SATURATION"), 0.0f, 100.0f) / 50.0f;
    t[14] = n->gamma;
    t[15] = clampf((float)cfg_double("REKARINA_HDR_TONE_SLOPE"), 0.0f, 100.0f) / 50.0f;
    t[16] = clampf((float)cfg_double("REKARINA_HDR_HUE"), 0.0f, 100.0f) / 100.0f;
    const char *midgray = cfg_value("REKARINA_HDR_MIDGRAY");
    int adapt_ok = vk_hdr_adaptation_supported();
    t[17] = !strcmp(midgray, "render") ? 0.0f : (adapt_ok && !strcmp(midgray, "adaptation")) ? 2.0f : 1.0f;
    t[18] = cfg_bool("REKARINA_HDR_MATCH_SLOPE") ? 1.0f : 0.0f;
    t[19] = mapper == 9.0f ? n->ui_eotf : 0.0f;
    t[20] = clampf((float)cfg_double("REKARINA_HDR_BLOOM"), 0.0f, 100.0f) / 50.0f;
    t[21] = clampf((float)cfg_double("REKARINA_HDR_LOCAL_EXPOSURE"), 0.0f, 100.0f) / 50.0f;
    n->adaptation_target = clampf((float)cfg_double("REKARINA_HDR_ADAPTATION_TARGET"), 1.0f, 100.0f) / 100.0f;
    n->adaptation_min = exp2f(clampf((float)cfg_double("REKARINA_HDR_ADAPTATION_MIN_STOPS"), -16.0f, 0.0f));
    n->adaptation_max = exp2f(clampf((float)cfg_double("REKARINA_HDR_ADAPTATION_MAX_STOPS"), 0.0f, 8.0f));
#else
    n->tm[0] = n->game / n->ui;
    n->tm[1] = n->peak > n->game ? n->peak / n->game : 1.0f;
    n->tm[2] = clampf((float)cfg_double("REKARINA_HDR_HUE"), 0.0f, 100.0f) / 100.0f;
    n->tm[3] = 0.0f;
#endif
}

static Nits nits(void) {
    static _Thread_local unsigned seen = ~0u;
    static _Thread_local Nits current;
    unsigned v = cfg_version();
    if (seen != v) {
        nits_read(&current);
        seen = v;
    }
    return current;
}

static volatile int32_t g_compositor_signed = -1;

void vk_hdr_support(float out[4 * VK_HDR_PARAMS]) {
    Nits n = nits();
    memcpy(out, n.tm, sizeof n.tm);
#ifdef GAME_OOT
    if (!vk_hdr_active()) {
        out[0] = out[1] = out[2] = 203.0f;
        out[3] = vk_hdr_sdr_psychov() ? 8.0f : -1.0f;
        out[14] = 0.0f;   // no HDR render EOTF in SDR
        out[19] = 0.0f;
        out[22] = 0.0f;   // BT.709 in SDR
    } else {
        int comp_signed = plat_cas32(&g_compositor_signed, -1, -1);
        if (comp_signed < 0) {
            static int comp_set = -2;
            if (comp_set == -2) comp_set = rt_patch_set("hdr_compositor");
            comp_signed = comp_set >= 0 && rt_patch_enabled(comp_set);
        }
        out[22] = (out[3] == 9.0f && comp_signed) ? 1.0f : 0.0f;   // wide Rec. 2020 gamut only on signed RGBA16F
    }
#endif
}

#ifdef GAME_OOT
#include "vk_hdr_adaptation.inc"
#else
VkDescriptorBufferInfo vk_hdr_meter_bind(VkExec *ex) { (void)ex; return (VkDescriptorBufferInfo){0}; }
void vk_hdr_meter_end_pass(VkExec *ex) { (void)ex; }
#endif

// ---- 1. the tonemap shader

enum { SPV_OP_NAME = 5, SPV_OP_TYPE_FLOAT = 22, SPV_OP_CONSTANT = 43, SPV_OP_DECORATE = 71, SPV_DEC_BINDING = 33,
       SPV_DEC_SET = 34 };

// The variables of the game's shader, in the order of hdr_tonemap.frag's bindings 0..4.
static const char *const tm_names[5] = {"support_buffer", "fp_t_tcb_8", "fp_t_tcb_A", "fp_c1", "fp_c3"};

static int name_is(const uint32_t *a, uint32_t len, const char *s) {   // OpName operands after the id
    size_t n = strlen(s);
    return (len - 2) * 4 >= n + 1 && !memcmp(a + 1, s, n + 1);
}

// The game's FSR 1 pass after the tonemap (some frames take it in place of the plain pass, at 1:1 as well as when it
// scales up; what picks it is not known yet) ends with clamp(colour, 0.0, 1.0) per channel, which cuts the HDR
// highlights back to the HUD's white for as long as the game takes it. Its own 0..1 clamps of the filter weights each
// feed a float bit trick (OpBitcast), so only the clamps whose result is stored to the shader's output change, to
// max(x, 0.0): one word shorter, so the words after it move down and the module shrinks. Recognised by FSR's two
// reciprocal constants (0x7ef07ebb, 0x7ef19fff) and its one texture fp_t_tcb_8. Returns the clamps changed, -1 for
// that shader with no output clamp found (a translator that stores the colour another way), 0 for any other shader.
enum { SPV_OP_EXT_INST_IMPORT = 11, SPV_OP_EXT_INST = 12, SPV_OP_VARIABLE = 59, SPV_OP_STORE = 62,
       SPV_OP_ACCESS_CHAIN = 65, SPV_SC_OUTPUT = 3, GLSL_FMAX = 40, GLSL_FCLAMP = 43 };

static int fsr_unclamp(uint32_t *w, uint64_t *words) {
    uint64_t n = *words;
    uint32_t bound = w[3], glsl = 0, float_type = 0, zero = 0, one = 0;
    int magic = 0, tex = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_EXT_INST_IMPORT && len >= 3 && name_is(a, len, "GLSL.std.450")) glsl = a[0];
        else if (op == SPV_OP_TYPE_FLOAT && len == 3 && a[1] == 32) float_type = a[0];
        else if (op == SPV_OP_CONSTANT && len == 4) {
            magic |= (a[2] == 0x7ef07ebbu) | (a[2] == 0x7ef19fffu) << 1;
            if (a[0] == float_type && float_type && a[2] == 0) zero = a[1];
            if (a[0] == float_type && float_type && a[2] == 0x3f800000u) one = a[1];
        } else if (op == SPV_OP_NAME && len >= 3 && name_is(a, len, "fp_t_tcb_8")) tex = 1;
        i += len;
    }
    if (magic != 3 || !tex) return 0;
    if (!glsl || !zero || !one || !bound) return -1;
    uint8_t *out = calloc(bound, 1);   // id -> 1: a pointer into an Output variable, 2: a value stored through one
    if (!out) return 0;
    for (uint64_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_VARIABLE && len >= 4 && a[2] == SPV_SC_OUTPUT && a[1] < bound) out[a[1]] = 1;
        else if (op == SPV_OP_ACCESS_CHAIN && len >= 4 && a[2] < bound && out[a[2]] == 1 && a[1] < bound) out[a[1]] = 1;
        else if (op == SPV_OP_STORE && len >= 3 && a[0] < bound && out[a[0]] == 1 && a[1] < bound) out[a[1]] = 2;
    }
    int changed = 0;
    uint64_t k = 5;   // the write position: never past the read position, as instructions only shrink
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;   // result type, result, set, instruction, x, min, max
        if (op == SPV_OP_EXT_INST && len == 8 && a[2] == glsl && a[3] == GLSL_FCLAMP && a[1] < bound && out[a[1]] == 2 &&
            a[5] == zero && a[6] == one) {
            uint32_t ins[7] = {7u << 16 | SPV_OP_EXT_INST, a[0], a[1], a[2], GLSL_FMAX, a[4], zero};
            memmove(w + k, ins, sizeof ins);
            k += 7, changed++;
        } else {
            memmove(w + k, w + i, len * sizeof *w);
            k += len;
        }
        i += len;
    }
    free(out);
    *words = k;
    return changed ? changed : -1;
}

// Which of want[0..n) (n <= 32) the shader holds as 32-bit float constants: bit k for want[k].
static uint32_t consts_found(const uint32_t *w, uint64_t n, const float *want, int nwant) {
    uint32_t float_type = 0, found = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_TYPE_FLOAT && len == 3 && a[1] == 32) float_type = a[0];
        else if (op == SPV_OP_CONSTANT && len == 4 && a[0] == float_type && float_type)
            for (int k = 0; k < nwant; k++) {
                float f;
                memcpy(&f, &a[2], 4);
                if (f == want[k]) found |= 1u << k;
            }
        i += len;
    }
    return found;
}

// The game's shader *spirv (malloc'd, *words long) becomes ours, which declares binding k in set 0 for the game's
// variable names[k] (k < nn <= 16): each gets the game's binding and set, so the replay binds the game's resources as it
// would for the original, whose reflection (.res.json) still describes the shader. When meter_binding is non-NULL, our
// extra binding nn (hdr_meter SSBO) is assigned max_binding + 1 in set[0] and reported in *meter_binding.
static int swap_in(uint32_t **spirv, uint64_t *words, const char *const *names, int nn, const uint32_t *spv, size_t bytes,
                   int *meter_binding) {
    const uint32_t *w = *spirv;
    uint64_t n = *words;
    uint32_t ids[16] = {0}, bind[16], set[16], max_bind = 0;
    int has_bind[16] = {0};
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_NAME && len >= 3)
            for (int k = 0; k < nn; k++)
                if (name_is(a, len, names[k])) ids[k] = a[0];
        i += len;
    }
    for (int k = 0; k < nn; k++)
        if (!ids[k]) return 0;
    for (uint64_t i = 5; i < n;) {   // the bindings and sets of those variables (and highest binding in the shader)
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_DECORATE && len == 4) {
            if (a[1] == SPV_DEC_BINDING && a[2] > max_bind) max_bind = a[2];
            for (int k = 0; k < nn; k++)
                if (a[0] == ids[k]) {
                    if (a[1] == SPV_DEC_BINDING) bind[k] = a[2], has_bind[k] |= 1;
                    else if (a[1] == SPV_DEC_SET) set[k] = a[2], has_bind[k] |= 2;
                }
        }
        i += len;
    }
    for (int k = 0; k < nn; k++)
        if (has_bind[k] != 3) return 0;
    uint64_t m = bytes / 4;
    uint32_t *out = malloc(bytes);
    if (!out) return 0;
    memcpy(out, spv, bytes);
    uint32_t bound = out[3], *ours = calloc(bound ? bound : 1, sizeof *ours);   // id -> our binding + 1
    if (!ours) {
        free(out);
        return 0;
    }
    uint32_t meter_bind = max_bind + 1;
    for (uint64_t i = 5; i < m;) {
        uint32_t op = out[i] & 0xffff, len = out[i] >> 16;
        uint32_t *a = out + i + 1;
        if (op == SPV_OP_DECORATE && len == 4 && a[1] == SPV_DEC_BINDING) {
            if (a[2] < (uint32_t)nn) {
                if (a[0] < bound) ours[a[0]] = a[2] + 1;
                a[2] = bind[a[2]];
            } else if (meter_binding && a[2] == (uint32_t)nn) {
                if (a[0] < bound) ours[a[0]] = (uint32_t)nn + 1;
                a[2] = meter_bind;
            }
        }
        i += len;
    }
    for (uint64_t i = 5; i < m;) {
        uint32_t op = out[i] & 0xffff, len = out[i] >> 16;
        uint32_t *a = out + i + 1;
        if (op == SPV_OP_DECORATE && len == 4 && a[1] == SPV_DEC_SET && a[0] < bound && ours[a[0]]) {
            uint32_t idx = ours[a[0]] - 1;
            a[2] = idx < (uint32_t)nn ? set[idx] : set[0];
        }
        i += len;
    }
    free(ours);
    free(*spirv);
    *spirv = out;
    *words = m;
    if (meter_binding) *meter_binding = (int)meter_bind;
    return 1;
}

#ifdef GAME_OOT
// ---- 1b. the game's own HDR (OoT): its scene mapping shaders
// The pass that maps the scene's light to the picture has these permutations: SDR (ACES clamped to 0..1, into an 8-bit
// sRGB target), and, when the game is told the display is HDR, the same ACES followed by the game's expansion of the
// luminance above a knee towards the display's peak, with and without its local exposure; and the spotlight of the
// game over screen, which darkens the scene outside a sphere around the hero (its camera block fp_c3, its main block
// fp_c4, the depth as fp_t_tcb_C: the same names as the local exposure's, other contents and other inputs). Recognised
// by constants, not by hashes, so another translator still finds them: ACES's (2.51, 2.43, 0.59, 0.14) and the 10000
// clamp of the scene in all; the BT.601 weights 0.5866 and 0.1144 of the expansion in the HDR ones; the Rec. 709
// weights 0.7152 and 0.0722 of the local exposure's luminance where it runs; the spotlight by fp_c4 and fp_t_tcb_C
// without those weights. Each becomes ours (shaders/hdr_scene_*.frag) with the game's mapping as it was and RenoDX's
// PsychoV beside it, which the tone mapper setting picks (vk_hdr_support). A shader with resources other than the
// ones its replacement takes stays the game's: until 2.0.9 the spotlight ran as the plain permutation, which read the
// camera's block as its colour matrix and the view ray as its texture coordinates, so in HDR the game over screen
// went black or white and flashed (a player's report, 2026-12-02).
static const char *const SC_NAMES_HDR[4] = {"support_buffer", "fp_c3", "fp_t_tcb_8", "fp_t_tcb_A"};
#define SC_N_HDR 4
static const char *const SC_NAMES_HDRLE[6] = {"support_buffer", "fp_c3", "fp_c4", "fp_t_tcb_8", "fp_t_tcb_A", "fp_t_tcb_C"};
#define SC_N_HDRLE 6
static const float sc_aces[5] = {2.51f, 2.43f, 0.59f, 0.14f, 10000.0f};
static const float sc_hdr[2] = {0.5866f, 0.1144f};
static const float sc_le[2] = {0.7152f, 0.0722f};

// The translator's resource names in a shader (support_buffer, fp_c<n>, fp_t_...): space-separated into out for the
// log (NULL: not written); returns how many there are.
static int resource_names(const uint32_t *w, uint64_t n, char *out, size_t size) {
    size_t o = 0;
    int count = 0;
    if (out) out[0] = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) break;
        const char *s = (const char *)(w + i + 2);
        if (op == SPV_OP_NAME && len >= 3 && (!strncmp(s, "fp_", 3) || !strncmp(s, "support", 7))) {
            count++;
            if (out && o + 40 < size) o += (size_t)snprintf(out + o, size - o, " %.32s", s);
        }
        i += len;
    }
    return count;
}

static int has_name(const uint32_t *w, uint64_t n, const char *name) {   // an OpName of exactly that string
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        if (op == SPV_OP_NAME && len >= 3 && name_is(w + i + 1, len, name)) return 1;
        i += len;
    }
    return 0;
}

// REKARINA_HDR_SDR_SWAP=1 (DEBUG, A/B): swap the SDR scene permutations whatever the SDR tone mapper is. Read once.
static int hdr_sdr_swap_all(void) {
    static int on = -1;
    if (on < 0) {
        const char *t = cfg_env("REKARINA_HDR_SDR_SWAP");
        on = t && *t && strcmp(t, "0") != 0;
    }
    return on;
}

// 1: swapped, 0: not one of them, -1: one of them that stays the game's
// Swaps all 5 OoT SDR and HDR scene permutations at load time so SDR <-> HDR, tonemapper, grading, bloom,
// local exposure, and eye adaptation all switch live without restarting.
static int scene_swap(uint32_t **spirv, uint64_t *words, int *meter_binding) {
    if (g_disabled) return 0;
    if (consts_found(*spirv, *words, sc_aces, 5) != 31) return 0;
    int hdr = consts_found(*spirv, *words, sc_hdr, 2) == 3, le = consts_found(*spirv, *words, sc_le, 2) == 3;
    int spot = !le && has_name(*spirv, *words, "fp_c4") && has_name(*spirv, *words, "fp_t_tcb_C");
    const char *what;
    int ok;
    if (hdr && hdr_game_test() && !vk_hdr_wanted()) return -1;   // REKARINA_HDR_GAME_TEST alone keeps the game's own HDR
    const char *dump = cfg_env("REKARINA_HDR_SWAP_DUMP");   // DEBUG: the game's originals as <dir>/<kind><n>.spv
    if (dump && *dump) {
        static volatile int32_t nd;
        char path[600];
        snprintf(path, sizeof path, "%s/%s%s%d.spv", dump, hdr ? "hdr" : "sdr", le ? "le" : spot ? "spot" : "",
                 plat_inc32(&nd));
        FILE *f = fopen(path, "wb");
        if (f) fwrite(*spirv, 4, (size_t)*words, f), fclose(f);
    }
    // The SDR permutations (sdr, sdrle) are swapped only with the SDR PsychoV tone mapper (REKARINA_SDR_TONEMAP /
    // sdr_tonemap = psychov), as in 2.0.10, or with REKARINA_HDR_SDR_SWAP=1 (A/B: swap them always). The pause menu's
    // item preview and the Equipment tab's hero view match the SDR scene mapping's constants and resource names but are
    // not scene passes (swapped, their picture came out white inside a round blob and black around it), so by default
    // they keep the game's own shader. The game's SDR output then has no live tone mapper, grading or bloom controls.
    // The choice is made once per shader as it loads: a live change of sdr_tonemap reaches shaders loaded after it.
    if (!hdr && !hdr_sdr_swap_all() && !vk_hdr_sdr_psychov()) return -1;
    const char *kind = hdr ? le ? "HDR, local exposure" : spot ? "HDR, spotlight" : "HDR"
                           : le ? "SDR, local exposure" : spot ? "SDR, spotlight" : "SDR";
    if (resource_names(*spirv, *words, NULL, 0) != (le || spot ? SC_N_HDRLE : SC_N_HDR) || (spot && !hdr)) {
        char names[512];
        resource_names(*spirv, *words, names, sizeof names);
        rt_log("hdr: the game's scene mapping (%s) has resources no replacement of ours takes (it has%s): it stays the "
               "game's", kind, names);
        return -1;
    }
    if (hdr && le) what = "hdr_scene_hdrle.frag", ok = swap_in(spirv, words, SC_NAMES_HDRLE, SC_N_HDRLE, hdr_scene_hdrle_spv, sizeof hdr_scene_hdrle_spv, meter_binding);
    else if (hdr && spot) what = "hdr_scene_hdrspot.frag", ok = swap_in(spirv, words, SC_NAMES_HDRLE, SC_N_HDRLE, hdr_scene_hdrspot_spv, sizeof hdr_scene_hdrspot_spv, meter_binding);
    else if (hdr) what = "hdr_scene_hdr.frag", ok = swap_in(spirv, words, SC_NAMES_HDR, SC_N_HDR, hdr_scene_hdr_spv, sizeof hdr_scene_hdr_spv, meter_binding);
    else if (le) what = "hdr_scene_sdrle.frag", ok = swap_in(spirv, words, SC_NAMES_HDRLE, SC_N_HDRLE, hdr_scene_sdrle_spv, sizeof hdr_scene_sdrle_spv, meter_binding);
    else what = "hdr_scene_sdr.frag", ok = swap_in(spirv, words, SC_NAMES_HDR, SC_N_HDR, hdr_scene_sdr_spv, sizeof hdr_scene_sdr_spv, meter_binding);
    static volatile int32_t n;
    if (ok) rt_log("hdr: the game's scene mapping (%s) runs as shaders/%s (%d so far)", kind, what, plat_inc32(&n));
    else {
        char names[512];
        resource_names(*spirv, *words, names, sizeof names);
        rt_log("hdr: the game's scene mapping (%s) was found, but not all of its resources by name (it has%s): it stays the "
               "game's", kind, names);
    }
    return ok ? 1 : -1;
}
#endif

void vk_hdr_shader_swap(uint32_t **spirv, uint64_t *words, int *meter_binding) {
    if (meter_binding) *meter_binding = -1;
    if (!*spirv || *words < 5) return;
#ifdef GAME_OOT
    if (scene_swap(spirv, words, meter_binding)) return;
#endif
    if (!vk_hdr_wanted()) return;
    int unclamped = fsr_unclamp(*spirv, words);
    if (unclamped > 0) {
        static volatile int32_t fsrs;
        rt_log("hdr: the game's FSR pass keeps values above 1 (%d output clamps; %d so far)", unclamped,
               plat_inc32(&fsrs));
        return;
    }
    if (unclamped < 0) {
        static volatile int32_t missed;
        if (plat_inc32(&missed) == 1)
            rt_log("hdr: the game's FSR pass was found but no clamp of its output; it still clips HDR highlights");
        return;
    }
    // the game's constants: the BT.601 red weight, -1/ln 2 (e^-x as exp2), 2/3 (the grade's red weight), the bloom clamp
    static const float want[4] = {0.298900008f, -1.44269502f, 0.666666687f, 10000.0f};
    if (consts_found(*spirv, *words, want, 4) != 15 ||
        !swap_in(spirv, words, tm_names, 5, hdr_tonemap_spv, sizeof hdr_tonemap_spv, NULL))
        return;
    static volatile int32_t swaps;
    rt_log("hdr: the game's tonemap shader runs as shaders/hdr_tonemap.frag (%d so far)", plat_inc32(&swaps));
}

// ---- 2. the picture the window texture is copied from

int vk_hdr_track;                 // vk_exec_draw.c calls vk_hdr_draw: set at the first present with REKARINA_HDR=1
static volatile int32_t g_active;   // the swapchain is HDR10 (gfx_present.c vk_hdr_set_active)
static PlatMutex rec_lock = PLAT_MUTEX_INIT;
static struct { VkImage win, src; VkFormat fmt; } recs[4];   // per presented window image: what the last draw copied
static int nrecs;

void vk_hdr_set_active(int on) {
    plat_xchg32(&g_active, on);
    if (!on) {
        plat_xchg32(&g_compositor_signed, -1);
        plat_mutex_lock(&rec_lock);
        for (int i = 0; i < nrecs; i++) recs[i].src = VK_NULL_HANDLE, recs[i].fmt = VK_FORMAT_UNDEFINED;
        plat_mutex_unlock(&rec_lock);
    }
}
int vk_hdr_active(void) { return plat_cas32(&g_active, 0, 0); }

static int is_float(VkFormat f) {
    return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16A16_SFLOAT ||
           f == VK_FORMAT_R32G32B32A32_SFLOAT;
}

void vk_hdr_draw(VkExec *ex, const VkPipeInfo *info) {
    const VkExecTarget *t = &ex->color[0];
    if (!t->image) return;
    int known = 0;
    for (int i = 0; i < 4; i++)   // unlocked first look: most draws go elsewhere (a stale slot only costs the lock below)
        known |= __atomic_load_n(&recs[i].win, __ATOMIC_RELAXED) == t->image;
    if (!known) return;
    VkImage src = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    int ntex = 0, slot = -1;
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *bd = &info->bindings[i];
        if (bd->kind != GFX_RES_TEX || bd->stage != GFX_STAGE_FS || !bd->res) continue;
        ntex += bd->count ? bd->count : 1;
        if ((bd->res->type & 0x7ff) == 3 && !bd->res->separate) slot = bd->res->slot;   // a plain 2D texture
    }
    if (ntex == 1 && slot >= 0 && slot < 128 && ex->tex[1][slot]) {
        const VkTexImage *s = vk_texture_by_id(NVN_HANDLE_TEX(ex->tex[1][slot]), NULL, NULL);
        if (s && is_float(s->format) && s->width == t->width && s->height == t->height && s->samples == 1) {
            src = s->image, fmt = s->format;
            int is_signed = s->format == VK_FORMAT_R16G16B16A16_SFLOAT || s->format == VK_FORMAT_R32G32B32A32_SFLOAT;
            plat_xchg32(&g_compositor_signed, is_signed);
        }
    }
    plat_mutex_lock(&rec_lock);
    for (int i = 0; i < nrecs; i++)
        if (recs[i].win == t->image) recs[i].src = src, recs[i].fmt = fmt;
    plat_mutex_unlock(&rec_lock);
}

void vk_hdr_present_source(const VkTexImage *win, VkImage *image, VkFormat *format) {
    // Only while the swapchain is HDR10: with hdr = 1 on a display that offers no HDR10 format the picture stays SDR
    // and the window texture is presented as it is, so nothing needs its draws noted (an RX 9070 XT under Linux had
    // the tracking, and with it no chunked recording, for nothing: 2.0.5)
    if (!vk_hdr_wanted() || !vk_hdr_active()) return;
    vk_hdr_track = 1;
    plat_mutex_lock(&rec_lock);
    int r = -1;
    for (int i = 0; i < nrecs; i++)
        if (recs[i].win == win->image) r = i;
    if (r < 0 && nrecs < 4) r = nrecs++, recs[r].win = win->image, recs[r].src = VK_NULL_HANDLE;
    // kept until the next draw into the window texture: a present again without a new copy shows the same picture
    if (r >= 0 && recs[r].src && vk_hdr_active()) *image = recs[r].src, *format = recs[r].fmt;
    plat_mutex_unlock(&rec_lock);
    static int logged;
    if (!logged && *image != win->image) logged = 1, rt_log("hdr: the present reads the game's float picture");
}

// A presented window texture (vk_hdr_draw's records): the one pass whose draws must stay in order for the note of
// the last copy into it, so vk_exec.c par_try records that pass alone and the frame's other passes in chunks.
int vk_hdr_is_window(VkImage image) {
    if (!vk_hdr_track || !image) return 0;
    for (int i = 0; i < 4; i++)
        if (__atomic_load_n(&recs[i].win, __ATOMIC_RELAXED) == image) return 1;
    return 0;
}

void vk_hdr_image_gone(VkImage image) {   // a texture image went away: forget it as window or source
    if (!vk_hdr_track) return;   // no records before the first HDR present (vk_hdr_present_source): no lock per image
    plat_mutex_lock(&rec_lock);
    for (int i = 0; i < nrecs; i++) {
        if (recs[i].src == image) recs[i].src = VK_NULL_HANDLE;
        if (recs[i].win == image) recs[i] = recs[--nrecs], recs[nrecs] = (typeof(recs[0])){0}, i--;
    }
    plat_mutex_unlock(&rec_lock);
}

// ---- swapchain

// With REKARINA_HDR=1, the HDR10 format among the surface's (10-bit UNORM, ST 2084): 1 with *out set, else 0 and the
// reason logged once.
int vk_hdr_surface_format(const VkSurfaceFormatKHR *f, uint32_t n, VkSurfaceFormatKHR *out) {
    if (!vk_hdr_wanted()) return 0;
    static int logged;
    if (!logged) {
        char b[1024];
        int o = 0;
        for (uint32_t i = 0; i < n && o < (int)sizeof b - 32; i++)
            o += snprintf(b + o, sizeof b - (size_t)o, " %d/%d", (int)f[i].format, (int)f[i].colorSpace);
        rt_log("hdr: surface formats (VkFormat/VkColorSpaceKHR):%s", b);
    }
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < n; i++)
            if (f[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
                f[i].format == (pass ? VK_FORMAT_A2R10G10B10_UNORM_PACK32 : VK_FORMAT_A2B10G10R10_UNORM_PACK32)) {
                *out = f[i];
                if (!logged) rt_log("hdr: HDR10 swapchain (format %d)", (int)f[i].format);
                logged = 1;
                return 1;
            }
    if (!logged)
        rt_log("hdr: the display offers no HDR10 format, so the picture stays SDR (Windows: turn on \"Use HDR\" in the "
               "display settings; Linux: a Wayland compositor with colour management and HDR on)");
    logged = 1;
    return 0;
}

// The display's peak and the picture's white for sc; again when the settings change (gfx_present.c calls it on every
// present to an HDR10 swapchain, with new = 1 for a new swapchain).
void vk_hdr_metadata(VkSwapchainKHR sc, int new_sc) {
    static unsigned sent = ~0u;
    VkCtx *c = vk_ctx();
    if (!c->has_hdr_metadata || (!new_sc && cfg_version() == sent)) return;
    sent = cfg_version();
    // AMD's frame generation swapchain takes the metadata through its own function: its frame generation converts the
    // HDR10 picture to light with the display's luminance from it, and the driver's function given AMD's swapchain left
    // it at none (vk_fg.cpp present_luminance)
    // (REKARINA_HDR_METADATA_DRIVER=1, a test: the driver's function in every case, as before)
    PFN_vkSetHdrMetadataEXT set = rt_knob("HDR_METADATA_DRIVER", "0") ? NULL : vk_fg_hdr_metadata_fn();
    if (!set) set = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(c->device, "vkSetHdrMetadataEXT");
    if (!set) return;
    Nits n = nits();
    VkHdrMetadataEXT m = {.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
                          .displayPrimaryRed = {0.708f, 0.292f}, .displayPrimaryGreen = {0.170f, 0.797f},
                          .displayPrimaryBlue = {0.131f, 0.046f}, .whitePoint = {0.3127f, 0.3290f},
                          .maxLuminance = n.peak, .minLuminance = 0.0f, .maxContentLightLevel = n.peak,
                          .maxFrameAverageLightLevel = n.game};
    set(c->device, 1, &sc, &m);
}

float vk_hdr_peak_nits(void) { return nits().peak; }   // the metadata's peak (vk_fg.cpp present_luminance)

// ---- 3. present passes

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 ss,
                    VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa,
                               .dstStageMask = ds, .dstAccessMask = da, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                          .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

typedef struct { VkImage img; VmaAllocation alloc; VkImageView view; uint32_t w, h; } Img;

static void img_free(VkCtx *c, Img *m) {
    if (m->view) vkDestroyImageView(c->device, m->view, NULL);
    if (m->img) vmaDestroyImage(c->vma, m->img, m->alloc);
    *m = (Img){0};
}

// m at w x h in fmt; another size waits for the device first (earlier presents may still read the old image).
static int img_ensure(VkCtx *c, Img *m, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage) {
    if (m->img && m->w == w && m->h == h) return 1;
    if (m->img) {
        vk_queue_lock();
        vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
        img_free(c, m);
    }
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
    if (vmaCreateImage(c->vma, &ii, &ai, &m->img, &m->alloc, NULL) != VK_SUCCESS) {
        m->img = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = m->img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &m->view) != VK_SUCCESS) {
        m->view = VK_NULL_HANDLE;
        img_free(c, m);
        return 0;
    }
    m->w = w, m->h = h;
    return 1;
}

static struct {
    int tried, ok;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkSampler sampler;
    VkDescriptorSetLayout dsl_enc, dsl_ui;
    VkPipelineLayout enc_layout, ui_layout;
    VkPipeline enc;
    VkPipeline ui;                  // for ui_fmt
    VkFormat ui_fmt;
    Img out;                        // PQ code values of the crop, RGBA16F
    Img menu;                       // the in-game menu, RGBA8
    VkImageView src_view[SLOTS];
} H;

static VkShaderModule module(VkCtx *c, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    return vkCreateShaderModule(c->device, &mi, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

static VkDescriptorSetLayout set_layout(VkCtx *c, const VkDescriptorSetLayoutBinding *b, uint32_t n) {
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                          .bindingCount = n, .pBindings = b};
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    return vkCreateDescriptorSetLayout(c->device, &ci, NULL, &l) == VK_SUCCESS ? l : VK_NULL_HANDLE;
}

static VkPipelineLayout pipe_layout(VkCtx *c, VkDescriptorSetLayout *dsl, VkShaderStageFlags st, uint32_t pc) {
    VkPushConstantRange pr = {st, 0, pc};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkPipelineLayout l = VK_NULL_HANDLE;
    return vkCreatePipelineLayout(c->device, &li, NULL, &l) == VK_SUCCESS ? l : VK_NULL_HANDLE;
}

static int init(VkCtx *c) {
    H.tried = 1;
    H.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    VkDescriptorSetLayoutBinding enc[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutBinding ui = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    if (!H.push || vkCreateSampler(c->device, &si, NULL, &H.sampler) != VK_SUCCESS ||
        !(H.dsl_enc = set_layout(c, enc, 2)) || !(H.dsl_ui = set_layout(c, &ui, 1)) ||
        !(H.enc_layout = pipe_layout(c, &H.dsl_enc, VK_SHADER_STAGE_COMPUTE_BIT, 112)) ||
        !(H.ui_layout = pipe_layout(c, &H.dsl_ui, VK_SHADER_STAGE_FRAGMENT_BIT, 16))) {
        rt_log("hdr: the present passes could not be created; the picture goes out unconverted");
        return 0;
    }
    VkShaderModule m = module(c, hdr_encode_spv, sizeof hdr_encode_spv);
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = H.enc_layout};
    VkResult r = m ? vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &H.enc) : VK_ERROR_UNKNOWN;
    if (m) vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) {
        rt_log("hdr: the present passes could not be created; the picture goes out unconverted");
        return 0;
    }
    return H.ok = 1;
}

// The colour profile (vk_color.c vk_color_hdr) is graded in the same pass, before the PQ encode (hdr_encode.comp).
VkImage vk_hdr_encode(VkCommandBuffer cb, unsigned slot, VkImage src, VkFormat fmt, const int crop[4]) {
    VkCtx *c = vk_ctx();
    if (!H.tried) init(c);
    if (!H.ok || !img_ensure(c, &H.out, (uint32_t)crop[2], (uint32_t)crop[3], VK_FORMAT_R16G16B16A16_SFLOAT,
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return vk_color_not_drawn_hdr(), VK_NULL_HANDLE;
    slot %= SLOTS;
    if (H.src_view[slot]) vkDestroyImageView(c->device, H.src_view[slot], NULL);
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = src,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &H.src_view[slot]) != VK_SUCCESS) {
        H.src_view[slot] = VK_NULL_HANDLE;
        return vk_color_not_drawn_hdr(), VK_NULL_HANDLE;
    }
    Nits n = nits();
    float adj[4] = {0, 1, 1, 1}, cv[12] = {0};
    int grade = vk_color_hdr(adj, cv, crop);
    // an sRGB format decodes itself through the view; 8-bit UNORM holds sRGB codes the shader decodes
    int decode = fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_UNORM;
    const VkPipelineStageFlags2 CS = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, ALL = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ALL, VK_ACCESS_2_MEMORY_WRITE_BIT, CS,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(cb, H.out.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, ALL, 0, CS,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    VkDescriptorImageInfo ii = {H.sampler, H.src_view[slot], VK_IMAGE_LAYOUT_GENERAL},
                          oi = {VK_NULL_HANDLE, H.out.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, H.enc);
    rec_push(H.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, H.enc_layout, 0, 2, w);
#ifdef GAME_OOT
    float ui_eotf = vk_hdr_psychov() ? n.ui_eotf : 0.0f;
#else
    float ui_eotf = 0.0f;
#endif
    struct { int32_t offset[2], size[2]; float p[4], adj[4], q[4], cv[12]; } pc = {
        {crop[0], crop[1]}, {crop[2], crop[3]}, {n.ui, n.peak, decode ? 1.0f : 0.0f, ui_eotf},
        {adj[0], adj[1], adj[2], adj[3]}, {grade ? 1.0f : 0.0f, n.game / n.ui, 0, 0}, {0}};
    memcpy(pc.cv, cv, sizeof pc.cv);
    vkCmdPushConstants(cb, H.enc_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, ((uint32_t)crop[2] + 7) / 8, ((uint32_t)crop[3] + 7) / 8, 1);
    barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, 0, ALL, 0);
    barrier(cb, H.out.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, ALL,
            VK_ACCESS_2_MEMORY_READ_BIT);
    return H.out.img;
}

// The in-game menu's target: an RGBA8 image of the swapchain's size in COLOR_ATTACHMENT_OPTIMAL (its old content
// dropped); the caller renders the menu into the view with a clear to 0.
VkImageView vk_hdr_ui_target(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    VkCtx *c = vk_ctx();
    if (!H.tried) init(c);
    if (!H.ok || !img_ensure(c, &H.menu, w, h, VK_FORMAT_R8G8B8A8_UNORM,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
        return VK_NULL_HANDLE;
    barrier(cb, H.menu.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    return H.menu.view;
}

static int ui_pipeline(VkCtx *c, VkFormat fmt) {
    if (H.ui && H.ui_fmt == fmt) return 1;
    if (H.ui) {   // another swapchain format: earlier presents may still use the old pipeline
        vk_queue_lock();
        vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
        vkDestroyPipeline(c->device, H.ui, NULL);
        H.ui = VK_NULL_HANDLE;
    }
    VkShaderModule vs = module(c, hdr_fullscreen_spv, sizeof hdr_fullscreen_spv),
                   fs = module(c, hdr_ui_spv, sizeof hdr_ui_spv);
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs,
         .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs,
         .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                            .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                 .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {
        .blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                       .stageCount = 2, .pStages = st, .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds,
                                       .layout = H.ui_layout};
    VkResult r = vs && fs ? vk_create_graphics(c->device, VK_NULL_HANDLE, &gi, &H.ui) : VK_ERROR_UNKNOWN;
    if (vs) vkDestroyShaderModule(c->device, vs, NULL);
    if (fs) vkDestroyShaderModule(c->device, fs, NULL);
    if (r != VK_SUCCESS) {
        H.ui = VK_NULL_HANDLE;
        rt_log("hdr: the menu pass could not be created; the menu is not shown");
        return 0;
    }
    H.ui_fmt = fmt;
    return 1;
}

// The menu image onto dst (a swapchain image in COLOR_ATTACHMENT_OPTIMAL, view dst_view of format fmt).
void vk_hdr_ui_compose(VkCommandBuffer cb, VkImageView dst_view, VkFormat fmt, uint32_t w, uint32_t h) {
    VkCtx *c = vk_ctx();
    if (!H.ok || !H.menu.img || !ui_pipeline(c, fmt)) return;
    barrier(cb, H.menu.img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dst_view,
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, H.ui);
    VkViewport v = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D s = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &v);
    vkCmdSetScissor(cb, 0, 1, &s);
    VkDescriptorImageInfo ii = {H.sampler, H.menu.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_push(H.push, cb, VK_PIPELINE_BIND_POINT_GRAPHICS, H.ui_layout, 0, 1, &wr);
    Nits n = nits();
#ifdef GAME_OOT
    float eotf = vk_hdr_psychov() ? n.ui_eotf : 0.0f;
#else
    float eotf = 0.0f;
#endif
    float pc[4] = {n.ui, eotf, 0, 0};
    vkCmdPushConstants(cb, H.ui_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

void vk_hdr_images_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    int any = H.out.img != VK_NULL_HANDLE || H.menu.img != VK_NULL_HANDLE;
    for (int i = 0; i < SLOTS && !any; i++) any = H.src_view[i] != VK_NULL_HANDLE;
    if (!any) return;
    vk_queue_lock();
    vkDeviceWaitIdle(c->device);
    vk_queue_unlock();
    for (int i = 0; i < SLOTS; i++)
        if (H.src_view[i]) vkDestroyImageView(c->device, H.src_view[i], NULL), H.src_view[i] = VK_NULL_HANDLE;
    img_free(c, &H.out);
    img_free(c, &H.menu);
}

void vk_hdr_release(void) {
    VkCtx *c = vk_ctx();
#ifdef GAME_OOT
    hdr_meter_release(c->vma);
#endif
    for (int i = 0; i < SLOTS; i++)
        if (H.src_view[i]) vkDestroyImageView(c->device, H.src_view[i], NULL), H.src_view[i] = VK_NULL_HANDLE;
    img_free(c, &H.out);
    img_free(c, &H.menu);
    if (H.enc) vkDestroyPipeline(c->device, H.enc, NULL);
    if (H.ui) vkDestroyPipeline(c->device, H.ui, NULL);
    if (H.enc_layout) vkDestroyPipelineLayout(c->device, H.enc_layout, NULL);
    if (H.ui_layout) vkDestroyPipelineLayout(c->device, H.ui_layout, NULL);
    if (H.dsl_enc) vkDestroyDescriptorSetLayout(c->device, H.dsl_enc, NULL);
    if (H.dsl_ui) vkDestroyDescriptorSetLayout(c->device, H.dsl_ui, NULL);
    if (H.sampler) vkDestroySampler(c->device, H.sampler, NULL);
    memset(&H, 0, sizeof H);
}

// PQ code (0..1023) of a 10-bit channel to the sRGB byte of the same colour at the HUD's white (menu test shots and
// flight thumbnails of an HDR10 swapchain).
static float pq_nits(float e) {
    const float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    float p = powf(e, 1.0f / m2);
    return 10000.0f * powf(fmaxf(p - c1, 0.0f) / (c2 - c3 * p), 1.0f / m1);
}

void vk_hdr_to_srgb8(const uint8_t *in, uint8_t *out, size_t px, int a2r) {
    float ui = nits().ui;
    // Rec. 2020 to Rec. 709 (the inverse of ITU-R BT.2087's matrix)
    static const float m[9] = {1.6605f, -0.5876f, -0.0728f, -0.1246f, 1.1329f, -0.0083f, -0.0182f, -0.1006f, 1.1187f};
    for (size_t i = 0; i < px; i++) {
        uint32_t v;
        memcpy(&v, in + 4 * i, 4);
        float c[3] = {(float)(v & 1023), (float)(v >> 10 & 1023), (float)(v >> 20 & 1023)};   // A2B10G10R10: R low
        if (a2r) { float t = c[0]; c[0] = c[2]; c[2] = t; }
        for (int k = 0; k < 3; k++) c[k] = pq_nits(c[k] / 1023.0f) / ui;
        for (int k = 0; k < 3; k++) {
            float l = fminf(fmaxf(m[3 * k] * c[0] + m[3 * k + 1] * c[1] + m[3 * k + 2] * c[2], 0.0f), 1.0f);
            float s = l <= 0.0031308f ? 12.92f * l : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
            out[4 * i + k] = (uint8_t)(s * 255.0f + 0.5f);
        }
        out[4 * i + 3] = 255;
    }
}
