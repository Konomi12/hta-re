#version 450
// Fixed-function emulation (subset used by the game: pretransformed or WVP-transformed
// vertices, diffuse colour, one texture coordinate). Params live in the VS constant block:
// c[0..3] = rows of (World*View*Proj)^T, c[4] = (rhw, has_color, vp_w, vp_h), c[5] = (vp_x, vp_y, 0, 0)
layout(set = 0, binding = 0, std140) uniform VSConst { vec4 c[256]; } vc;
layout(push_constant) uniform VK { layout(offset = 80) vec4 hp; } vk;
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_col;
layout(location = 2) in vec4 in_tc;
layout(location = 0) out vec4 out_d0;
layout(location = 2) out vec4 out_t0;
layout(location = 10) out vec4 out_fog;
void main() {
    vec4 p = vec4(in_pos.xyz, 1.0);
    if (vc.c[4].x > 0.5) {
        // D3D pretransformed: x,y in pixels, z in [0,1], w = rhw
        float w = in_pos.w != 0.0 ? 1.0 / in_pos.w : 1.0;
        vec2 ndc = vec2((in_pos.x - vc.c[5].x) / vc.c[4].z * 2.0 - 1.0, 1.0 - (in_pos.y - vc.c[5].y) / vc.c[4].w * 2.0);
        gl_Position = vec4(ndc * w, in_pos.z * w, w);
    } else {
        gl_Position = vec4(dot(p, vc.c[0]), dot(p, vc.c[1]), dot(p, vc.c[2]), dot(p, vc.c[3]));
    }
    gl_Position.xy += vk.hp.xy * gl_Position.w;
    out_d0 = vc.c[4].y > 0.5 ? in_col : vec4(1.0);
    out_t0 = in_tc;
    out_fog = vec4(1.0);
}
