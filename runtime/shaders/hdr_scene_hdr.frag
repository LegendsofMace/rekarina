#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in its own HDR, the permutation without local exposure (runtime/vk_hdr.c scene_swap puts it
// in place of the translated shader when the game is told the display is HDR10). One uniform block holds it all:
// floats 0-11 the colour matrix, 13 the bloom's decode, 14 the exposure gain, 16 the peak, 17-19 the expansion
// (shaders/hdr_scene_game.glsl); 1.0 is the picture's white. The tone mapper (support hdr.w): 0 the game's (ACES, its
// expansion, with the peak it worked out from the one it was told at start: 3.5 for 1000 nits over a white of 203),
// 1 RenoDX's PsychoV on the scene before the gain (hdr_scene.glsl), at the setting's peak (hdr.y, the peak against the
// picture's white), so a change applies at once. Either is put at the picture's white against the HUD's (hdr.x).
// Bindings are those of the game's translated shader: vk_hdr.c rewrites them from the original's names.
#include "hdr_scene.glsl"
#include "hdr_scene_game.glsl"

layout(location = 0) in vec4 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    vec4 pad[90];
    vec4 hdr;   // byte 1440 (vk_exec_draw.c support_fill): game white / HUD white, peak / game white, hue clip, tone mapper
} support_buffer;
layout(set = 0, binding = 1, std140) uniform CB { vec4 v[4096]; } cb;
layout(set = 0, binding = 2) uniform sampler2D scene_tex;
layout(set = 0, binding = 3) uniform sampler2D bloom_tex;

void main() {
    vec4 s = texture(scene_tex, uv.xy);
    vec3 x = game_scene(s, texture(bloom_tex, uv.xy).rgb, cb.v[0], cb.v[1], cb.v[2], cb.v[3].y);
    float gain = cb.v[3].z, white = support_buffer.hdr.x > 0.0 ? support_buffer.hdr.x : 1.0;
    float peak = support_buffer.hdr.y > 1.0 ? support_buffer.hdr.y : 1.0;   // PsychoV's: the setting's
    vec3 o = support_buffer.hdr.w > 0.5 ? scene_psychov(x, gain, peak, clamp(support_buffer.hdr.z, 0.0, 1.0), false)
                                        : game_expand(scene_aces(x * gain), cb.v[4].x, cb.v[4].y, cb.v[4].z, cb.v[4].w);
    color = vec4(max(o * white, vec3(0.0)), s.w);
}
