// Shared by the scene mapping shaders that runtime/vk_hdr.c swaps in for the game's own (hdr_scene_*.frag): the tone
// mappers, RenoDX scene grading, and 32x18 eye-adaptation metering.
//
// Copyright (C) 2025-2026 Carlos Lopez (ShortFuse) for the PsychoV35 tone mapper, scene grading, eye-adaptation
// metering, and the scene mapping around it, ported from RenoDX (github.com/clshortfuse/renodx:
// src/shaders/tonemap/psychov/test35.hlsl, colorgrade.hlsl, and the OoT addon under src/games/), under the MIT License:
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
// Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
// WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
// COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#include "hdr_transfer.glsl"

// Expects `hdr_meter` storage buffer declared by the including fragment shader.
vec4 hdr_measure(vec3 scene_pre_gain, float gain, vec4 frag, vec4 p4) {
    if (p4.y != 2.0) return vec4(0.0);
    vec2 size = hdr_meter.viewport.zw;
    const ivec2 grid = ivec2(32, 18);
    if (any(lessThan(size, vec2(grid)))) return hdr_meter.anchor;
    vec2 pixel = floor(frag.xy - hdr_meter.viewport.xy);
    ivec2 cell = ivec2(floor((pixel + 0.5) * vec2(grid) / size));
    if (any(lessThan(cell, ivec2(0))) || any(greaterThanEqual(cell, grid))) return hdr_meter.anchor;
    if (all(equal(pixel, floor((vec2(cell) + 0.5) * size / vec2(grid)))) && gain > 0.0) {
        float luma = dot(scene_pre_gain, vec3(0.2126, 0.7152, 0.0722));
        if (!isnan(luma) && !isinf(luma))
            atomicExchange(hdr_meter.samples[cell.y * grid.x + cell.x], floatBitsToUint(max(luma, 1e-6)));
    }
    return hdr_meter.anchor;
}

vec3 pv_mulm(mat3 m, vec3 v) { return v * m; }
float pv_y709(vec3 c) { return dot(c, vec3(0.2126390059, 0.7151686788, 0.0721923154)); }
vec3 pv_copy_sign(vec3 mag, vec3 s) {
    vec3 a = abs(mag);
    return mix(a, -a, lessThan(s, vec3(0.0)));
}
float pv_smoother(float t) { return t * t * t * (t * (t * 6.0 - 15.0) + 10.0); }

float pv_srgb_decode_f(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float pv_gamma_to_srgb(float c, float g) { return pv_srgb_decode_f(pow(c, 1.0 / g)); }

// Fit against the inverse EOTF peak so neutral highlights still reach the configured display peak.
float pv_peak_before_gamma(float peak, float gamma_mode) {
    return gamma_mode == 0.0 ? peak : pv_gamma_to_srgb(peak, gamma_mode == 1.0 ? 2.2 : 2.4);
}

// The game's curve, per channel: ACES (Narkowicz's fit), clamped as the game clamps it.
vec3 scene_aces(vec3 x) { return clamp(x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0); }

// Generic scene grading, following RenoDX colorgrade.hlsl UserColorGrading (v4 luminance curves + OkLab saturation).
vec3 graded_aces(vec3 color, vec4 grade, vec4 chroma) {
    const float mid = 0.18;
    color *= grade.x;
    float y = pv_y709(color);
    if (y > 0.0 && grade.yzw != vec3(1.0)) {
        float value = mid * pow(y / mid, grade.w);
        if (value > mid && grade.y != 1.0) {
            float blend = pv_smoother(clamp(log2(value / mid) / log2(1.0 / mid), 0.0, 1.0));
            float power = grade.y > 1.0 ? grade.y : 2.0 - grade.y;
            float shaped = mix(value, mid * pow(value / mid, power), blend);
            value = grade.y > 1.0 ? shaped : value * (value / shaped);
        }
        if (value > 0.0 && value < mid && grade.z != 1.0) {
            float ratio = value / mid;
            float blend = pv_smoother(clamp(log2(ratio) / -4.0, 0.0, 1.0));
            float power = grade.z > 1.0 ? grade.z : 2.0 - grade.z;
            float delta = mid * mid * value * (pow(ratio, 1.0 - power) - 1.0);
            value += (grade.z > 1.0 ? delta : -delta) * blend;
        }
        color *= value / y;
    }
    if (chroma.x != 1.0) {
        const mat3 to_lms = mat3(0.41222147, 0.53633254, 0.05144599,
                                 0.21190350, 0.68069955, 0.10739696,
                                 0.08830246, 0.28171884, 0.62997870);
        const mat3 to_lab = mat3(0.21045426, 0.79361779, -0.00407205,
                                 1.97799850, -2.42859221, 0.45059371,
                                 0.02590404, 0.78277177, -0.80867577);
        const mat3 from_lab = mat3(1.0, 0.39633778, 0.21580376,
                                   1.0, -0.10556135, -0.06385417,
                                   1.0, -0.08948418, -1.29148555);
        const mat3 from_lms = mat3(4.07674166, -3.30771159, 0.23096993,
                                   -1.26843800, 2.60975740, -0.34131940,
                                   -0.00419609, -0.70341861, 1.70761470);
        vec3 lms = pv_mulm(to_lms, color);
        vec3 lab = pv_mulm(to_lab, pv_copy_sign(pow(abs(lms), vec3(1.0 / 3.0)), lms));
        lab.yz *= chroma.x;
        lms = pv_mulm(from_lab, lab);
        color = pv_mulm(from_lms, lms * lms * lms);
    }
    return scene_aces(color);
}

// ---- PsychoV35 observer-response cone mapper (Stockman-CVRL 2-degree LMS)
const mat3 PV_BT709_TO_LMS = mat3(vec3(0.2896057766, 0.6972466442, 0.07637127862),
                                  vec3(0.09018375762, 0.7073490257, 0.1122031464),
                                  vec3(0.01552874012, 0.05360930731, 0.5097978305));
const mat3 PV_LMS_TO_BT709 = mat3(vec3(4.96761965, -4.922379529, 0.3391991812),
                                  vec3(-0.6196828788, 2.051750652, -0.3587439844),
                                  vec3(-0.08615200402, -0.065819383, 1.988954483));
const mat3 PV_LMS_TO_BT2020 = mat3(vec3(2.908921354, -2.415564245, 0.1808342948),
                                   vec3(-0.227553273, 1.545796661, -0.2838427127),
                                   vec3(-0.05027123211, 0.04094895167, 1.755283912));
const vec3 PV_WHITE_LMS = vec3(1.063223699, 0.9097359297, 0.5789358779);   // Rec. 709 white (1, 1, 1) in LMS
const vec3 PV_YF = vec3(0.68990272, 0.34832189, 0.0);                         // the cones' luminance weights

float pv_mean(vec3 v) { return v.x + ((v.y - v.x) + (v.z - v.x)) / 3.0; }

vec3 psychov35(vec3 x, float peak, float highlights, float shadows, float contrast, float purity, float cone,
               float a_in_grey, float a_out_grey, bool wide) {
    vec3 lms = x * PV_BT709_TO_LMS;
    vec3 a_in = vec3(a_in_grey) * PV_BT709_TO_LMS;
    vec3 a_out = vec3(a_out_grey) * PV_BT709_TO_LMS;
    if (highlights != 1.0 || shadows != 1.0) {
        float iy = dot(PV_YF, lms), ay = dot(PV_YF, a_in), g = iy;
        if (highlights != 1.0) {
            float ratio = g / ay;
            float b = g > ay ? clamp(log2(ratio) / log2(1.0 / ay), 0.0, 1.0) : 0.0;
            b = pv_smoother(b);
            float shaped = pow(ratio, abs(highlights - 1.0));
            g = highlights > 1.0 ? g * mix(1.0, shaped, b) : g / mix(1.0, shaped, b);
        }
        if (shadows != 1.0) {
            float ratio = g / ay;
            float b = g > ay * exp2(-4.0) ? clamp(log2(ratio) / -4.0, 0.0, 1.0) : 1.0;
            b = pv_smoother(b);
            float t = shadows > 1.0 ? g * (1.0 - ay * ay) + ay * ay * ay * pow(ratio, 2.0 - shadows)
                                    : g * (1.0 + ay * ay) - ay * ay * ay * pow(ratio, shadows);
            g = mix(g, t, b);
        }
        if (iy != 0.0) lms *= g / iy;
    }
    vec3 sr = lms / a_in;
    if (purity != contrast) {
        float nr = dot(PV_YF, lms) / dot(PV_YF, a_in), amount = purity / contrast;
        vec3 dir = sr - nr;
        if (all(greaterThanEqual(sr, vec3(0.0))) && nr > 0.0 && amount > 1.0) {
            for (int c = 0; c < 3; c++)
                if (dir[c] < 0.0) amount = min(amount, nr / -dir[c]);
            sr = max(nr + amount * dir, vec3(0.0));
        } else {
            sr = nr + amount * dir;
        }
    }
    if (all(equal(sr, vec3(0.0)))) return vec3(0.0);
    vec3 k = a_out / (PV_WHITE_LMS * peak);
    vec3 n = vec3(contrast * cone) / (1.0 - k);
    float drive = max(abs(sr.x), max(abs(sr.y), abs(sr.z)));
    vec3 q = sr / drive;
    vec3 resp = vec3(0.0), deficit = vec3(1.0);
    for (int c = 0; c < 3; c++) {
        if (q[c] == 0.0) continue;
        float latent = log(k[c]) - log(1.0 - k[c]) + n[c] * log(sr[c]);
        float corr = log(1.0 + exp(-abs(latent)));
        float log_u = min(latent, 0.0) - corr;
        float log_tail = -max(latent, 0.0) - corr;
        float log_def = latent > 20.0 ? log_tail
                        : log(abs(log_u) < 0.01 ? -log_u * (1.0 + log_u * (0.5 + log_u * (1.0 / 6.0 + log_u / 24.0)))
                                                : 1.0 - exp(log_u));
        resp[c] = exp(log_u);
        deficit[c] = exp(log_def);
    }
    float rm = pv_mean(resp);
    vec3 res = rm > 0.5 ? pv_mean(deficit) - deficit : resp - rm;
    float s = max(abs(res.x), max(abs(res.y), abs(res.z)));
    vec3 sres = s > 0.0 ? res / s : vec3(0.0);
    float srad = length(sres), radius = s * srad;
    vec3 dir = srad > 0.0 ? sres / srad : vec3(0.0);
    vec3 src = q - pv_mean(q);
    float src_radius = length(src);
    if (src_radius > 0.0 && radius > 0.0) {
        vec3 mid = src / src_radius + dir;
        float ml = length(mid);
        if (ml > 0.0) dir = mid / ml;
    }
    float mean = peak * rm, headroom = peak * pv_mean(deficit);
    vec3 residual = peak * radius * dir;
    if (all(equal(residual, vec3(0.0)))) return vec3(mean);
    vec3 td = (residual * PV_WHITE_LMS) * (wide ? PV_LMS_TO_BT2020 : PV_LMS_TO_BT709);
    float scale = 1.0;
    for (int c = 0; c < 3; c++) {
        if (td[c] > 0.0) scale = min(scale, headroom / td[c]);
        else if (td[c] < 0.0) scale = min(scale, mean / -td[c]);
    }
    return mean + (residual * scale * PV_WHITE_LMS) * PV_LMS_TO_BT709;
}

vec3 pv_hue_clip(vec3 x, float amount) {
    vec3 m = abs(x), r = scene_aces(m);
    float lo = min(r.x, min(r.y, r.z)), range = max(r.x, max(r.y, r.z)) - lo;
    float mlo = min(m.x, min(m.y, m.z)), mhi = max(m.x, max(m.y, m.z));
    vec3 t = mix(vec3(mlo), vec3(mhi), (r - lo) / (range == 0.0 ? 1.0 : range));
    t = range == 0.0 ? x : pv_copy_sign(t, x);
    vec3 bent = mix(x, t, amount);
    float oy = pv_y709(x), by = pv_y709(bent);
    if (oy > 0.0 && by > 0.0) x = bent * (oy / by);
    return x;
}

// Full RenoDX PsychoV35 scene mapper: exposure, highlights, shadows, contrast, saturation, tone slope,
// mid-grey anchor (render / vanilla / eye adaptation), hue-clip emulation, and Rec. 2020 gamut fit.
vec3 scene_psychov_full(vec3 x, float gain, float peak, vec4 p1, vec4 p2, vec4 p3, vec4 p4, vec4 adaptation, bool wide) {
    if (p1.x == 0.0 || !(gain > 0.0)) return vec3(0.0);
    if (p4.x > 0.0) x = pv_hue_clip(x, clamp(p4.x, 0.0, 1.0));
    float cone = (p4.z != 0.0 ? 1.3355037565264822 : 1.0) * p3.w;
    float a_in = 0.18;
    float a_out = (p4.y == 0.0 ? 0.18 : scene_aces(vec3(0.18)).x) * gain * p1.x;
    if (adaptation.x > 0.0) {
        a_in = adaptation.x;
        a_out = clamp(adaptation.y * a_in / 0.18, adaptation.y * adaptation.z, adaptation.y * adaptation.w);
        a_out = min(a_out * p1.x, 0.95 * peak);
    }
    return psychov35(x, peak, p1.y, p1.z, p1.w, p2.x, cone, a_in, a_out, wide);
}

vec3 hdr_scene_map_hdr(vec3 x, float gain, vec4 p0, vec4 p1, vec4 p2, vec4 p3, vec4 p4, vec4 p5, vec4 adaptation,
                       float le_factor, vec4 exp_par) {
    if (p0.w == 9.0) {
        float peak = pv_peak_before_gamma(max(p0.x, p0.y) / max(p0.y, 1.0), p3.z);
        bool wide = p5.z > 0.5;
        vec3 o = hdr_eotf(scene_psychov_full(x, gain, peak, p1, p2, p3, p4, adaptation, wide), p3.z);
        o *= p0.y / max(p0.z, 1.0);
        if (p4.w != 0.0) o = hdr_inverse_eotf(o, p4.w);
        o = mix(o, vec3(0.0), isnan(o));
        return wide ? o : max(o, vec3(0.0));
    }
    vec3 lit = x * gain * le_factor;
    vec3 a = (p1 != vec4(1.0) || p2.x != 1.0) ? graded_aces(lit, p1, p2) : scene_aces(lit);
    vec3 o = game_expand(a, exp_par.x, exp_par.y, exp_par.z, exp_par.w);
    float white = p0.z > 0.0 ? p0.y / p0.z : 1.0;
    return max(o * white, vec3(0.0));
}

vec3 hdr_scene_map_sdr(vec3 x, float gain, vec4 p0, vec4 p1, vec4 p2, vec4 p3, vec4 p4, vec4 adaptation, float le_factor) {
    if (p0.w == 8.0) {
        vec3 o = scene_psychov_full(x, gain, 1.0, p1, p2, p3, p4, adaptation, false);
        return clamp(mix(o, vec3(0.0), isnan(o)), 0.0, 1.0);
    }
    vec3 lit = x * gain * le_factor;
    vec3 o = (p1 != vec4(1.0) || p2.x != 1.0) ? graded_aces(lit, p1, p2) : scene_aces(lit);
    return clamp(o, 0.0, 1.0);
}
