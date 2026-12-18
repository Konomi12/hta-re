// Per-pixel relief from a normal map (L1). Included into a translated pixel shader by tools/look_variant.py;
// returns a factor for the colour the game's own lighting produced: the ratio of the light the detailed
// normal receives to what the geometric normal receives, so the vertex colours stay the base.
layout(set = 0, binding = 14) uniform sampler2D s_nrm;
layout(set = 0, binding = 15, std140) uniform LookBlk {
    vec4 proj0, proj1, sun, up, nrm, nrm2;
} lk;

vec3 look_viewpos(vec2 frag, float zd) {
    float zv = lk.proj1.y / (zd - lk.proj1.x);
    float xn = 2.0 * frag.x / lk.proj1.z - 1.0;
    float yn = 1.0 - 2.0 * frag.y / lk.proj1.w;
    return vec3((xn - lk.proj0.z) * zv / lk.proj0.x, (yn - lk.proj0.w) * zv / lk.proj0.y, zv);
}

float look_relief(vec2 uv) {
    vec3 P = look_viewpos(gl_FragCoord.xy, gl_FragCoord.z);
    float fade = 1.0 - smoothstep(0.55 * lk.up.w, lk.up.w, P.z);
    float S = lk.nrm.x * fade;
    vec3 dp1 = dFdx(P), dp2 = dFdy(P);
    vec3 Ng = cross(dp1, dp2);
    float nl = dot(Ng, Ng);
    // a screen-space edge (depth discontinuity): the derivatives are meaningless there
    if (S <= 0.001 || nl < 1e-12 || P.z < 0.2 || dot(dp1, dp1) > 0.0025 * P.z * P.z || dot(dp2, dp2) > 0.0025 * P.z * P.z) return 1.0;
    Ng *= inversesqrt(nl);
    if (dot(Ng, P) > 0.0) Ng = -Ng; // facing the camera
    vec2 duv1 = dFdx(uv), duv2 = dFdy(uv);
    vec3 dp2p = cross(dp2, Ng), dp1p = cross(Ng, dp1);
    vec3 T = dp2p * duv1.x + dp1p * duv2.x;
    vec3 B = dp2p * duv1.y + dp1p * duv2.y;
    float im = max(dot(T, T), dot(B, B));
    if (im < 1e-24) return 1.0;
    im = inversesqrt(im);
    vec3 t = texture(s_nrm, uv).xyz * 2.0 - 1.0;
    t.xy *= S * lk.nrm2.z;
    vec3 Nd = normalize(mat3(T * im, B * im, Ng) * t);
    vec3 L = lk.sun.xyz;
    float day = lk.sun.w;
    float a = lk.nrm.y;
    float sun_d = a + lk.nrm.z * max(dot(Nd, L), 0.0);
    float sun_g = a + lk.nrm.z * max(dot(Ng, L), 0.0);
    float rs = mix(1.0, sun_d / sun_g, day);
    float sky_d = 1.0 + lk.nrm.w * dot(Nd, lk.up.xyz);
    float sky_g = 1.0 + lk.nrm.w * dot(Ng, lk.up.xyz);
    return clamp(rs * (sky_d / sky_g), lk.nrm2.x, lk.nrm2.y);
}
