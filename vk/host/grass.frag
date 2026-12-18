#version 460
// L4: a clump of blades, drawn analytically: five tapering blades with a lean, tinted with the colour of the
// ground at the root (so it follows the game's own lighting, dusk and fog), darker at the foot, lighter at the tip.
layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 gcol;
layout(location = 2) in float seed;
layout(location = 0) out vec4 out_col;

float h1(float x) { return fract(sin(x * 91.3458) * 47453.5453); }

void main() {
    float best = 0.0, shade = 1.0;
    for (int i = 0; i < 5; i++) {
        float f = float(i), r0 = h1(seed * 3.1 + f), r1 = h1(seed * 5.7 + f * 1.9), r2 = h1(seed * 7.3 + f * 2.7);
        float x0 = 0.14 + 0.72 * (f + r0 * 0.7) / 5.0;
        float hgt = 0.62 + 0.38 * r1;
        float lean = (r2 - 0.5) * 0.28;
        float y = uv.y / hgt;
        if (y > 1.0) continue;
        float cx = x0 + lean * y * y;
        float w = 0.085 * (1.0 - y) + 0.012;
        if (abs(uv.x - cx) < w && 0.5 + r0 * 0.5 > best) { best = 0.5 + r0 * 0.5; shade = 0.85 + 0.3 * r2; }
    }
    if (best == 0.0) discard;
    float g = mix(0.38, 1.18, pow(uv.y, 0.75)); // the foot sinks into the ground colour
    vec3 col = gcol * g * shade;
    float l = dot(col, vec3(0.299, 0.587, 0.114));
    col = mix(vec3(l), col, 1.18); // a little more colour than the ground
    out_col = vec4(col, 1.0);
}
