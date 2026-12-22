#version 460
// L4: one blade = a bent, tapering strip of three segments (15 vertices), in view space.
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
layout(location = 0) out vec3 col;

float h1(float x) { return fract(sin(x * 91.3458) * 47453.5453); }

void main() {
    uint b = uint(gl_InstanceIndex);
    if (b >= pc.maxinst) { gl_Position = vec4(2.0, 2.0, 2.0, 1.0); col = vec3(0); return; }
    vec4 a = inst.v[2u * b], c = inst.v[2u * b + 1u];
    float kind = floor(a.w); // see fx_grass_gen.comp: 0 grass, 1 dry, 2 dead stalk, 3 broad-leaved weed, 4 flattened
    a.w -= kind;
    // strip rows 0..2 have two points, row 3 is the tip
    const int row[15] = int[15](0, 0, 1, 1, 0, 1, 1, 1, 2, 2, 1, 2, 2, 2, 3);
    const int sid[15] = int[15](-1, 1, -1, -1, 1, 1, -1, 1, -1, -1, 1, 1, -1, 1, 0);
    float t = float(row[gl_VertexIndex]) / 3.0, sd = float(sid[gl_VertexIndex]);
    float r1 = h1(a.w * 7.13 + 0.17), r2 = h1(a.w * 3.71 + 0.53), r3 = h1(a.w * 11.9 + 0.31);
    float yaw = a.w * 6.2831853;
    vec3 e1 = lk.wrot[0].xyz, e2 = lk.wrot[2].xyz, up = lk.up.xyz;
    vec3 dir = e1 * cos(yaw) + e2 * sin(yaw);
    float d = length(a.xyz);
    float H = lk.grass.y * c.w;
    // wind: slow gusts over the world plus a quick flutter; the root stands still
    vec3 rel = a.xyz - lk.cam.xyz;
    vec2 wp = vec2(dot(rel, e1), dot(rel, e2));
    float T = lk.grass.z;
    float gust = 0.5 + 0.5 * sin(T * 0.9 + wp.x * 0.11 + wp.y * 0.07 + 1.5 * sin(wp.y * 0.05 + T * 0.23));
    float flut = sin(T * 3.1 + wp.x * 0.9 + a.w * 6.28) * 0.35;
    vec3 wind = (e1 * 0.8 + e2 * 0.6) * (0.06 + 0.16 * gust + 0.05 * flut);
    float lean = kind == 2.0 ? 0.05 + 0.18 * r1 : kind == 3.0 ? 0.95 + 0.5 * r1 : kind == 4.0 ? 1.3 + 0.7 * r1 : kind == 1.0 ? 0.35 + 0.80 * r1 : 0.25 + 0.75 * r1;
    if (kind == 4.0) H *= 0.75;
    float rise = kind == 4.0 ? 0.30 : 1.0;
    vec3 P = a.xyz + up * (H * t * rise * (1.0 - 0.22 * min(lean, 1.2) * t)) + (dir * lean + wind) * (H * t * t);
    // width: grows with distance as the blades get fewer, never under a pixel
    float W = 0.0080 * sqrt(clamp(c.w, 0.5, 2.0)) * (0.75 + 0.5 * r2) * pow(max(d, 8.0) / 8.0, 0.85);
    W = max(W, 0.55 * d / (pc.p11 * 0.5 * lk.proj1.w));
    vec3 flat_ = cross(up, dir), scr = normalize(cross(up, a.xyz));
    if (dot(flat_, scr) < 0.0) flat_ = -flat_;
    vec3 side = normalize(mix(flat_, scr, 0.55)); // half turned to the camera: no blade vanishes edge-on
    float prof = 1.0 - 0.75 * t * t;
    if (kind == 2.0) prof = t < 0.5 ? 0.45 : 0.95;         // the seed head
    if (kind == 3.0) prof = t < 0.2 ? 0.7 : t < 0.5 ? 3.0 : 2.6; // a leaf
    P += side * (sd * W * prof);
    vec4 clip = vec4(P.x * pc.p00 + P.z * pc.p20, P.y * pc.p11 + P.z * pc.p21, P.z * pc.p22 + pc.p32, P.z);
    clip.xy += vec2(pc.hx, pc.hy) * clip.w;
    gl_Position = clip;
    // colour: the ground's, dark at the foot, light and a little greener or drier at the tip
    float far = smoothstep(0.5, 1.0, d / lk.grass.w);
    vec3 tint = r3 > 0.86 ? vec3(1.22, 1.08, 0.80) : mix(vec3(0.93, 1.03, 0.82), vec3(1.05, 1.07, 0.86), r2);
    if (kind == 1.0) tint = mix(vec3(1.14, 1.05, 0.78), vec3(1.30, 1.17, 0.90), r2);
    if (kind == 2.0) tint = t > 0.5 ? vec3(0.88, 0.74, 0.58) : vec3(1.02, 0.90, 0.68);
    if (kind == 3.0) tint = r3 > 0.85 ? vec3(1.00, 0.86, 0.66) : vec3(0.80, 0.93, 0.70);
    if (kind == 4.0) tint = vec3(1.18, 1.08, 0.80);
    float shade = mix(mix(0.98, 0.70, smoothstep(0.35, 0.95, c.w)), 1.22, t) * /* short, sparse blades have no dark foot */ (0.86 + 0.28 * r1);
    col = c.rgb * mix(vec3(shade) * tint, vec3(1.0), far * 0.6);
}
