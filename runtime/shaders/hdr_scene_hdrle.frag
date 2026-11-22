#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in its own HDR, the permutation with local exposure (runtime/vk_hdr.c scene_swap puts it in
// place of the translated shader when the game is told the display is HDR10). The main block (CB) holds the colour
// matrix (floats 0-11), the bloom's decode (13), the exposure gain (14), the peak (16) and the expansion (17-19); the
// local exposure's block (LE) floats 0-11 and its grid (shaders/hdr_scene_game.glsl); 1.0 is the picture's white. The
// tone mapper (support hdr.w): 0 the game's (local exposure, ACES, its expansion at the peak it worked out at start),
// 1 RenoDX's PsychoV on the scene before the gain, without the local exposure, as RenoDX's addon has it
// (hdr_scene.glsl), at the setting's peak (hdr.y), so a change applies at once. Either is put at the picture's white
// against the HUD's (hdr.x).
// Bindings are those of the game's translated shader: vk_hdr.c rewrites them from the original's names.
#include "hdr_scene.glsl"
#include "hdr_scene_game.glsl"

layout(location = 0) in vec4 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0, std140) uniform SupportBuffer {
    vec4 pad[90];
    vec4 hdr;   // byte 1440 (vk_exec_draw.c support_fill): game white / HUD white, peak / game white, hue clip, tone mapper
} support_buffer;
layout(set = 0, binding = 1, std140) uniform LE { vec4 v[4096]; } le;
layout(set = 0, binding = 2, std140) uniform CB { vec4 v[4096]; } cb;
layout(set = 0, binding = 3) uniform sampler2D scene_tex;
layout(set = 0, binding = 4) uniform sampler2D bloom_tex;
layout(set = 0, binding = 5) uniform sampler3D grid_tex;

void main() {
    vec4 s = texture(scene_tex, uv.xy);
    vec3 x = game_scene(s, texture(bloom_tex, uv.xy).rgb, cb.v[0], cb.v[1], cb.v[2], cb.v[3].y);
    float gain = cb.v[3].z, white = support_buffer.hdr.x > 0.0 ? support_buffer.hdr.x : 1.0;
    float peak = support_buffer.hdr.y > 1.0 ? support_buffer.hdr.y : 1.0;   // PsychoV's: the setting's
    vec3 o;
    if (support_buffer.hdr.w > 0.5) {
        o = scene_psychov(x, gain, peak, clamp(support_buffer.hdr.z, 0.0, 1.0), false);
    } else {
        vec3 lit = x * gain;
        lit *= game_local_exposure(grid_tex, uv.xy, lit, le.v[0], le.v[1], le.v[2]);
        o = game_expand(scene_aces(lit), cb.v[4].x, cb.v[4].y, cb.v[4].z, cb.v[4].w);
    }
    color = vec4(max(o * white, vec3(0.0)), s.w);
}
