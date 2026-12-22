#version 460
#extension GL_GOOGLE_include_directive : require
#include "flora_common.glsl"
layout(set = 0, binding = 1, std140) uniform LOOK_BLOCK;
layout(set = 0, binding = 2) uniform sampler2D depth_tex;
layout(location = 0) flat in vec4 s0;
layout(location = 1) flat in vec4 s1;
layout(location = 0) out vec4 o;
void main() {
    float d = texelFetch(depth_tex, ivec2(gl_FragCoord.xy), 0).r;
    if (d >= 1.0) discard;
    float z = pc.p32 / (d - pc.p22);
    vec2 n = vec2(gl_FragCoord.x / pc.w * 2.0 - 1.0, 1.0 - gl_FragCoord.y / pc.h * 2.0) - vec2(pc.hx, pc.hy);
    vec3 P = vec3((n.x - pc.p20) / pc.p00 * z, (n.y - pc.p21) / pc.p11 * z, z);
    vec3 w = vec3(dot(P, lk.wrot[0].xyz), dot(P, lk.wrot[1].xyz), dot(P, lk.wrot[2].xyz)) - s0.xyz;
    // from the foot of the plant to where the sun throws its crown
    float L2 = dot(s1.xy, s1.xy), t = L2 > 1e-4 ? clamp(dot(w.xz, s1.xy) / L2, 0.0, 1.0) : 0.0;
    float r = length(w.xz - s1.xy * t) / (s0.w * mix(0.55, 1.0, t));
    float k = (1.0 - smoothstep(0.15, 1.0, r)) * (1.0 - smoothstep(0.5, 1.0, abs(w.y) / (0.6 * s0.w + 1.5)));
    if (k <= 0.002) discard;
    o = vec4(vec3(1.0 - s1.z * k), 1.0);
}
