/* HD texture replacement (docs/FX_PLAN.md FX3b): everything that runs on the background thread.
   No Vulkan here - the host creates the images on its own thread from the results. */
#ifndef HDTEX_H
#define HDTEX_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t id, gen;      /* the texture object and its upload this answers */
    uint32_t w, h, levels; /* RGBA8, all mip levels, tightly packed one after another */
    uint64_t hash;
    uint8_t *px;           /* the caller frees it */
    size_t bytes;          /* everything in px, normal map included */
    uint32_t nw, nh, nlevels; /* normal map (<hash>_n.png, tangent space, RGBA8 with mips) stored in px after the colour chain; 0: none */
    size_t noff;           /* its offset in px */
} hd_result;

typedef struct {
    unsigned jobs, found, missing, excluded, failed, dumped;
    double decode_ms; /* background thread: PNG reading and mip levels */
} hd_counts;

void hd_normals(int on); /* read <hash>_n.png next to the replacements (default on); before hd_start */
void hd_start(const char *root, int dump);
/* level 0 of a 2D texture as the game uploaded it (copied) */
void hd_submit(uint32_t id, uint32_t gen, uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch, const uint8_t *data, uint32_t n);
/* the next finished replacement if it is at most max_bytes; wait: block while work is outstanding */
int hd_poll(hd_result *r, size_t max_bytes, int wait);
int hd_busy(void); /* jobs or results outstanding */
/* 1 if the texture (object id) was hashed as a vehicle texture (models/vehicles in the manifest), else 0 or not yet known */
int hd_tex_class(uint32_t id);
float hd_tex_greenred(uint32_t id); /* mean green / red of a large DXT1 texture without a class (the level's colour map), 0 = other */
uint64_t hd_tex_hash(uint32_t id); /* content hash of a texture (0 = not hashed yet) */
const char *hd_tex_name(uint32_t id); /* file name of a texture of a known class (tiles, roads, vehicles), else NULL */
void hd_get_counts(hd_counts *c);
#endif
