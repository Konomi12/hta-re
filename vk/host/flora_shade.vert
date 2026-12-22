#version 460
#extension GL_GOOGLE_include_directive : require
// L5: the soft shade of an added plant on whatever ground is there: a box around it, the depth buffer says where the ground is
#include "flora_common.glsl"
layout(set = 0, binding = 0, std430) readonly buffer Shade { vec4 v[]; } sh;
layout(set = 0, binding = 1, std140) uniform LOOK_BLOCK;
layout(location = 0) flat out vec4 s0;
layout(location = 1) flat out vec4 s1;
void main() {
    s0 = sh.v[2 * gl_InstanceIndex]; s1 = sh.v[2 * gl_InstanceIndex + 1];
    const int ix[36] = int[36](0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5);
    int k = ix[gl_VertexIndex];
    vec3 q = vec3((k & 1) != 0 ? 1.0 : -1.0, (k & 2) != 0 ? 1.0 : -1.0, (k & 4) != 0 ? 1.0 : -1.0);
    float R = s0.w + 0.5 * length(s1.xy);
    vec3 p = s0.xyz + vec3(0.5 * s1.x, 0.0, 0.5 * s1.y) + q * vec3(R, 0.6 * R + 1.5, R);
    vec3 P = p.x * lk.wrot[0].xyz + p.y * lk.wrot[1].xyz + p.z * lk.wrot[2].xyz;
    gl_Position = vec4(P.x * pc.p00 + P.z * pc.p20, P.y * pc.p11 + P.z * pc.p21, P.z * pc.p22 + pc.p32, P.z);
    gl_Position.xy += vec2(pc.hx, pc.hy) * P.z;
}
