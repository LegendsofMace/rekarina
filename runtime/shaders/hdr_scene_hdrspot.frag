#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in its own HDR, the permutation with the spotlight: on the game over screen the scene goes
// dark outside a sphere around the hero (runtime/vk_hdr.c scene_swap puts it in place of the translated shader when
// the game is told the display is HDR10). Its main block (CB) is the plain permutation's (shaders/hdr_scene_hdr.frag:
// colour matrix, bloom decode, gain, peak, expansion) with the sphere's centre in floats 20-22 and its outer radius,
// inner radius and strength in floats 24-26; the camera's block (CAM) has the depth's decode in floats 56 and 59. Its
// inputs differ from the other permutations': the view ray at location 0, the texture coordinates at location 1.
// The tone mapper (support hdr.w): 0 the game's (ACES, its expansion), 1 RenoDX's PsychoV (hdr_scene.glsl), as in the
// plain permutation, on the scene the spotlight has darkened. Either is put at the picture's white against the HUD's
// (hdr.x). Bindings are those of the game's translated shader: vk_hdr.c rewrites them from the original's names.
#include "hdr_scene.glsl"
#include "hdr_scene_game.glsl"

layout(location = 0) noperspective in vec4 ray;
layout(location = 1) in vec4 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    vec4 pad[90];
    vec4 hdr;   // byte 1440 (vk_exec_draw.c support_fill): game white / HUD white, peak / game white, hue clip, tone mapper
} support_buffer;
layout(set = 0, binding = 1, std140) uniform CAM { vec4 v[4096]; } cam;
layout(set = 0, binding = 2, std140) uniform CB { vec4 v[4096]; } cb;
layout(set = 0, binding = 3) uniform sampler2D scene_tex;
layout(set = 0, binding = 4) uniform sampler2D bloom_tex;
layout(set = 0, binding = 5) uniform sampler2D depth_tex;

void main() {
    vec4 s = texture(scene_tex, uv.xy);
    float keep = game_spot(texture(depth_tex, uv.xy).x, ray.xy, cam.v[14], cb.v[5], cb.v[6]);
    vec3 x = game_scene_kept(s, texture(bloom_tex, uv.xy).rgb, cb.v[0], cb.v[1], cb.v[2], cb.v[3].y, keep);
    float gain = cb.v[3].z, white = support_buffer.hdr.x > 0.0 ? support_buffer.hdr.x : 1.0;
    float peak = support_buffer.hdr.y > 1.0 ? support_buffer.hdr.y : 1.0;   // PsychoV's: the setting's
    vec3 o = support_buffer.hdr.w > 0.5 ? scene_psychov(x, gain, peak, clamp(support_buffer.hdr.z, 0.0, 1.0), false)
                                        : game_expand(scene_aces(x * gain), cb.v[4].x, cb.v[4].y, cb.v[4].z, cb.v[4].w);
    color = vec4(max(o * white, vec3(0.0)), s.w);
}
