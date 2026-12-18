#version 460
// L4: road strips into a mask: the captured clip-space vertices again, the view depth as the colour
layout(set = 0, binding = 0, std430) readonly buffer Pos { vec4 p[]; } pos;
layout(set = 0, binding = 1, std430) readonly buffer Idx { uint i[]; } idx;
layout(push_constant) uniform PC { uint first_slot; float hx, hy; } pc;
layout(location = 0) out float zv;
void main() {
    vec4 c = pos.p[pc.first_slot + idx.i[gl_VertexIndex]];
    zv = c.w;
    c.xy += vec2(pc.hx, pc.hy) * c.w;
    gl_Position = c;
}
