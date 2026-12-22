#version 460
#extension GL_GOOGLE_include_directive : require
// L5: added bushes and trees (fx_flora.h), the game's own models
#include "flora_common.glsl"
layout(set = 0, binding = 0, std430) readonly buffer Vtx { vec4 v[]; } vtx;
layout(set = 0, binding = 1, std430) readonly buffer Inst { vec4 v[]; } inst;
layout(set = 0, binding = 2, std140) uniform LOOK_BLOCK;
layout(location = 0) out vec2 uv;
layout(location = 1) out vec4 lit; // rgb colour, a = how much is left through the fog
void main() {
    vec4 a = vtx.v[2 * gl_VertexIndex], b = vtx.v[2 * gl_VertexIndex + 1], i0 = inst.v[2 * gl_InstanceIndex], i1 = inst.v[2 * gl_InstanceIndex + 1];
    vec3 p = vec3(a.x * i1.x + a.z * i1.y, a.y, a.z * i1.x - a.x * i1.y) * i0.w;
    float T = lk.grass.z, sway = max(a.y, 0.0) * i0.w * (0.006 + 0.005 * sin(T * 1.1 + i1.w) + 0.002 * sin(T * 3.7 + i1.w * 2.0 + a.x));
    p.xz += vec2(0.8, 0.6) * sway;
    p += i0.xyz;
    vec3 P = p.x * lk.wrot[0].xyz + p.y * lk.wrot[1].xyz + p.z * lk.wrot[2].xyz;
    vec4 c = vec4(P.x * pc.p00 + P.z * pc.p20, P.y * pc.p11 + P.z * pc.p21, P.z * pc.p22 + pc.p32, P.z);
    c.xy += vec2(pc.hx, pc.hy) * c.w;
    gl_Position = c;
    uv = vec2(a.w, b.x);
    lit = vec4(pc.light.rgb * i1.z * mix(0.80, 1.0, clamp(a.y / 3.0, 0.0, 1.0)), clamp((pc.fog.a - P.z) * pc.fogy, 0.0, 1.0));
}
