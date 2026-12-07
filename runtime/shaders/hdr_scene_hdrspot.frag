#version 450
#extension GL_GOOGLE_include_directive : require
// The game's scene mapping in its own HDR, the Game Over spotlight permutation (runtime/vk_hdr.c scene_swap).
// Bindings 0..5 match the game's translated shader; binding 6 is the host-owned 32x18 eye-adaptation meter SSBO.
layout(location = 0) noperspective in vec4 ray;
layout(location = 1) in vec4 uv;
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
layout(set = 0, binding = 1, std140) uniform CAM { vec4 v[4096]; } cam;
layout(set = 0, binding = 2, std140) uniform CB { vec4 v[4096]; } cb;
layout(set = 0, binding = 3) uniform sampler2D scene_tex;
layout(set = 0, binding = 4) uniform sampler2D bloom_tex;
layout(set = 0, binding = 5) uniform sampler2D depth_tex;
layout(set = 0, binding = 6, std430) buffer HdrAdaptationMeter {
    vec4 viewport;
    vec4 anchor;
    uint samples[];
} hdr_meter;

#include "hdr_scene_game.glsl"
#include "hdr_scene.glsl"

void main() {
    vec4 s = texture(scene_tex, uv.xy);
    float keep = game_spot(texture(depth_tex, uv.xy).x, ray.xy, cam.v[14], cb.v[5], cb.v[6]);
    vec3 x = game_scene_kept(s, texture(bloom_tex, uv.xy).rgb, cb.v[0], cb.v[1], cb.v[2], cb.v[3].y, keep, support_buffer.p5.x);
    float gain = cb.v[3].z;
    vec4 adaptation = hdr_measure(x, gain, gl_FragCoord, support_buffer.p4);
    vec3 o = hdr_scene_map_hdr(x, gain, support_buffer.p0, support_buffer.p1, support_buffer.p2,
                               support_buffer.p3, support_buffer.p4, support_buffer.p5, adaptation, 1.0, cb.v[4]);
    color = vec4(o, s.w);
}
