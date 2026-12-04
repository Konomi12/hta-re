// the sky: no geometry, or a depth on the game's depth-only wall (analytic test, as rt_common's on_wall)
bool is_sky(vec3 dir, float z) {
    if (z >= 9.0e4) return true;
    if (z < 500.0) return false;
    if (pc.nwall == 0u) return z > 1000.0; // without ray tracing no wall was captured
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
