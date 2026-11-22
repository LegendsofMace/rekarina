#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in SDR, the permutation without local exposure (runtime/vk_hdr.c scene_swap puts it in place
// of the translated shader only with REKARINA_SDR_TONEMAP=psychov). One uniform block holds the colour matrix (floats
// 0-11), the bloom's decode (13) and the exposure gain (14) (shaders/hdr_scene_game.glsl). The game's: ACES clamped
// to 0..1. Here: RenoDX's PsychoV fitted to the SDR range (peak = the picture's white, Rec. 709) on the scene before the
// gain, as RenoDX's addon has it for SDR (hdr_scene.glsl).
// Bindings are those of the game's translated shader: vk_hdr.c rewrites them from the original's names.
#include "hdr_scene.glsl"
#include "hdr_scene_game.glsl"

layout(location = 0) in vec4 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    vec4 pad[90];
    vec4 hdr;   // byte 1440 (vk_exec_draw.c support_fill): not filled while HDR is off
} support_buffer;
layout(set = 0, binding = 1, std140) uniform CB { vec4 v[4096]; } cb;
layout(set = 0, binding = 2) uniform sampler2D scene_tex;
layout(set = 0, binding = 3) uniform sampler2D bloom_tex;

void main() {
    vec4 s = texture(scene_tex, uv.xy);
    vec3 x = game_scene(s, texture(bloom_tex, uv.xy).rgb, cb.v[0], cb.v[1], cb.v[2], cb.v[3].y);
    color = vec4(clamp(scene_psychov(x, cb.v[3].z, 1.0, 0.5, false), 0.0, 1.0), s.w);
}
