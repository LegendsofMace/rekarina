// Signed EOTF and PQ transfer helpers, ported from RenoDX (MIT, Copyright (C) 2025-2026 Carlos Lopez / ShortFuse).
vec3 hdr_signed_pow(vec3 c, float p) {
    vec3 a = pow(abs(c), vec3(p));
    return mix(a, -a, lessThan(c, vec3(0.0)));
}

vec3 hdr_eotf(vec3 c, float mode) {
    if (mode == 0.0) return c;
    vec3 a = abs(c);
    vec3 code = mix(a * 12.92, 1.055 * pow(a, vec3(1.0 / 2.4)) - 0.055, greaterThan(a, vec3(0.0031308)));
    return hdr_signed_pow(mix(code, -code, lessThan(c, vec3(0.0))), mode == 1.0 ? 2.2 : 2.4);
}

vec3 hdr_inverse_eotf(vec3 c, float mode) {
    if (mode == 0.0) return c;
    vec3 code = pow(abs(c), vec3(mode == 1.0 ? 1.0 / 2.2 : 1.0 / 2.4));
    vec3 linear = mix(code / 12.92, pow((code + 0.055) / 1.055, vec3(2.4)), greaterThan(code, vec3(0.04045)));
    return mix(linear, -linear, lessThan(c, vec3(0.0)));
}

vec3 hdr_guest_pq(vec3 rgb, vec3 r, vec3 g, vec3 b) {
    vec3 nits = abs(vec3(fma(rgb.z, r.z, fma(rgb.x, r.x, rgb.y * r.y)),
                         fma(rgb.z, g.z, fma(rgb.x, g.x, rgb.y * g.y)),
                         fma(rgb.z, b.z, fma(rgb.x, b.x, rgb.y * b.y))));
    vec3 y = pow(nits * 0.0001, vec3(0.1593017578125));
    vec3 code = pow(fma(y, vec3(18.8515625), vec3(0.8359375)) / fma(y, vec3(18.6875), vec3(1.0)), vec3(78.84375));
    return mix(code, vec3(0.0), isnan(code));
}
