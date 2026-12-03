#version 450
// D3D9 fixed-function vertex processing (subset used by the game).
// VS constant block layout (filled by the host):
//  c[0..3]  columns of World*View*Proj          c[4] = (rhw, has_color, vp_w, vp_h)
//  c[5]     = (vp_x, vp_y, lighting, nlights)    c[6] mat diffuse, c[7] mat ambient, c[8] mat emissive
//  c[9]     global ambient (D3DRS_AMBIENT)       c[10..12] columns of World (3x3 part, for normals)
//  c[13+3i] light i diffuse, c[14+3i] ambient, c[15+3i] = (dir or pos .xyz, type)   i < 8
//  c[37]    = (diffuse src, ambient src, emissive src, 0)  D3DMCS_*: 0 material, 1 colour1
//  c[38+i]  = light i (range, att0, att1, att2)
layout(set = 0, binding = 0, std140) uniform VSConst { vec4 c[46]; } vc;
layout(push_constant) uniform VK { layout(offset = 80) vec4 hp; ivec4 rt; } vk;
// RT geometry capture: rt = (first slot or -1, first gl_VertexIndex, slot count, texcoord for cut-outs or -1)
layout(set = 0, binding = 12, std430) writeonly buffer RTPos { vec4 v[]; } rtpos;
layout(set = 0, binding = 13, std430) writeonly buffer RTUv { vec2 v[]; } rtuv;
layout(set = 0, binding = 10, std140) uniform VSClip { vec4 plane[6]; ivec4 mask; } vclip;
out float gl_ClipDistance[6];
layout(set = 0, binding = 11, std140) uniform VSPrev { vec4 c[4]; } vcp; /* previous frame's WVP columns (motion vectors) */
layout(location = 11) out vec4 out_mvc;
layout(location = 12) out vec4 out_mvp;
layout(location = 13) flat out vec2 out_mvs;
layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_col;
layout(location = 2) in vec4 in_tc;
layout(location = 3) in vec4 in_nrm;
layout(location = 0) out vec4 out_d0;
layout(location = 2) out vec4 out_t0;
layout(location = 10) out vec4 out_fog;
void main() {
    vec4 p = vec4(in_pos.xyz, 1.0);
    if (vc.c[4].x > 0.5) {
        float w = in_pos.w != 0.0 ? 1.0 / in_pos.w : 1.0;
        vec2 ndc = vec2((in_pos.x - vc.c[5].x) / vc.c[4].z * 2.0 - 1.0, 1.0 - (in_pos.y - vc.c[5].y) / vc.c[4].w * 2.0);
        gl_Position = vec4(ndc * w, in_pos.z * w, w);
    } else {
        gl_Position = vec4(dot(p, vc.c[0]), dot(p, vc.c[1]), dot(p, vc.c[2]), dot(p, vc.c[3]));
    }
    {   /* fixed function: clip planes are in world space */
        vec3 wpc = vec3(dot(p, vc.c[10]), dot(p, vc.c[11]), dot(p, vc.c[12]));
        for (int i = 0; i < 6; i++)
            gl_ClipDistance[i] = ((vclip.mask.x >> i) & 1) != 0 && vc.c[4].x < 0.5 ? dot(vclip.plane[i], vec4(wpc, 1.0)) : 1.0;
    }
    if (vk.rt.x >= 0 && vc.c[4].x < 0.5) { // never pre-transformed (rhw) vertices
        uint k = uint(gl_VertexIndex - vk.rt.y);
        uint slot = uint(vk.rt.x) + k;
        if (k < uint(vk.rt.z) && slot < uint(rtpos.v.length())) rtpos.v[slot] = gl_Position;
        if (k < uint(vk.rt.z) && vk.rt.w == 0 && slot < uint(rtuv.v.length())) rtuv.v[slot] = in_tc.xy;
    }
    out_mvc = gl_Position;
    out_mvp = vk.hp.z != 0.0 ? vec4(dot(p, vcp.c[0]), dot(p, vcp.c[1]), dot(p, vcp.c[2]), dot(p, vcp.c[3])) : vec4(0.0);
    out_mvs = vk.hp.zw;
    gl_Position.xy += vk.hp.xy * gl_Position.w;
    bool has_col = vc.c[4].y > 0.5;
    vec4 vcol = has_col ? in_col : vec4(1.0);
    if (vc.c[5].z > 0.5 && vc.c[4].x < 0.5) {
        vec4 md = (vc.c[37].x > 0.5 && has_col) ? in_col : vc.c[6];
        vec4 ma = (vc.c[37].y > 0.5 && has_col) ? in_col : vc.c[7];
        vec4 me = (vc.c[37].z > 0.5 && has_col) ? in_col : vc.c[8];
        vec3 wp = vec3(dot(p, vc.c[10]), dot(p, vc.c[11]), dot(p, vc.c[12]));
        vec3 n = vec3(dot(in_nrm.xyz, vc.c[10].xyz), dot(in_nrm.xyz, vc.c[11].xyz), dot(in_nrm.xyz, vc.c[12].xyz));
        float nl = length(n);
        n = nl > 0.0 ? n / nl : vec3(0.0);
        vec3 diff = vec3(0.0), amb = vc.c[9].rgb;
        int nlights = int(vc.c[5].w);
        for (int i = 0; i < nlights && i < 8; i++) {
            vec4 L = vc.c[15 + 3 * i];
            vec3 dir; float att = 1.0;
            if (L.w > 2.5) { dir = -L.xyz; }                       // D3DLIGHT_DIRECTIONAL = 3
            else {                                                   // point / spot (spot cone ignored)
                vec3 d = L.xyz - wp; float dist = length(d); dir = dist > 0.0 ? d / dist : vec3(0.0, 1.0, 0.0);
                vec4 r = vc.c[38 + i];
                att = dist > r.x ? 0.0 : 1.0 / max(r.y + r.z * dist + r.w * dist * dist, 1e-6);
            }
            diff += vc.c[13 + 3 * i].rgb * max(dot(n, normalize(dir)), 0.0) * att;
            amb += vc.c[14 + 3 * i].rgb * att;
        }
        vcol = vec4(me.rgb + amb * ma.rgb + diff * md.rgb, md.a);
    }
    out_d0 = clamp(vcol, 0.0, 1.0);
    out_t0 = in_tc;
    out_fog = vec4(1.0);
}
