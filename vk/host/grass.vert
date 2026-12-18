#version 460
// L4: one blade card = two crossed quads (12 vertices); the blades themselves are drawn by the fragment shader.
layout(set = 0, binding = 0, std430) readonly buffer Inst { vec4 v[]; } inst;
layout(set = 0, binding = 1, std140) uniform LookBlk {
    vec4 proj0, proj1, sun, up, nrm, nrm2;
    vec4 head, head_col, hpos[2], hdir[2], hcos, vcen, vax[3];
    vec4 sky;
    vec4 wrot[3];
    vec4 grass;
    vec4 cam;
} lk;
layout(push_constant) uniform PC { float p00, p11, p20, p21, p22, p32, hx, hy; uint maxinst; } pc;
layout(location = 0) out vec2 uv;
layout(location = 1) out vec3 gcol;
layout(location = 2) out float seed;

void main() {
    uint card = uint(gl_InstanceIndex);
    if (card >= pc.maxinst) { gl_Position = vec4(2.0, 2.0, 2.0, 1.0); uv = vec2(0); gcol = vec3(0); seed = 0.0; return; }
    vec4 a = inst.v[2u * card], b = inst.v[2u * card + 1u];
    uint quad = uint(gl_VertexIndex) / 6u, c = uint(gl_VertexIndex) % 6u;
    vec2 corner = c == 0u ? vec2(0, 0) : c == 1u ? vec2(1, 0) : c == 2u ? vec2(1, 1) : c == 3u ? vec2(0, 0) : c == 4u ? vec2(1, 1) : vec2(0, 1);
    float yaw = a.w + float(quad) * 1.5707963;
    vec3 e1 = lk.wrot[0].xyz, e2 = lk.wrot[2].xyz, upv = lk.up.xyz;
    vec3 right = e1 * cos(yaw) + e2 * sin(yaw);
    float size = lk.grass.y * b.w;
    float width = 0.95 * size, height = 0.8 * size;
    // sway: a gust moving over the world; only the top moves
    vec3 rel = a.xyz - lk.cam.xyz;
    vec3 wp = vec3(dot(rel, e1), 0.0, dot(rel, e2));
    float ph = lk.grass.z * 1.6 + wp.x * 0.35 + wp.z * 0.27 + a.w;
    float sway = (sin(ph) * 0.6 + sin(ph * 2.3 + 1.3) * 0.25) * 0.10 * height * corner.y * corner.y;
    vec3 P = a.xyz + right * ((corner.x - 0.5) * width) + upv * (corner.y * height) + (e1 * 0.8 + e2 * 0.6) * sway;
    vec4 clip = vec4(P.x * pc.p00 + P.z * pc.p20, P.y * pc.p11 + P.z * pc.p21, P.z * pc.p22 + pc.p32, P.z);
    clip.xy += vec2(pc.hx, pc.hy) * clip.w;
    gl_Position = clip;
    uv = corner;
    gcol = b.rgb;
    seed = a.w;
}
