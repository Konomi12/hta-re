#version 460
// Air: dust billows, dead leaves, motes and birds around the camera. No state: every place is hash(index) + time,
// wrapped in a box anchored in the world, so nothing moves with the camera and nothing pops (faded at the box edges).
layout(set = 0, binding = 0, std140) uniform LookBlk {
    vec4 proj0, proj1, sun, up, nrm, nrm2;
    vec4 head, head_col, hpos[2], hdir[2], hcos, vcen, vax[3];
    vec4 sky;
    vec4 wrot[3];
    vec4 grass;
    vec4 cam;
} lk;
layout(set = 0, binding = 1) uniform sampler2D depth;
layout(push_constant) uniform PC { float hx, hy, time, strength; uint kind; } pc; // kind: 0 dust, 1 leaves, 2 motes, 3 birds
layout(location = 0) out vec2 uv;                   // across the sprite, -1..1
layout(location = 1) flat out vec4 col;             // rgb, opacity
layout(location = 2) out float vz;                  // view depth
layout(location = 3) flat out vec4 par;             // kind, soft depth range, seed, shape

const vec2 quad[6] = vec2[6](vec2(-1, -1), vec2(1, -1), vec2(1, 1), vec2(-1, -1), vec2(1, 1), vec2(-1, 1));
const vec2 wdir = vec2(0.8, 0.6); // wind over the world, as the grass leans

uint pcg(uint v) { v = v * 747796405u + 2891336453u; v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u; return (v >> 22u) ^ v; }
vec4 hash4(uint i) { uint a = pcg(i), b = pcg(a), c = pcg(b), d = pcg(c); return vec4(a, b, c, d) * (1.0 / 4294967295.0); }
vec3 to_view(vec3 w) { return lk.wrot[0].xyz * w.x + lk.wrot[1].xyz * w.y + lk.wrot[2].xyz * w.z; }
vec4 project(vec3 P) {
    vec4 c = vec4(P.x * lk.proj0.x + P.z * lk.proj0.z, P.y * lk.proj0.y + P.z * lk.proj0.w, P.z * lk.proj1.x + lk.proj1.y, P.z);
    c.xy += vec2(pc.hx, pc.hy) * c.w;
    return c;
}
// gusts travel with the wind: 0 calm .. 1
float gust(vec2 wp, float t) {
    float s = t - dot(wp, wdir) / 9.0;
    return smoothstep(0.34, 0.86, 0.5 + 0.27 * sin(s * 0.37) + 0.20 * sin(s * 0.151 + 1.7) + 0.10 * sin(s * 1.13 + wp.x * 0.05));
}
// height of the ground under a column (both relative to the camera), from what the depth buffer shows along the way to it
float ground(vec2 xz) {
    float y = -4.5;
    for (int i = 0; i < 3; i++) {
        vec3 v = to_view(vec3(xz.x, y, xz.y));
        if (v.z < 1.0) break;
        vec4 c = project(v);
        vec2 s = clamp(vec2(c.x, -c.y) / c.w * 0.5 + 0.5, 0.0, 0.999);
        float d = texelFetch(depth, ivec2(s * lk.proj1.zw), 0).r;
        if (d >= 1.0) break;
        float z = lk.proj1.y / (d - lk.proj1.x);
        if (z <= 0.0 || z > 600.0) break; // the sky
        vec3 hit = v * (z / v.z);
        vec3 w = vec3(dot(hit, lk.wrot[0].xyz), dot(hit, lk.wrot[1].xyz), dot(hit, lk.wrot[2].xyz));
        float miss = length(w.xz - xz), l = length(xz);
        // seen past the column: it is in the air, go down (flat ground is then found at once). Something in front of it
        // only counts when it stands about where the column does
        if (z > v.z && w.y < y) y = max(w.y, -40.0);
        else y = mix(y, clamp(w.y, -40.0, 8.0), 1.0 - smoothstep(2.0 + 0.1 * l, 8.0 + 0.5 * l, miss));
    }
    return y;
}

void main() {
    uint id = uint(gl_InstanceIndex);
    vec4 a = hash4(id * 4u + pc.kind * 100003u), b = hash4(id * 4u + 1u + pc.kind * 100003u);
    vec3 camw = -vec3(dot(lk.cam.xyz, lk.wrot[0].xyz), dot(lk.cam.xyz, lk.wrot[1].xyz), dot(lk.cam.xyz, lk.wrot[2].xyz));
    float t = pc.time, day = lk.sun.w, light = mix(0.12, 1.0, day);
    vec2 q = quad[gl_VertexIndex % 6];
    uv = q; col = vec4(0); vz = 0.0; par = vec4(float(pc.kind), 1.0, b.w, 0.0);
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
    vec3 P;

    if (pc.kind == 0u) { // dust: large soft billows low over the ground
        const float R = 90.0;
        vec2 wp = a.xy * 2.0 * R + wdir * (t * (1.9 + 0.7 * a.z));
        vec2 rel = mod(wp - camw.xz, 2.0 * R) - R;
        float l = length(rel);
        float g = gust(camw.xz + rel, t);
        float fade = (1.0 - smoothstep(R - 22.0, R, l)) * smoothstep(5.0, 16.0, l) * g;
        if (fade <= 0.004) return;
        float hw = 2.0 + 3.0 * a.w * a.w + 1.0 * g, hh = hw * (0.30 + 0.16 * b.x);
        vec3 C = to_view(vec3(rel.x, ground(rel) + hh * (0.55 + 0.5 * b.y), rel.y));
        vec3 right = normalize(cross(lk.up.xyz, C)), upb = normalize(cross(C, right));
        P = C + right * (q.x * hw) + upb * (q.y * hh);
        float fwd = pow(max(dot(normalize(C), lk.sun.xyz), 0.0), 4.0) * day;
        vec3 c = mix(vec3(0.66, 0.55, 0.39), vec3(0.76, 0.65, 0.47), b.z) * light * (1.0 + 0.22 * fwd);
        col = vec4(c, min(0.26, (0.17 + 0.05 * b.z) * pc.strength) * fade * smoothstep(4.0, 12.0, length(C)));
        par.y = 0.4 + 0.3 * hw;
    } else if (pc.kind == 1u) { // dead leaves and bits of dry grass, tumbling
        float R = a.w * 7.0 - floor(a.w * 7.0) < 0.4 ? 17.0 : 35.0; // more of them close by, where they can be seen
        // the wind they ride swells and drops; a.z: how light this one is
        float run = t * (2.4 + 1.4 * a.z) + 2.6 * sin(t * 0.37) + 1.9 * sin(t * 0.151 + 1.7);
        vec2 wp = a.xy * 2.0 * R + wdir * run + vec2(-wdir.y, wdir.x) * (1.1 * sin(t * (0.5 + b.x) + a.w * 6.28));
        vec2 rel = mod(wp - camw.xz, 2.0 * R) - R;
        float l = length(rel);
        float g = gust(camw.xz + rel, t);
        float fade = (1.0 - smoothstep(R - 7.0, R, l)) * smoothstep(0.0, 0.2, 0.36 + 0.9 * g - a.w);
        if (fade <= 0.004) return;
        float bob = sin(t * (1.7 + 2.0 * b.y) + b.z * 6.28);
        float h = 0.06 + (0.15 + 1.9 * b.w * b.w * b.w) * (0.25 + g) * (0.75 + 0.25 * bob);
        vec3 C = to_view(vec3(rel.x, ground(rel) + h, rel.y));
        if (C.z < 0.4) return;
        float spin = t * (2.0 + 6.0 * b.x) + a.w * 40.0, yaw = b.y * 6.28 + t * (b.z - 0.5) * 3.0;
        vec3 e1 = vec3(cos(yaw), 0.0, sin(yaw)), side = vec3(-e1.z, 0.0, e1.x);
        vec3 e2 = side * cos(spin) + vec3(0, 1, 0) * sin(spin);
        e1 = normalize(e1 + vec3(0, 0.6 * sin(spin * 0.7 + b.w * 6.28), 0));
        bool straw = a.z > 0.62;
        float len = 0.5 * (straw ? 0.12 + 0.09 * b.z : 0.09 + 0.07 * b.z), wid = straw ? len * 0.13 : len * (0.45 + 0.25 * b.x);
        // never thinner than a pixel: fainter instead
        float px = C.z / (lk.proj0.y * 0.5 * lk.proj1.w);
        float w2 = max(wid, 0.8 * px), l2 = max(len, 1.3 * px);
        float cover = sqrt(wid * len / (w2 * l2));
        P = C + to_view(e1) * (q.x * l2) + to_view(e2) * (q.y * w2);
        vec3 n = to_view(normalize(cross(e1, e2)));
        float lit = 0.55 + 0.55 * abs(dot(n, lk.sun.xyz));
        vec3 c = b.w < 0.4 ? vec3(0.34, 0.22, 0.10) : b.w < 0.75 ? vec3(0.62, 0.45, 0.17) : vec3(0.48, 0.31, 0.12);
        if (straw) c = mix(vec3(0.60, 0.50, 0.27), vec3(0.72, 0.63, 0.40), b.y);
        col = vec4(c * light * lit, fade * min(1.0, cover) * smoothstep(0.6, 2.0, C.z) * 0.95);
        par.y = 0.12; par.w = straw ? 1.0 : 0.0;
    } else if (pc.kind == 2u) { // motes and pollen
        const vec3 box = vec3(40.0, 14.0, 40.0);
        vec3 wp = a.xyz * box + vec3(wdir.x, 0.0, wdir.y) * (t * 0.55) + 0.45 * sin(t * (0.3 + 0.5 * b.xyz) + b.yzx * 6.28) + vec3(0, 0.05 * t * (a.w - 0.5), 0);
        vec3 rel = mod(wp - camw, box) - 0.5 * box;
        vec3 C = to_view(rel);
        float l = length(C);
        float edge = (1.0 - smoothstep(15.0, 20.0, length(rel.xz))) * (1.0 - smoothstep(5.0, 7.0, abs(rel.y)));
        float fade = edge * smoothstep(1.5, 3.5, l) * smoothstep(0.15, 0.5, day);
        if (C.z < 0.5 || fade <= 0.004) return;
        float px = C.z / (lk.proj0.y * 0.5 * lk.proj1.w);
        float r = 0.006 + 0.008 * b.w, r2 = max(r, 1.6 * px);
        P = C + vec3(q * r2, 0.0);
        float fwd = pow(max(dot(C / l, lk.sun.xyz), 0.0), 6.0);
        float tw = 0.7 + 0.3 * sin(t * (1.0 + 2.0 * a.w) + b.x * 6.28);
        col = vec4(vec3(0.90, 0.82, 0.60) * light * (1.0 + 0.1 * fwd), min(0.5, (0.24 + 0.22 * fwd) * pc.strength) * tw * fade * min(1.0, 0.35 + r / r2));
        par.y = 0.2;
    } else { // birds: loose flocks circling far and high
        uint f = id / 14u, k = id % 14u;
        vec4 F = hash4(7777u + f * 31u), G = hash4(9999u + f * 31u);
        uint n = 6u + uint(F.w * 8.99);
        if (k >= n) return;
        const float W = 760.0, H = 45.0;
        vec2 wp = F.xy * W + vec2(cos(G.x * 6.28), sin(G.x * 6.28)) * (t * 3.5);
        vec2 rel = mod(wp - camw.xz, W) - 0.5 * W;
        float yr = 52.0 + mod(F.z * H - camw.y, H);
        float d = length(rel);
        float there = smoothstep(150.0, 190.0, d) * (1.0 - smoothstep(350.0, 378.0, d)) * smoothstep(52.0, 57.0, yr) * (1.0 - smoothstep(92.0, 97.0, yr))
                    * smoothstep(-0.45, -0.15, sin(t * 0.021 + float(f) * 3.4 + 0.9)) * smoothstep(0.15, 0.5, day);
        if (there <= 0.004) return;
        float turn = G.y < 0.5 ? -1.0 : 1.0, rad = 22.0 + 18.0 * G.z + 14.0 * (a.x - 0.5);
        float ang = turn * t * (8.0 / (30.0 + 18.0 * G.z)) + G.w * 6.28 + (a.y - 0.5) * 2.4 + 0.12 * sin(t * (0.4 + 0.3 * b.x) + b.y * 6.28);
        vec3 C = vec3(rel.x + rad * cos(ang), yr + 7.0 * (a.z - 0.5) + 1.5 * sin(t * 0.5 + b.z * 6.28), rel.y + rad * sin(ang));
        vec3 fw = turn * vec3(-sin(ang), 0.0, cos(ang)), rt = normalize(cross(fw, vec3(0, 1, 0)));
        vec3 upw = normalize(vec3(0, 1, 0) + rt * dot(rt, -vec3(cos(ang), 0.0, sin(ang))) * 0.45); // banked into the circle
        // body and two wings of two parts; x along the body, y out along the wing 0 .. 1
        const vec2 body[6] = vec2[6](vec2(0.55, 0.0), vec2(0.0, 0.11), vec2(-0.55, 0.0), vec2(0.55, 0.0), vec2(-0.55, 0.0), vec2(0.0, -0.11));
        const vec2 wing[9] = vec2[9](vec2(0.24, 0.0), vec2(-0.22, 0.0), vec2(0.22, 0.48), vec2(0.22, 0.48), vec2(-0.22, 0.0), vec2(-0.18, 0.48),
                                     vec2(0.22, 0.48), vec2(-0.18, 0.48), vec2(-0.16, 1.0));
        float s = 1.25 + 0.4 * b.w;
        float amp = mix(0.08, 0.75, smoothstep(-0.3, 0.5, sin(t * (0.45 + 0.2 * b.x) + a.w * 6.28))); // flap and glide
        float ph = t * (7.0 + 2.5 * b.y) + a.w * 30.0;
        vec3 L;
        if (gl_VertexIndex < 6) L = vec3(body[gl_VertexIndex].x, 0.0, body[gl_VertexIndex].y);
        else {
            int i = gl_VertexIndex - 6;
            vec2 v = wing[i % 9];
            float mid = sin(ph) * amp * 0.45, tip = mid + sin(ph - 0.9) * amp * 0.55;
            float y = v.y > 0.9 ? tip : v.y > 0.2 ? mid : 0.0;
            L = vec3(v.x, y + 0.06, (i < 9 ? 1.0 : -1.0) * v.y);
        }
        P = to_view(C + (fw * L.x + upw * L.y + rt * L.z) * s);
        // seen level, the thin wings would break into dashes: the back edge hangs a pixel lower
        if (L.x < 0.0) P -= lk.up.xyz * (1.4 * P.z / (lk.proj0.y * 0.5 * lk.proj1.w));
        float haze = smoothstep(150.0, 440.0, d);
        col = vec4(mix(vec3(0.085, 0.072, 0.062), vec3(0.42, 0.40, 0.38), 0.5 * haze) * light, there * (0.92 - 0.2 * haze));
        uv = vec2(0); par.y = 1.0;
    }
    vz = P.z;
    gl_Position = project(P);
}
