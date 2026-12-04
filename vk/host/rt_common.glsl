// Shared by rt_shadow.comp and rt_vis.comp: tracing with alpha-tested cut-outs, and the sky wall.
// The including shader declares: tlas, view_ (view-space positions), wall (3 slots per triangle),
// and a push constant block `pc` with nwall.
layout(set = 1, binding = 0) uniform sampler2D cut_tex[RT_MAX_TEXTURES];
struct CutInfo { uint first_slot, first_index, tex, alpha; }; // alpha: reference | (GREATEREQUAL ? 256 : 0)
layout(set = 1, binding = 1, std430) readonly buffer CutGeoms { CutInfo g[]; } cut; // per geometry of the cut-out BLAS
layout(set = 1, binding = 2, std430) readonly buffer CutUv { vec2 v[]; } uvs;
layout(set = 1, binding = 3, std430) readonly buffer CutIdx { uint v[]; } cut_idx;

// scene: opaque; cut-outs: alpha tested; receivers: blended surfaces, which only tell what a pixel is
const uint MASK_SCENE = 0x01u, MASK_CUTOUT = 0x02u, MASK_RECV = 0x04u, MASK_SURFACE = 0x05u;
#ifndef FOLIAGE_TEXELS
#define FOLIAGE_TEXELS 48.0
#endif
const int MAX_CANDIDATES = 64; // bounded traversal: past it, only hits already committed count
bool g_limit_hit = false;      // some ray of this invocation ran out of candidates

// texture and coordinate of a hit on a cut-out triangle
bool cut_uv(uint geom, uint prim, vec2 bary, out CutInfo c, out vec2 uv) {
    if (geom >= uint(cut.g.length())) return false;
    c = cut.g[geom];
    uvec3 i = uvec3(cut_idx.v[c.first_index + 3u * prim], cut_idx.v[c.first_index + 3u * prim + 1u], cut_idx.v[c.first_index + 3u * prim + 2u]);
    uv = uvs.v[c.first_slot + i.x] * (1.0 - bary.x - bary.y) + uvs.v[c.first_slot + i.y] * bary.x + uvs.v[c.first_slot + i.z] * bary.y;
    return !(any(isnan(uv)) || any(isinf(uv)));
}

// does the candidate triangle pass the game's alpha test at the hit point?
bool opaque_here(uint geom, uint prim, vec2 bary) {
    CutInfo c;
    vec2 uv;
    if (!cut_uv(geom, prim, bary, c, uv)) return false;
    float a = textureLod(cut_tex[nonuniformEXT(c.tex)], uv, 0.0).a * 255.0;
    float ref = float(c.alpha & 255u);
    return (c.alpha & 256u) != 0u ? a >= ref - 0.5 : a > ref + 0.5; // D3D compares 8-bit values
}

// first accepted hit along the ray, -1 if none; `closest`: the nearest one instead of any
float trace(vec3 o, vec3 dir, float tmin, float tmax, uint mask, bool closest) {
    rayQueryEXT q;
    rayQueryInitializeEXT(q, tlas, closest ? gl_RayFlagsNoneEXT : gl_RayFlagsTerminateOnFirstHitEXT, mask, o, tmin, dir, tmax);
    int n = 0;
    while (rayQueryProceedEXT(q)) { // only non-opaque (cut-out) triangles stop here
        if (rayQueryGetIntersectionTypeEXT(q, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
            opaque_here(uint(rayQueryGetIntersectionGeometryIndexEXT(q, false)), uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, false)),
                        rayQueryGetIntersectionBarycentricsEXT(q, false)))
            rayQueryConfirmIntersectionEXT(q);
        if (++n >= MAX_CANDIDATES) { g_limit_hit = true; break; }
    }
    if (rayQueryGetIntersectionTypeEXT(q, true) == gl_RayQueryCommittedIntersectionNoneEXT) return -1.0;
    return rayQueryGetIntersectionTEXT(q, true);
}

// share of a leaf card that is solid around a hit, from a coarse mip level
float leaf_coverage(uint geom, uint prim, vec2 bary) {
    CutInfo c;
    vec2 uv;
    if (!cut_uv(geom, prim, bary, c, uv)) return 0.0;
    ivec2 ts = textureSize(cut_tex[nonuniformEXT(c.tex)], 0);
    float lod = max(log2(float(max(ts.x, ts.y)) / FOLIAGE_TEXELS), 0.0);
    float a = textureLod(cut_tex[nonuniformEXT(c.tex)], uv, lod).a;
    float ref = float(c.alpha & 255u) / 255.0;
    return smoothstep(ref - 0.25, ref + 0.25, a);
}

// How much of the light passes the cut-outs between tmin and tmax (1 = nothing in the way). Not a hard
// alpha test: the alpha of a coarse mip level (about FOLIAGE_TEXELS texels across the texture) is the
// share of the leaf card that is solid there, and the cards' shares multiply. This gives a smooth,
// blotchy shadow instead of the per-pixel dots of single-sample alpha testing. Order independent; needs
// the BLAS geometries to be built with NO_DUPLICATE_ANY_HIT_INVOCATION.
float transmittance(vec3 o, vec3 dir, float tmin, float tmax) {
    float T = 1.0;
    rayQueryEXT q;
    rayQueryInitializeEXT(q, tlas, gl_RayFlagsNoneEXT, MASK_CUTOUT, o, tmin, dir, tmax);
    int n = 0;
    while (rayQueryProceedEXT(q)) { // candidates are never confirmed: the ray visits every card
        if (rayQueryGetIntersectionTypeEXT(q, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            T *= 1.0 - leaf_coverage(uint(rayQueryGetIntersectionGeometryIndexEXT(q, false)),
                                     uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, false)), rayQueryGetIntersectionBarycentricsEXT(q, false));
        }
        if (T < 0.02) break;
        if (++n >= MAX_CANDIDATES) { g_limit_hit = true; break; }
    }
    return T;
}

// does the depth z lie on one of the depth-only wall triangles along this ray?
bool on_wall(vec3 dir, float z) {
    for (uint k = 0u; k < pc.nwall && k < 64u; k++) {
        vec3 a = view_.v[wall.slot[3u * k]].xyz, e1 = view_.v[wall.slot[3u * k + 1u]].xyz - a, e2 = view_.v[wall.slot[3u * k + 2u]].xyz - a;
        vec3 p = cross(dir, e2);
        float det = dot(e1, p);
        if (det == 0.0) continue;
        vec3 s = -a;
        float u = dot(s, p) / det;
        vec3 q = cross(s, e1);
        float v = dot(dir, q) / det, t = dot(e2, q) / det;
        if (u >= -0.001 && v >= -0.001 && u + v <= 1.001 && abs(t - z) <= 0.01 * z) return true;
    }
    return false;
}
