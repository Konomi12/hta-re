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
    /* L2: headlights (fx_headlight.comp). head: intensity (0 = off), -, range, veil on black; cones in view space */
    float head[4];
    float head_col[4];
    float hpos[2][4]; /* apex */
    float hdir[2][4]; /* unit direction, w = cos of the outer angle */
    float hcos[4];    /* x = cos of the inner angle */
    /* L3 (sky), L4 (grass / ground detail): added with their stages */
} look_params;

#define LOOK_NRM_AMBIENT 0.45f   /* light that does not depend on the surface direction, in the ratio */
#define LOOK_NRM_SUN 0.55f       /* weight of the sun's N.L */
#define LOOK_NRM_SKY 0.30f       /* weight of the sky-light relief (works at dusk and in shadow) */
#define LOOK_NRM_GAIN 2.4f       /* relief level 5 = this multiple of the maps as made */
#define LOOK_NRM_MIN 0.60f
#define LOOK_NRM_MAX 1.45f
#define LOOK_FADE_RANGE 140.0f   /* view-space distance where the relief has faded out */

/* L2: the game has no light data for the headlights (docs/LOOK_PLAN.md, Ustalenia): two cones are put on the player's vehicle,
   found from its draws (veh_observe in hta_vk.c) */
#define LOOK_HEAD_AXIS 4         /* local axis of the vehicle model that points forward: 0 +x, 1 -x, 2 +y, 3 -y, 4 +z, 5 -z (HTA_VK_HEAD_AXIS) */
#define LOOK_HEAD_AHEAD 3.5f     /* metres in front of the vehicle's origin */
#define LOOK_HEAD_UP 0.7f        /* above it */
#define LOOK_HEAD_SIDE 0.8f
#define LOOK_HEAD_PITCH 0.06f    /* radians down */
#define LOOK_HEAD_INNER 0.94f    /* cos of the angle with full light (20 deg) */
#define LOOK_HEAD_OUTER 0.80f    /* cos of the angle where it ends (37 deg) */
#define LOOK_HEAD_RANGE 45.0f
#define LOOK_HEAD_GAIN 3.6f      /* at level 5 */
#define LOOK_HEAD_VEIL 0.08f
#define LOOK_HEAD_FADE_FRAMES 15 /* lights on / off over about 0.25 s */

#endif
