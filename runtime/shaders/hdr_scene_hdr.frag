#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in its own HDR, the permutation without local exposure (runtime/vk_hdr.c scene_swap).
// Bindings 0..3 match the game's translated shader; binding 4 is the host-owned 32x18 eye-adaptation meter SSBO
// (remapped by vk_hdr.c swap_in to max_binding + 1).
layout(location = 0) in vec4 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    vec4 pad[90];
    vec4 p0;   // 1440: peak, game, ui, mapper
    vec4 p1;   // 1456: exposure, highlights, shadows, contrast
    vec4 p2;   // 1472: saturation, 0, 0, 0
    vec4 p3;   // 1488: 0, 0, render_eotf, tone_slope
    vec4 p4;   // 1504: hue_clip, midgray, match_slope, ui_eotf
    vec4 p5;   // 1520: bloom_scale, local_exposure_scale, wide_gamut, 0
} support_buffer;
layout(set = 0, binding = 1, std140) uniform CB { vec4 v[4096]; } cb;
layout(set = 0, binding = 2) uniform sampler2D scene_tex;
layout(set = 0, binding = 3) uniform sampler2D bloom_tex;
layout(set = 0, binding = 4, std430) buffer HdrAdaptationMeter {
    vec4 viewport;
    vec4 anchor;
    uint samples[];
} hdr_meter;

#include "hdr_scene_game.glsl"
#include "hdr_scene.glsl"

void main() {
    vec4 s = texture(scene_tex, uv.xy);
    vec3 x = game_scene(s, texture(bloom_tex, uv.xy).rgb, cb.v[0], cb.v[1], cb.v[2], cb.v[3].y, support_buffer.p5.x);
    float gain = cb.v[3].z;
    vec4 adaptation = hdr_measure(x, gain, gl_FragCoord, support_buffer.p4);
    vec3 o = hdr_scene_map_hdr(x, gain, support_buffer.p0, support_buffer.p1, support_buffer.p2,
                               support_buffer.p3, support_buffer.p4, support_buffer.p5, adaptation, 1.0, cb.v[4]);
    color = vec4(o, s.w);
}
