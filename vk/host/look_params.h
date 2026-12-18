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
    float hcos[4];    /* x = cos of the inner angle, y = number of lamps lit (0 = vehicle unknown or heading unsure) */
    float vcen[4];    /* the player's vehicle: centre of its box (view space) */
    float vax[3][4];  /* box axes (unit), w = half extent: the vehicle itself is never lit */
    /* L3: sky (fx_sky.comp) */
    float sky[4];     /* intensity (level / 5), cloud cover, time (s), cloud opacity */
    float wrot[3][4]; /* rows: view-space direction -> world direction */
    /* L4: grass (fx_grass_gen.comp, grass.vert) */
    float grass[4];   /* density scale (level / 5), blade card size, time (s), distance where the grass is gone */
    float cam[4];     /* xyz: camera position part of the view matrix (row 3), to get world positions */
} look_params;

#define LOOK_NRM_AMBIENT 0.45f   /* light that does not depend on the surface direction, in the ratio */
#define LOOK_NRM_SUN 0.55f       /* weight of the sun's N.L */
#define LOOK_NRM_SKY 0.30f       /* weight of the sky-light relief (works at dusk and in shadow) */
#define LOOK_NRM_GAIN 2.4f       /* relief level 5 = this multiple of the maps as made */
#define LOOK_NRM_MIN 0.60f
#define LOOK_NRM_MAX 1.45f
#define LOOK_FADE_RANGE 140.0f   /* view-space distance where the relief has faded out */

#define LOOK_GRASS_SIZE 0.55f    /* blade card size in game units (a truck is about 6) */
#define LOOK_GRASS_FAR 50.0f     /* blades are gone at this distance */
#define LOOK_SKY_COVER 0.52f     /* share of the sky under cloud */
#define LOOK_SKY_CLOUD 0.75f     /* opacity of the clouds at level 5 */

/* L2: the game has no light data for the headlights (docs/LOOK_PLAN.md, Ustalenia): two cones are put on the player's vehicle,
   found from its draws (veh_observe in hta_vk.c) */
#define LOOK_HEAD_BACK 0.3f      /* lamps this far behind the front of the vehicle's box */
#define LOOK_HEAD_HEIGHT 0.95f   /* above the lowest point of the box (wheels on the ground) */
#define LOOK_HEAD_SIDE 0.30f     /* of the width, either side of the centre line */
#define LOOK_HEAD_MARGIN 0.35f   /* the box the lamps never light is this much larger than the vehicle */
#define LOOK_HEAD_CONF_LEN 1.15f /* ratio of the longest to the next extent from which the heading counts as known */
#define LOOK_HEAD_CONF_ASYM 1.15f /* ratio of the front to the rear extent from the origin (which end is the front) */
#define LOOK_HEAD_PITCH 0.06f    /* radians down */
#define LOOK_HEAD_INNER 0.94f    /* cos of the angle with full light (20 deg) */
#define LOOK_HEAD_OUTER 0.80f    /* cos of the angle where it ends (37 deg) */
#define LOOK_HEAD_RANGE 45.0f
#define LOOK_HEAD_GAIN 3.6f      /* at level 5 */
#define LOOK_HEAD_VEIL 0.08f
#define LOOK_HEAD_FADE_FRAMES 15 /* lights on / off over about 0.25 s */

#endif
