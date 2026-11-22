// Shared by the scene mapping shaders that runtime/vk_hdr.c swaps in for the game's own (hdr_scene_*.frag): the tone
// mappers of the "Tone mapper" setting.
//
// Copyright (C) 2026 Carlos Lopez (ShortFuse) for the PsychoV35 tone mapper and the scene mapping around it, which are
// ported from RenoDX (github.com/clshortfuse/renodx: src/shaders/tonemap/psychov/test35.hlsl, psychotm_test35, and
// scene_tonemap.slangi of its addon for OoT under src/games/, ApplySceneToneMap), under the MIT License:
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

// ---- PsychoV35, its public path as the game's RenoDX addon calls it: exact fit (fit mode 2), gamut compression 1,
// response compression 1, no human-gamut conditioning; the derivatives only its diagnostics use are left out.
// Input and output are extended linear Rec. 709 relative to the picture's white. Each cone (LMS, Stockman-CVRL
// 2-degree) gets a finite response u = q^n / (q^n + (1 - k) / k) of its ratio q to the input anchor, so that the anchor
// lands on the output anchor and the response saturates at the peak; chroma is the response's residual around the cone
// mean, turned halfway back towards the input's chroma, then scaled down just enough that no channel of the target
// gamut leaves 0..peak. The matrices are test35's (Rec. 709 to LMS through CIE XYZ), multiplied out; the rows of its
// HLSL matrices are the columns here, so v * M is HLSL's mul(M, v).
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

// x: Rec. 709; peak: the display's peak against the picture's white; highlights, shadows, contrast, purity: 1 is
// neutral; cone: the response exponent (tone slope); a_in, a_out: grey anchors (0.18 and where it lands); wide: fit to
// Rec. 2020 rather than Rec. 709 (a target that holds no negative value takes Rec. 709).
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
            b = b * b * b * (b * (b * 6.0 - 15.0) + 10.0);
            float shaped = pow(ratio, abs(highlights - 1.0));
            g = highlights > 1.0 ? g * mix(1.0, shaped, b) : g / mix(1.0, shaped, b);
        }
        if (shadows != 1.0) {
            float ratio = g / ay;
            float b = g > ay * exp2(-4.0) ? clamp(log2(ratio) / -4.0, 0.0, 1.0) : 1.0;
            b = b * b * b * (b * (b * 6.0 - 15.0) + 10.0);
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
    vec3 k = a_out / (PV_WHITE_LMS * peak);        // the anchor's response
    vec3 n = vec3(contrast * cone) / (1.0 - k);    // the input exponent
    float drive = max(abs(sr.x), max(abs(sr.y), abs(sr.z)));
    vec3 q = sr / drive;
    vec3 resp = vec3(0.0), deficit = vec3(1.0);
    for (int c = 0; c < 3; c++) {
        if (q[c] == 0.0) continue;
        // the response's logarithm, and that of 1 - response, without rounding either away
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

// The game's curve, per channel: ACES (Narkowicz's fit), clamped as the game clamps it.
vec3 scene_aces(vec3 x) { return clamp(x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0); }

// RenoDX's scene mapping for the game (ApplySceneToneMap) at the addon's defaults: mid grey where the game's curve puts
// it, the tone slope of the game's curve at its steepest (1.3355: x V'(x) / V(x) where V'' = 0, x = 0.1203), and
// hue_clip of the game's channel clamp bent in: each channel's place between the smallest and the largest after the
// game's curve, moved back onto the input's range, mixed in by hue_clip, at the input's luminance. x: the scene before
// the game's exposure gain (bloom included); gain: that gain; peak: the peak against the picture's white; wide: fit
// to Rec. 2020. Returns linear Rec. 709 relative to the picture's white.
vec3 scene_psychov(vec3 x, float gain, float peak, float hue_clip, bool wide) {
    const float REF = 1.4827718;   // the game's curve at 0.18, over 0.18 (clamped as the game clamps it)
    if (hue_clip > 0.0) {
        vec3 m = abs(x), r = scene_aces(m);
        float lo = min(r.x, min(r.y, r.z)), range = max(r.x, max(r.y, r.z)) - lo;
        float mlo = min(m.x, min(m.y, m.z)), mhi = max(m.x, max(m.y, m.z));
        vec3 t = mix(vec3(mlo), vec3(mhi), (r - lo) / range);
        t = range == 0.0 ? x : mix(t, -t, lessThan(x, vec3(0.0)));   // the input's sign, +0 counted as +
        vec3 bent = mix(x, t, hue_clip);
        const vec3 Y = vec3(0.2126390059, 0.7151686788, 0.0721923154);
        float oy = dot(x, Y), by = dot(bent, Y);
        if (oy > 0.0 && by > 0.0) x = bent * (oy / by);
    }
    return psychov35(x, peak, 1.0, 1.0, 1.0, 1.0, 1.3355037565264822, 0.18, 0.18 * gain * REF, wide);
}
