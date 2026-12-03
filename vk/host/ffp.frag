#version 450
// Texture stage 0 of the D3D9 fixed-function combiner. Push constants (after alpha test/fog):
// colorop, colorarg1, colorarg2, alphaop, alphaarg1, alphaarg2 (D3DTOP_* / D3DTA_*)
layout(set = 0, binding = 2) uniform sampler2D s0;
layout(location = 0) in vec4 in_v0;
layout(location = 2) in vec4 in_t0;
layout(push_constant) uniform PK { int alphaFunc; float alphaRef; int fogOn; float pad; vec4 fogColor;
                                   int cop, ca1, ca2, aop, aa1, aa2, hasTex, pad2; vec4 tfactor; } pk;
layout(location = 0) out vec4 o;
layout(location = 11) in vec4 in_mvc;
layout(location = 12) in vec4 in_mvp;
layout(location = 13) flat in vec2 in_mvs;
layout(location = 1) out vec4 out_mv;   /* DLSS motion vector (only stored when the pass has the MV attachment) */
vec4 arg(int a, vec4 tex) {
    int sel = a & 15; vec4 v;
    if (sel == 2) v = tex; else if (sel == 0 || sel == 1) v = in_v0; else if (sel == 3) v = pk.tfactor; else v = vec4(1.0);
    if ((a & 16) != 0) v = 1.0 - v;          // D3DTA_COMPLEMENT
    if ((a & 32) != 0) v = v.aaaa;           // D3DTA_ALPHAREPLICATE
    return v;
}
vec4 op(int o_, vec4 a, vec4 b) {
    if (o_ == 2) return a; if (o_ == 3) return b;
    if (o_ == 4) return a * b; if (o_ == 5) return a * b * 2.0; if (o_ == 6) return a * b * 4.0;
    if (o_ == 7) return a + b; if (o_ == 8) return a + b - 0.5; if (o_ == 9) return (a + b - 0.5) * 2.0;
    if (o_ == 10) return a - b; if (o_ == 11) return a + b - a * b;
    return a * b;
}
void main() {
    vec4 tex = pk.hasTex != 0 ? texture(s0, in_t0.xy) : vec4(1.0);
    vec4 c = pk.cop == 1 ? in_v0 : op(pk.cop, arg(pk.ca1, tex), arg(pk.ca2, tex));
    float a = pk.aop == 1 ? in_v0.a : op(pk.aop, arg(pk.aa1, tex), arg(pk.aa2, tex)).a;
    vec4 col = clamp(vec4(c.rgb, a), 0.0, 1.0);
    float ar = pk.alphaRef;
    switch (pk.alphaFunc) { case 1: discard; case 2: if (!(col.a < ar)) discard; break; case 3: if (!(col.a == ar)) discard; break;
        case 4: if (!(col.a <= ar)) discard; break; case 5: if (!(col.a > ar)) discard; break; case 6: if (!(col.a != ar)) discard; break;
        case 7: if (!(col.a >= ar)) discard; break; default: break; }
    o = col;
    out_mv = in_mvs.x == 0.0 ? vec4(60000.0) : vec4((in_mvp.xy / in_mvp.w - in_mvc.xy / in_mvc.w) * in_mvs, 0.0, 0.0);
}
