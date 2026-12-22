#version 460
// Air: soft edges by shape, hidden and softened against the scene depth (nothing is written there).
layout(set = 0, binding = 0, std140) uniform LookBlk { vec4 proj0, proj1; } lk;
layout(set = 0, binding = 1) uniform sampler2D depth;
layout(location = 0) in vec2 uv;
layout(location = 1) flat in vec4 col;
layout(location = 2) in float vz;
layout(location = 3) flat in vec4 par; // kind, soft depth range, seed, shape
layout(location = 0) out vec4 out_col;

float h2(vec2 p) { vec3 q = fract(vec3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return fract((q.x + q.y) * q.z); }
float noise(vec2 p) {
    vec2 i = floor(p), f = fract(p); f = f * f * (3.0 - 2.0 * f);
    return mix(mix(h2(i), h2(i + vec2(1, 0)), f.x), mix(h2(i + vec2(0, 1)), h2(i + vec2(1, 1)), f.x), f.y);
}

void main() {
    float a = col.a;
    int kind = int(par.x);
    if (kind == 0) { // billow: a ragged cloud, no rim
        vec2 p = uv * vec2(2.2, 1.6) + par.z * 37.0;
        float n = 0.65 * noise(p) + 0.35 * noise(p * 2.7 + 11.0);
        float r = dot(uv, uv);
        a *= max(0.0, 1.0 - r) * max(0.0, 1.0 - r) * smoothstep(0.10, 0.75, n) * 2.5;
        a = min(a, 0.24);
    } else if (kind == 1) { // leaf: pointed at both ends; a straw: a thin stick
        float w = par.w > 0.5 ? 0.9 : (1.0 - uv.x * uv.x) * (0.9 + 0.25 * uv.x);
        float e = fwidth(uv.y) * 0.7 + 0.02;
        a *= 1.0 - smoothstep(w - e, w + e, abs(uv.y));
    } else if (kind == 2) {
        a *= max(0.0, 1.0 - dot(uv, uv));
    }
    if (a <= 0.002) discard;
    float d = texelFetch(depth, ivec2(gl_FragCoord.xy), 0).r;
    float z = d >= 1.0 ? 1e9 : lk.proj1.y / (d - lk.proj1.x);
    if (z <= 0.0) z = 1e9;
    a *= clamp((z - vz) / par.y, 0.0, 1.0);
    if (a <= 0.002) discard;
    // a little noise against banding in the faint billows
    out_col = vec4(col.rgb + (h2(gl_FragCoord.xy) - 0.5) / 255.0, a);
}
