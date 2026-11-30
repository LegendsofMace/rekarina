#version 450
#extension GL_GOOGLE_include_directive : require
#include "hdr_transfer.glsl"

layout(std140, binding = 0) uniform Support {
    layout(offset = 1440) vec4 white;
    layout(offset = 1504) vec4 output_settings;
};
layout(binding = 1) uniform sampler2D compositor;
layout(std140, binding = 2) uniform Guest {
    layout(offset = 288) vec4 rows[3];
};
layout(location = 0) out vec4 color;

void main() {
    vec3 rgb = texelFetch(compositor, ivec2(gl_FragCoord.xy), 0).rgb;
    float guest_white = dot(rows[0].xyz, vec3(1.0));
    rgb = hdr_eotf(rgb, output_settings.w) * (white.z / guest_white);
    color = vec4(hdr_guest_pq(rgb, rows[0].xyz, rows[1].xyz, rows[2].xyz), 1.0);
}
