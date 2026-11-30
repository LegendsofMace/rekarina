// The pre-DOF first pass's unsnapped color taps, found by the shader's shape (runtime/gfx_shader.c gfx_shader_dof).
// OoT's depth-of-field first pass, drawn at the checked call site of the DOF pyramid (scene_projection_impl.h
// scene_dof_draw, level 0), snaps its sample position to the blur target's texel grid on each axis,
//   S = (floor(fma(A, size, -0.5)) + 0.5) * inv,
// gathers the scene depth there, and reads the scene color with four taps around S (S and S plus one texel on each
// axis). In the pre-DOF route its target is larger than the game's, and the snapped 2x2 color footprint no longer sits
// on the pixel it filters: the blur turns blocky. The splice keeps the depth gather snapped and moves the four color
// taps by delta = A - 0.5 * inv - S, so their footprint is centred on A. ShortFuse's splice found the values by the ids
// of one shader (FNV-1a 0xb6454cc9e443d55a); the game has several first passes (an extra varying, a third texture),
// so the values are found by their shape instead. On that shader the result is the same, word for word.
//
// dof_unsnap(code, words, &out, &out_words, why, why_size): 1 and a malloc'd spliced module, or 0 and the reason in
// why. Self-contained (no runtime state), so tests/dof_unsnap_check.c runs it on modules from a shader cache.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    DU_EXT = 12, DU_CONST = 43, DU_LOAD = 61, DU_STORE = 62, DU_CONSTRUCT = 80, DU_SAMPLE = 87, DU_GATHER = 96,
    DU_FADD = 129, DU_FSUB = 131, DU_FMUL = 133, DU_SELECT = 169, DU_LABEL = 248, DU_IMPORT = 11,
    DU_GLSL_FLOOR = 8, DU_GLSL_FMA = 50, DU_HALF = 0x3f000000u, DU_MINUS_HALF = 0xbf000000u,
};

typedef struct {
    const uint32_t *w;
    uint64_t n;
    uint32_t bound, glsl;
    uint32_t *def;        // result id -> word offset of its instruction, 0 for none
    uint32_t *stored;     // pointer id -> the value of its one store
    uint8_t *nstores;     // pointer id -> its stores, 2 meaning two or more
} DuModule;

static uint32_t du_op(const DuModule *m, uint32_t at) { return at ? (m->w[at] & 0xffff) : 0; }

static int du_const(const DuModule *m, uint32_t id, uint32_t value) {
    uint32_t at = id < m->bound ? m->def[id] : 0;
    return du_op(m, at) == DU_CONST && (m->w[at] >> 16) == 4 && m->w[at + 3] == value;
}

// x, or the value stored once into the function variable x was loaded from
static uint32_t du_value(const DuModule *m, uint32_t x) {
    uint32_t at = x < m->bound ? m->def[x] : 0;
    if (du_op(m, at) == DU_LOAD) {
        uint32_t ptr = m->w[at + 3];
        if (ptr < m->bound && m->nstores[ptr] == 1) return m->stored[ptr];
    }
    return x;
}

// the word offset of x when it is the GLSL.std.450 instruction inst, else 0
static uint32_t du_ext(const DuModule *m, uint32_t x, uint32_t inst) {
    uint32_t at = x < m->bound ? m->def[x] : 0;
    return du_op(m, at) == DU_EXT && m->w[at + 3] == m->glsl && m->w[at + 4] == inst ? at : 0;
}

// s = (Floor(Fma(A, size, -0.5)) + 0.5) * inv: 1 with A, inv, the -0.5 constant and the float type
static int du_snapped(const DuModule *m, uint32_t s, uint32_t r[4]) {
    uint32_t at = s < m->bound ? m->def[s] : 0;
    if (du_op(m, at) != DU_FMUL) return 0;
    for (int i = 0; i < 2; i++) {
        uint32_t a = m->w[at + 3 + i], inv = m->w[at + 4 - i];
        uint32_t add = a < m->bound ? m->def[a] : 0;
        if (du_op(m, add) != DU_FADD) continue;
        for (int j = 0; j < 2; j++) {
            uint32_t f = m->w[add + 3 + j], half = m->w[add + 4 - j];
            if (!du_const(m, half, DU_HALF)) continue;
            uint32_t fl = du_ext(m, du_value(m, f), DU_GLSL_FLOOR);
            uint32_t fma = fl ? du_ext(m, m->w[fl + 5], DU_GLSL_FMA) : 0;
            if (fma && du_const(m, m->w[fma + 7], DU_MINUS_HALF)) {
                r[0] = m->w[fma + 5], r[1] = inv, r[2] = m->w[fma + 7], r[3] = m->w[at + 1];
                return 1;
            }
        }
    }
    return 0;
}

// a sample coordinate: through the translator's NaN guard (Select(IsNan(v), zero, v) -> v), a vec2 built of two values
static int du_coord(const DuModule *m, uint32_t c, uint32_t *vec2, uint32_t comps[2]) {
    uint32_t at = c < m->bound ? m->def[c] : 0;
    if (du_op(m, at) == DU_SELECT) c = m->w[at + 5], at = c < m->bound ? m->def[c] : 0;
    if (du_op(m, at) != DU_CONSTRUCT || (m->w[at] >> 16) != 5) return 0;
    *vec2 = m->w[at + 1];
    comps[0] = du_value(m, m->w[at + 3]), comps[1] = du_value(m, m->w[at + 4]);
    return 1;
}

// the function variable a sampled image (or a gather's) was loaded from, 0 when it was not loaded from one
static uint32_t du_texture(const DuModule *m, uint32_t image) {
    uint32_t at = image < m->bound ? m->def[image] : 0;
    return du_op(m, at) == DU_LOAD ? m->w[at + 3] : 0;
}

static int dof_unsnap(const uint32_t *w, uint64_t n, uint32_t **out, uint64_t *out_words, char *why, size_t why_size) {
    *out = NULL, *out_words = 0;
    if (n < 5 || w[0] != 0x07230203u || w[3] < 2 || w[3] > (1u << 22)) {
        snprintf(why, why_size, "not a SPIR-V module");
        return 0;
    }
    DuModule m = {w, n, w[3], 0, calloc(w[3], 4), calloc(w[3], 4), calloc(w[3], 1)};
    int ok = 0;
    uint32_t gather = 0, ngathers = 0;
    if (!m.def || !m.stored || !m.nstores) {
        snprintf(why, why_size, "out of memory");
        goto done;
    }
    for (uint64_t at = 5; at < n;) {
        uint32_t len = w[at] >> 16, op = w[at] & 0xffff;
        if (!len || at + len > n) {
            snprintf(why, why_size, "a malformed instruction");
            goto done;
        }
        if (op == DU_IMPORT && len >= 6 && !memcmp(&w[at + 2], "GLSL.std.450", 13)) m.glsl = w[at + 1];
        else if (op == DU_STORE && len >= 3 && w[at + 1] < m.bound) {
            if (m.nstores[w[at + 1]] < 2) m.nstores[w[at + 1]]++;
            m.stored[w[at + 1]] = w[at + 2];
        } else if ((op == DU_EXT || op == DU_CONST || op == DU_LOAD || op == DU_CONSTRUCT || op == DU_SAMPLE ||
                    op == DU_GATHER || op == DU_FADD || op == DU_FSUB || op == DU_FMUL || op == DU_SELECT) &&
                   len >= 3 && w[at + 2] < m.bound)
            m.def[w[at + 2]] = (uint32_t)at;
        if (op == DU_GATHER) gather = (uint32_t)at, ngathers++;
        at += len;
    }
    if (!m.glsl || ngathers != 1) {
        snprintf(why, why_size, ngathers != 1 ? "%u depth gathers" : "no GLSL.std.450", ngathers);
        goto done;
    }
    // The color texture: the first one sampled (implicit LOD) after the gather at a coordinate snapped on both axes,
    // not the gather's texture. Its coordinate, not the gather's (which the translator biases on GPUs with less
    // sub-texel precision), gives the snapped values.
    uint32_t depth_tex = du_texture(&m, w[gather + 3]), color = 0, vec2 = 0, comps[2] = {0, 0}, chain[2][4];
    for (uint64_t at = gather; at < n && !color; at += w[at] >> 16) {
        if ((w[at] & 0xffff) != DU_SAMPLE || (w[at] >> 16) < 5) continue;
        uint32_t t = du_texture(&m, w[at + 3]), v = 0, c[2];
        if (t && t != depth_tex && du_coord(&m, w[at + 4], &v, c) && du_snapped(&m, c[0], chain[0]) &&
            du_snapped(&m, c[1], chain[1]))
            color = t, vec2 = v, comps[0] = c[0], comps[1] = c[1];
    }
    if (!color) {
        snprintf(why, why_size, "no color tap at a snapped coordinate");
        goto done;
    }
    uint32_t taps[4], ntaps = 0, label = 0;
    for (uint64_t at = gather; at < n; at += w[at] >> 16) {
        uint32_t op = w[at] & 0xffff;
        if (op == DU_LABEL && !ntaps) label = 1;
        if (op == DU_SAMPLE && (w[at] >> 16) >= 5 && du_texture(&m, w[at + 3]) == color) {
            if (ntaps >= 4) ntaps = 5;   // more than four: not the first pass this splice knows
            else taps[ntaps++] = (uint32_t)at;
        }
    }
    if (ntaps != 4 || label) {
        snprintf(why, why_size, label ? "a block boundary before the first color tap" : "%u color taps", ntaps);
        goto done;
    }
    uint32_t *code = malloc((n + 51) * sizeof *code);
    if (!code) {
        snprintf(why, why_size, "out of memory");
        goto done;
    }
    memcpy(code, w, 5 * sizeof *code);
    uint32_t dx = code[3]++, dy = code[3]++, delta = code[3]++, ftype = chain[0][3], o = 5, tap = 0;
    for (uint64_t at = 5; at < n;) {
        uint32_t len = w[at] >> 16, uv = 0;
        if (tap < 4 && at == taps[tap]) {
            if (!tap) {   // delta, once, before the first tap: the footprint centred on the unsnapped coordinate
                uint32_t x = code[3]++, y = code[3]++;
                const uint32_t add[] = {(8u << 16) | DU_EXT, ftype, x, m.glsl, DU_GLSL_FMA, chain[0][1], chain[0][2], chain[0][0],
                                        (8u << 16) | DU_EXT, ftype, y, m.glsl, DU_GLSL_FMA, chain[1][1], chain[1][2], chain[1][0],
                                        (5u << 16) | DU_FSUB, ftype, dx, x, comps[0],
                                        (5u << 16) | DU_FSUB, ftype, dy, y, comps[1],
                                        (5u << 16) | DU_CONSTRUCT, vec2, delta, dx, dy};
                memcpy(code + o, add, sizeof add);
                o += sizeof add / sizeof *add;
            }
            uv = code[3]++;
            const uint32_t shift[] = {(5u << 16) | DU_FADD, vec2, uv, w[at + 4], delta};
            memcpy(code + o, shift, sizeof shift);
            o += sizeof shift / sizeof *shift;
            tap++;
        }
        memcpy(code + o, w + at, len * sizeof *code);
        if (uv) code[o + 4] = uv;
        o += len;
        at += len;
    }
    *out = code, *out_words = o, ok = 1;
done:
    free(m.def), free(m.stored), free(m.nstores);
    return ok;
}
