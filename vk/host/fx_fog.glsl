// Shared by the fog passes. Declares the push constants.
layout(push_constant) uniform PC {
    float p00, p11, p20, p21, p22, p32;
    float jx, jy;
    uint w, h, nwall, frame; // full resolution
    vec4 sun;      // xyz: toward the sun (view space), w: height of the camera above the fog floor
    vec4 up;       // xyz: world up (view space), w: scale height of the ground fog
    vec4 ambient;  // rgb: fog light from the sky, w: base density per unit
    vec4 suncol;   // rgb: sun light scattered, w: ground fog density per unit at the floor
    float range, g, glow, shafts; // march range, phase anisotropy, sky glow, sun shaft strength (1 = default)
} pc;

const int STEPS = 16;
const float SUN_RANGE = 150.0;
const float FOG_CAP = 2.1; // the haze is never brighter than this x its ambient light: about the sky

// Sun shafts: a second, short march with its own, denser medium near the ground. Only the lit part of
// the air adds light, so what blocks the sun shows as a shaft. A truck is about 6 units long.
const float SHAFT_RANGE = 70.0;
#ifndef SHAFT_DENSITY
#define SHAFT_DENSITY 0.028 // per unit near the ground, at the default strength
#endif
const float SHAFT_HEIGHT = 7.0; // scale height of the shaft medium above the floor
const float SHAFT_BASE = 0.35;  // the part of it that does not thin out with height

float hg(float c, float g) { return (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * c, 1e-4), 1.5); }
// mostly forward (shafts when looking toward the sun or across), a little to the sides
float shaft_phase(float c) { return min(0.65 * hg(c, 0.78) + 0.35 * hg(c, 0.35), 8.0); }

// extinction per unit at view-space position x: a thin base haze plus a layer that thickens toward the ground
float fog_density(vec3 x) {
    float h = pc.sun.w + dot(x, pc.up.xyz); // height above the floor
    return pc.ambient.w + pc.suncol.w * exp(-max(h, 0.0) / pc.up.w);
}

// Henyey-Greenstein, scaled so that isotropic scattering is 1, and limited
float sun_phase(float c) {
    float g = pc.g;
    return min((1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * c, 1e-4), 1.5), 3.0);
}
