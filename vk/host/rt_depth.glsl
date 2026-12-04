// Depth buffer -> view space, shared by the shadow and ambient occlusion passes. The including shader
// declares depth_tex and a push constant block `pc` with p00 p11 p20 p21 p22 p32 jx jy w h.

float zview(float d) { return pc.p32 / (d - pc.p22); }

// ray direction (z = 1) through pixel (i, j). The host draws half a pixel right/down of D3D, so the
// pixel is the D3D screen position (i, j); with DLSS the raster is also shifted by the jitter.
vec3 ray_dir(ivec2 p) {
    vec2 s = vec2(p) - vec2(pc.jx, pc.jy);
    vec2 ndc = vec2(2.0 * s.x / float(pc.w) - 1.0, 1.0 - 2.0 * s.y / float(pc.h));
    return vec3((ndc.x - pc.p20) / pc.p00, (ndc.y - pc.p21) / pc.p11, 1.0);
}

// view position of the neighbour pixel; false if it is off screen or has no geometry
bool position(ivec2 p, out vec3 v) {
    if (p.x < 0 || p.y < 0 || p.x >= int(pc.w) || p.y >= int(pc.h)) return false;
    float d = texelFetch(depth_tex, p, 0).r;
    if (!(d < 1.0)) return false;
    v = ray_dir(p) * zview(d);
    return true;
}

// difference along one screen axis, taking the side whose depth is closer (never across an edge if one
// side is continuous)
vec3 tangent(ivec2 p, ivec2 step_, vec3 c) {
    vec3 a, b;
    bool ha = position(p + step_, a), hb = position(p - step_, b);
    if (ha && (!hb || abs(a.z - c.z) < abs(c.z - b.z))) return a - c;
    if (hb) return c - b;
    return vec3(0.0);
}

// normal from depth differences, facing the camera; zero if it cannot be told
vec3 depth_normal(ivec2 p, vec3 c) {
    vec3 n = cross(tangent(p, ivec2(1, 0), c), tangent(p, ivec2(0, 1), c));
    float len = length(n);
    if (!(len > 0.0)) return vec3(0.0);
    n /= len;
    return dot(n, c) > 0.0 ? -n : n;
}
