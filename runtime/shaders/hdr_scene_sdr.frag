#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in SDR, the permutation without local exposure (runtime/vk_hdr.c scene_swap).
// Supports live SDR tonemapper switching (Game ACES / RenoDX PsychoV35), grading, bloom, and eye adaptation.
layout(location = 0) in vec4 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    vec4 pad[90];
    vec4 p0;
    vec4 p1;
    vec4 p2;
    vec4 p3;
    vec4 p4;
    vec4 p5;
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
    vec3 o = hdr_scene_map_sdr(x, gain, support_buffer.p0, support_buffer.p1, support_buffer.p2,
                               support_buffer.p3, support_buffer.p4, adaptation, 1.0);
    color = vec4(o, s.w);
}
