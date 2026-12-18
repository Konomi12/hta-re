/* All tunables of the "look" effects (docs/LOOK_PLAN.md) in one struct. The host fills it once per frame
   (look_update in hta_vk.c) and copies it to one std140 uniform buffer (binding 15 of the draw set);
   vk/host/look_relief.glsl reads the same layout. Every member is a vec4, so C and std140 agree.
   No sliders yet: change the defaults here, or the HTA_VK_* variables / cfg keys of each effect. */
#ifndef LOOK_PARAMS_H
#define LOOK_PARAMS_H

typedef struct {
    /* camera, from the game's own projection (view space z points forward) */
    float proj0[4]; /* p00, p11, p20, p21 */
    float proj1[4]; /* p22, p32, render width, render height */
    float sun[4];   /* view space: unit vector towards the sun, daylight factor 0..1 (rt_day) */
    float up[4];    /* view space: unit vector up, distance at which effects have faded out */
    /* L1: normal maps. strength (cfg 0..10 / 5, 1 = the maps as made), ambient, sun weight, weight of the sky-light relief */
    float nrm[4];
    float nrm2[4];  /* ratio floor, ratio ceiling, tangent handedness (+1 / -1), unused */
    /* L2 (headlights), L3 (sky), L4 (grass / ground detail): added with their stages */
} look_params;

#define LOOK_NRM_AMBIENT 0.45f   /* light that does not depend on the surface direction, in the ratio */
#define LOOK_NRM_SUN 0.55f       /* weight of the sun's N.L */
#define LOOK_NRM_SKY 0.30f       /* weight of the sky-light relief (works at dusk and in shadow) */
#define LOOK_NRM_GAIN 1.8f       /* relief level 5 = this multiple of the maps as made */
#define LOOK_NRM_MIN 0.60f
#define LOOK_NRM_MAX 1.45f
#define LOOK_FADE_RANGE 140.0f   /* view-space distance where the relief has faded out */

#endif
