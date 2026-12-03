// The game's own scene mapping steps that the hdr_scene_*.frag shaders share (runtime/vk_hdr.c scene_swap): its
// input (the scene's light through its colour matrix plus its bloom), its local exposure and its HDR expansion. Each
// reads the game's uniform block by float index (c).

// The scene's light through the colour matrix (rows m0..m2, each with an offset in .w, clamped to 0..10000) plus the
// bloom, which the game stores as log2 (decoded with bloom_k): the scene before the exposure gain.
vec3 game_scene(vec4 s, vec3 bloom, vec4 m0, vec4 m1, vec4 m2, float bloom_k) {
    vec3 lin = vec3(fma(s.z, m0.z, fma(s.x, m0.x, s.y * m0.y)) + m0.w, fma(s.z, m1.z, fma(s.x, m1.x, s.y * m1.y)) + m1.w,
                    fma(s.z, m2.z, fma(s.x, m2.x, s.y * m2.y)) + m2.w);
    return clamp(lin, 0.0, 10000.0) + exp2(log2(abs(bloom)) * bloom_k);
}

// game_scene with the light (not the bloom) times keep, the share the spotlight leaves (game_spot).
vec3 game_scene_kept(vec4 s, vec3 bloom, vec4 m0, vec4 m1, vec4 m2, float bloom_k, float keep) {
    vec3 lin = vec3(fma(s.z, m0.z, fma(s.x, m0.x, s.y * m0.y)) + m0.w, fma(s.z, m1.z, fma(s.x, m1.x, s.y * m1.y)) + m1.w,
                    fma(s.z, m2.z, fma(s.x, m2.x, s.y * m2.y)) + m2.w);
    return clamp(lin, 0.0, 10000.0) * keep + exp2(log2(abs(bloom)) * bloom_k);
}

// The game's spotlight (the game over screen): the pixel's view-space position from its depth (z = -cam.x / (1 - depth
// cam.w), x and y along the interpolated view ray, ray.xy times -z), its distance to the sphere's centre c.xyz, and the
// share of the scene's light kept there: all of it within the inner radius r.y, falling to 1 - r.z at the outer radius
// r.x and beyond. The game darkens the light by it before the bloom is added (game_scene_kept).
float game_spot(float depth, vec2 ray, vec4 cam, vec4 c, vec4 r) {
    float z = -cam.x / (1.0 - depth * cam.w);
    float d = length(vec3(c.x - z * ray.x, c.y - z * ray.y, c.z - z));
    float f = clamp(max(0.0, r.x - d) / (r.x - r.y), 0.0, 1.0);
    return 1.0 - (1.0 - f) * r.z;
}

// The local exposure: the pixel's log2 luminance (Rec. 709, of the scene after the gain) looked up in a 3D grid over
// the picture (x, y: the pixel; z: that luminance, by p[1].x (offset) and p[2].x (scale)); the grid's mean log
// luminance there (.x / .y; the pixel's own where the cell is empty) sets a target, a gentler slope above p[2].y
// (p[0].x above, p[0].y below), and only what lies outside the dead zone -p[0].z .. p[0].w around the pixel moves it,
// clamped to p[2].z .. p[2].w stops. p: the block's floats 0-11 as three vec4. Returns the factor.
float game_local_exposure(sampler3D grid, vec2 uv, vec3 lit, vec4 p0, vec4 p1, vec4 p2) {
    float l = log2(max(dot(lit, vec3(0.2126, 0.7152, 0.0722)), 0.001));
    vec4 g = texture(grid, vec3(uv, clamp((l - p1.y) * p2.x, 0.0, 1.0)));
    float m = g.y != 0.0 ? fma(g.x / g.y, p1.w, p1.y) : l;
    float v = fma(m - p2.y, m >= p2.y ? p0.x : p0.y, (l - m) * p1.x) + p2.y - l;
    float e = v < -p0.z ? v + p0.z : v > p0.w ? v - p0.w : 0.0;
    return exp2(clamp(e, p2.z, p2.w));
}

// The game's HDR expansion of its ACES picture a (0..1): the BT.601 luminance above the knee k rises to the peak with
// the power pw; each channel keeps its ratio to the luminance, a ratio bent by bend_k as the luminance grows; clamped
// to 0..peak.
vec3 game_expand(vec3 a, float peak, float k, float pw, float bend_k) {
    float l = dot(a, vec3(0.2989, 0.5866, 0.1144)), l2 = l;
    if (l >= k) {
        float w = 1.00000095 - k, t = (l - k) / w, sl = (peak - k) / w;
        l2 = fma(w, sl * t / fma(sl - 1.0, exp2(log2(abs(1.0 - t)) * pw), 1.0), k);
    }
    return clamp((fma(l2 - l, bend_k, 1.0) * (a / (l + 1e-6) - 1.0) + 1.0) * l2, 0.0, peak);
}
