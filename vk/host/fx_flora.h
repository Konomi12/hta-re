/* L5: more bushes and trees than the game has (docs/LOOK_PLAN.md). The models are the game's own (models/nature/region<N>), read from the
   player's copy; the places are worked out once per level from its files: heights (displace.bin), water, roads, buildings, the kind
   of ground. They are pictures only: the game does not know them, so trees keep well away from the roads.
   Lit exactly as the game lights plants: texture x one colour x fog, all three taken from its own tree draws. Included by hta_vk.c. */
#define FL_MODELS 48
#define FL_TEX 12
#define FL_BUCKET 128
#define FL_DRAWN 24000u
#define FL_SHADES 2048u
enum { FL_BUSH, FL_SHRUB, FL_TREE, FL_DEAD, FL_KINDS }; /* low bush, tall shrub, tree, dead tree */
static const float k_fl_range[FL_KINDS] = {330, 650, 1100, 900};
typedef struct { uint32_t first, count; int tex; } fl_mesh;
typedef struct { int kind, nmesh; fl_mesh mesh[6]; float rad, high, bright; int bare; } fl_model; /* bare: the same model with its leafless skin, or 0 */
typedef struct { float x, y, z, scale, c, s, tint; uint16_t model, pad; } fl_plant;
static struct {
    int ready, nmodel, ntex;
    fl_model model[FL_MODELS];
    char texname[FL_TEX][64];
    image_t tex[FL_TEX];
    buffer_t vb, inst, shade;
    fl_plant *plant; uint32_t nplant;
    uint32_t *bucket; uint32_t bw; /* first plant of each bucket, bw x bw + 1 */
    float light[4], fog[3], fogterm[2]; int lit; /* from the game's own tree draws */
    VkPipeline pipe, spipe; VkPipelineLayout layout, slayout; VkDescriptorSet set, sset;
    uint32_t drawn, tris;
} g_fl;
static int look_flora_level(void);

static uint32_t fl_hash(uint32_t v) { uint32_t s = v * 747796405u + 2891336453u, w = ((s >> ((s >> 28) + 4)) ^ s) * 277803737u; return (w >> 22) ^ w; }
static float fl_rnd(uint32_t v) { return (float)(fl_hash(v) >> 8) / 16777216.0f; }
static float fl_noise(float x, float z, float per, uint32_t salt)
{
    x /= per; z /= per;
    int i = (int)floorf(x), j = (int)floorf(z);
    float fx = x - i, fz = z - j;
    fx = fx * fx * (3 - 2 * fx); fz = fz * fz * (3 - 2 * fz);
#define FN(a, b) fl_rnd((uint32_t)(i + (a)) * 1597334677u ^ (uint32_t)(j + (b)) * 3812015801u ^ salt)
    return (FN(0, 0) * (1 - fx) + FN(1, 0) * fx) * (1 - fz) + (FN(0, 1) * (1 - fx) + FN(1, 1) * fx) * fz;
#undef FN
}
static void fl_path(char *o, size_t n, const char *rel)
{
    const char *gd = getenv("HTA_GAME_DIR");
    if (gd) snprintf(o, n, "%s/%s", gd, rel); else snprintf(o, n, "%s/game/%s", g_root, rel);
}

/* a DXT1 / DXT5 texture of the game with its mip levels; index, or -1 */
static int fl_texture(const char *name)
{
    char low[64];
    size_t l = 0;
    for (; name[l] && l < 63; l++) low[l] = (char)tolower((unsigned char)name[l]);
    low[l] = 0;
    for (int i = 0; i < g_fl.ntex; i++) if (!strcmp(g_fl.texname[i], low)) return i;
    if (g_fl.ntex == FL_TEX) return -1;
    size_t n = 0;
    uint8_t *d = NULL;
    for (int r = 1; r <= 4 && !d; r++) {
        char rel[200], path[1400];
        snprintf(rel, sizeof rel, "data/models/textures/nature/region%d/%s", r, low);
        fl_path(path, sizeof path, rel);
        d = read_file(path, &n);
    }
    if (!d || n < 128 || memcmp(d, "DDS ", 4)) { free(d); return -1; }
    uint32_t h, w, mips, cc;
    memcpy(&h, d + 12, 4); memcpy(&w, d + 16, 4); memcpy(&mips, d + 28, 4); memcpy(&cc, d + 84, 4);
    uint32_t bs = cc == 0x31545844 ? 8 : cc == 0x35545844 ? 16 : 0;
    if (!bs || !w || !h || w > 4096 || h > 4096) { free(d); return -1; }
    if (!mips) mips = 1;
    VkBufferImageCopy reg[13];
    size_t o = 128;
    uint32_t nm = 0;
    for (; nm < mips && nm < 13; nm++) {
        uint32_t mw = w >> nm ? w >> nm : 1, mh = h >> nm ? h >> nm : 1;
        size_t sz = (size_t)((mw + 3) / 4) * ((mh + 3) / 4) * bs;
        if (o + sz > n) break;
        reg[nm] = (VkBufferImageCopy){.bufferOffset = o - 128, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, nm, 0, 1}, .imageExtent = {mw, mh, 1}};
        o += sz;
        if (mw == 1 && mh == 1) { nm++; break; }
    }
    if (!nm) { free(d); return -1; }
    int t = g_fl.ntex++;
    snprintf(g_fl.texname[t], sizeof g_fl.texname[t], "%s", low);
    VkComponentMapping id = SWZ_ID;
    g_fl.tex[t] = make_image(bs == 8 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK, w, h, nm, 0, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, id);
    buffer_t st = make_buffer(o - 128, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
    memcpy(st.map, d + 128, o - 128);
    free(d);
    VkCommandBuffer cb = begin_once();
    to_layout(cb, &g_fl.tex[t], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, st.buf, g_fl.tex[t].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nm, reg);
    to_layout(cb, &g_fl.tex[t], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    end_once(cb);
    free_buffer(&st);
    return t;
}

/* one .gam model (docs/formats/gam.md): positions and texture coordinates of its meshes, as plain triangles */
static void fl_model_load(const char *path, int kind, float **vtx, uint32_t *nv)
{
    if (g_fl.nmodel == FL_MODELS) return;
    size_t n = 0, ln = 0, lm = 0, lt = 0;
    uint8_t *d = read_file(path, &n);
    const uint8_t *nodes = NULL, *me = NULL, *ma = NULL;
    ecb_chunk(d, d ? n : 0, 2, &nodes, &ln); ecb_chunk(d, d ? n : 0, 4, &me, &lm); ecb_chunk(d, d ? n : 0, 0xF, &ma, &lt);
    if (!me || !ma || lm < 96) { free(d); return; }
    char texs[8][49];
    int nmat = 0;
    for (size_t o = 4; o + 172 <= lt && nmat < 8;) { /* the first texture of each material */
        uint32_t nt;
        memcpy(&nt, ma + o + 68, 4);
        if (nt > 16 || o + 172 + 48 * (size_t)nt > lt) break;
        snprintf(texs[nmat++], 49, "%.48s", nt ? (const char *)ma + o + 172 : "");
        o += 172 + 48 * (size_t)nt;
    }
    fl_model m = {.kind = kind, .bright = 1};
    uint32_t v0 = *nv, tris = 0;
    float r2 = 0;
    for (size_t o = 0; o + 72 < lm - 24 && m.nmesh < 6;) {
        uint32_t h[8]; /* kind, node, unk, material, stride, vfmt, nverts, ntris */
        memcpy(h, me + o + 40, 32);
        size_t vo = o + 72, io = vo + (size_t)h[4] * h[6];
        if (h[0] != 4 || (h[5] != 7 && h[5] != 8) || h[4] < 32 || h[4] > 64 || !h[6] || h[6] > 65535 || h[7] > 65535 || io + (size_t)h[7] * 6 > lm - 24) break;
        float np[3] = {0}, q[4] = {0, 0, 0, 1};
        if (nodes && (h[1] + 1) * (size_t)136 <= ln) { memcpy(np, nodes + h[1] * 136 + 44, 12); memcpy(q, nodes + h[1] * 136 + 56, 16); }
        int tx = h[3] < (uint32_t)nmat ? fl_texture(texs[h[3]]) : -1;
        uint32_t cnt = h[7] * 3;
        if (tx >= 0 && cnt) {
            *vtx = realloc(*vtx, (*nv + (size_t)cnt) * 32);
            m.mesh[m.nmesh++] = (fl_mesh){*nv, cnt, tx};
            tris += h[7];
            for (uint32_t i = 0; i < cnt; i++) {
                uint16_t ix;
                memcpy(&ix, me + io + 2 * (size_t)i, 2);
                if (ix >= h[6]) ix = 0;
                const uint8_t *sv = me + vo + (size_t)ix * h[4];
                float p[3], uv[2], t[3], *o_ = *vtx + (size_t)(*nv + i) * 8;
                memcpy(p, sv, 12); memcpy(uv, sv + (h[5] == 7 ? 24 : 28), 8);
                for (int k = 0; k < 3; k++) t[k] = 2 * (q[(k + 1) % 3] * p[(k + 2) % 3] - q[(k + 2) % 3] * p[(k + 1) % 3]);
                for (int k = 0; k < 3; k++) o_[k] = p[k] + q[3] * t[k] + q[(k + 1) % 3] * t[(k + 2) % 3] - q[(k + 2) % 3] * t[(k + 1) % 3] + np[k];
                o_[3] = uv[0]; o_[4] = uv[1]; o_[5] = o_[6] = o_[7] = 0;
                float rr = o_[0] * o_[0] + o_[2] * o_[2];
                if (rr > r2) r2 = rr;
                if (o_[1] > m.high) m.high = o_[1];
            }
            *nv += cnt;
        }
        o = io + (size_t)h[7] * 6;
    }
    free(d);
    m.rad = sqrtf(r2);
    if (!m.nmesh || tris > 700 || m.high < 0.5f) { *nv = v0; return; }
    if (kind == FL_BUSH && m.high > 6) m.kind = FL_SHRUB;
    if (m.kind == FL_BUSH) m.bright = 1.35f; /* the game lights these with the sun, not with the flat plant colour */
    int bare = nmat > 1 && m.kind == FL_BUSH && g_fl.nmodel + 1 < FL_MODELS ? fl_texture(texs[1]) : -1;
    if (bare >= 0) m.bare = g_fl.nmodel + 1;
    g_fl.model[g_fl.nmodel++] = m;
    if (bare >= 0) {
        for (int i = 0; i < m.nmesh; i++) m.mesh[i].tex = bare;
        m.bare = -1;
        g_fl.model[g_fl.nmodel++] = m;
    }
}

static void fl_models(char region)
{
    static char cur;
    if (cur == region) return;
    cur = region;
    if (g_fl.vb.buf) free_buffer(&g_fl.vb);
    g_fl.nmodel = 0;
    float *vtx = NULL;
    uint32_t nv = 0;
    static const char *const sub[] = {"", "/trees", "/t_tree", "/t_palma", "/t_bush_flower", "/t_fern"};
    for (int i = 0; i < 6; i++) {
        char rel[128], dir[1300];
        snprintf(rel, sizeof rel, "data/models/nature/region%c%s", region, sub[i]);
        fl_path(dir, sizeof dir, rel);
        struct dirent **e = NULL;
        int n = scandir(dir, &e, NULL, alphasort); /* sorted: the same plants in the same places on every machine */
        for (int k = 0; k < n; k++) {
            const char *b = e[k]->d_name;
            size_t l = strlen(b);
            int kind = strcasestr(b, "seed") || strcasestr(b, "grib") || (region == '1' && strcasestr(b, "_r2")) ? -1
                     : strcasestr(b, "dead") || strcasestr(b, "dtree") ? FL_DEAD : strcasestr(b, "kust") || strcasestr(b, "bush") || strcasestr(b, "fern") ? FL_BUSH
                     : strcasestr(b, "dub") || strcasestr(b, "tree") || strcasestr(b, "listv") || strcasestr(b, "sosna") || strcasestr(b, "elka") || strcasestr(b, "palma") ? FL_TREE : -1;
            if (kind >= 0 && l > 4 && !strcasecmp(b + l - 4, ".gam")) {
                char path[1600];
                snprintf(path, sizeof path, "%s/%s", dir, b);
                fl_model_load(path, kind, &vtx, &nv);
            }
            free(e[k]);
        }
        free(e);
    }
    if (nv) {
        g_fl.vb = make_buffer((VkDeviceSize)nv * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
        buffer_t st = make_buffer((VkDeviceSize)nv * 32, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
        memcpy(st.map, vtx, (size_t)nv * 32);
        VkCommandBuffer cb = begin_once();
        VkBufferCopy cp = {0, 0, (VkDeviceSize)nv * 32};
        vkCmdCopyBuffer(cb, st.buf, g_fl.vb.buf, 1, &cp);
        end_once(cb);
        free_buffer(&st);
    } else g_fl.nmodel = 0;
    free(vtx);
}

/* keep-out distances: metres to the nearest road (0) or building / obstacle / other plant (1), per 8 m of the level */
static void fl_stamp(float *g, int n, float x, float z, float r)
{
    int i0 = (int)((x - r - 80) / 8), i1 = (int)((x + r + 80) / 8), j0 = (int)((z - r - 80) / 8), j1 = (int)((z + r + 80) / 8);
    for (int j = j0 < 0 ? 0 : j0; j <= j1 && j < n; j++)
        for (int i = i0 < 0 ? 0 : i0; i <= i1 && i < n; i++) {
            float dx = (i + 0.5f) * 8 - x, dz = (j + 0.5f) * 8 - z, d = sqrtf(dx * dx + dz * dz) - r;
            if (d < g[j * n + i]) g[j * n + i] = d;
        }
}
static const char *fl_attr(const char *from, const char *end, const char *key) /* the value of key="..." before end */
{
    size_t l = strlen(key);
    for (const char *c = from; c + l + 2 < end; c++)
        if (!memcmp(c, key, l) && c[l] == '=' && c[l + 1] == '"' && (c == from || isspace((unsigned char)c[-1]))) return c + l + 2;
    return NULL;
}
static char *fl_map(const char *level, const char *file, size_t *n)
{
    char rel[200], path[1400];
    snprintf(rel, sizeof rel, "data/maps/%s/%s", level, file);
    fl_path(path, sizeof path, rel);
    char *d = (char *)read_file(path, n);
    if (!d) return NULL;
    d = realloc(d, *n + 1);
    d[*n] = 0;
    return d;
}
static void fl_obstacles(const char *level, int n, float *road, float *thing)
{
    size_t len;
    for (int i = 0; i < n * n; i++) road[i] = thing[i] = 80;
    char *t = fl_map(level, "levelroads.xml", &len);
    if (t) {
        typedef struct { char name[40], link[40]; float x, z; } node;
        node *a = NULL;
        int na = 0;
        for (char *p = t; (p = strstr(p, "<RoadNode")); ) {
            char *e = strchr(p, '>');
            if (!e) break;
            const char *o = fl_attr(p, e, "org"), *nm = fl_attr(p, e, "name"), *lk = fl_attr(p, e, "FwdZLink");
            float y;
            if (na % 256 == 0) a = realloc(a, (size_t)(na + 256) * sizeof *a);
            memset(&a[na], 0, sizeof *a);
            if (o && nm && sscanf(o, "%f %f %f", &a[na].x, &y, &a[na].z) == 3) {
                snprintf(a[na].name, 40, "%.*s", (int)strcspn(nm, "\""), nm);
                if (lk) snprintf(a[na].link, 40, "%.*s", (int)strcspn(lk, "\""), lk);
                na++;
            }
            p = e;
        }
        for (int i = 0; i < na; i++) {
            fl_stamp(road, n, a[i].x, a[i].z, 0);
            if (!a[i].link[0]) continue;
            for (int k = 1; k < na; k++) { /* the next node is nearly always the next one in the file */
                const node *b = &a[(i + k) % na];
                if (strcmp(b->name, a[i].link)) continue;
                float dx = b->x - a[i].x, dz = b->z - a[i].z, l = sqrtf(dx * dx + dz * dz);
                for (float s = 4; s < l && l < 300; s += 4) fl_stamp(road, n, a[i].x + dx * s / l, a[i].z + dz * s / l, 0);
                break;
            }
        }
        free(a); free(t);
    }
    t = fl_map(level, "world.xml", &len);
    if (t) {
        for (char *p = t; (p = strstr(p, "<Node")); ) {
            char *e = strchr(p, '>');
            if (!e) break;
            const char *o = fl_attr(p, e, "org"), *id = fl_attr(p, e, "id");
            float x, y, z;
            if (o && id && sscanf(o, "%f %f %f", &x, &y, &z) == 3) {
                char m[48];
                snprintf(m, sizeof m, "%.*s", (int)strcspn(id, "\""), id);
                int plant = strcasestr(m, "kust") || strcasestr(m, "tree") || strcasestr(m, "dub") || strcasestr(m, "listv") || strcasestr(m, "elka") || strcasestr(m, "sosna");
                if (strncmp(m, "S_", 2)) fl_stamp(thing, n, x, z, plant || strcasestr(m, "stone") || strcasestr(m, "stolb") ? 0 : strcasestr(m, "crag") ? 8 : 6);
            }
            p = e;
        }
        free(t);
    }
    t = fl_map(level, "static_obstacles.xml", &len);
    if (t) {
        for (char *p = t; (p = strstr(p, "<Box")); ) {
            char *e = strchr(p, '>');
            if (!e) break;
            const char *lo = fl_attr(p, e, "min"), *hi = fl_attr(p, e, "max"), *o = fl_attr(p, e, "origin"), *q = fl_attr(p, e, "rotation");
            float a[3], b[3], c[3], r[4];
            if (lo && hi && o && q && sscanf(lo, "%f %f %f", a, a + 1, a + 2) == 3 && sscanf(hi, "%f %f %f", b, b + 1, b + 2) == 3 && sscanf(o, "%f %f %f", c, c + 1, c + 2) == 3 &&
                sscanf(q, "%f %f %f %f", r, r + 1, r + 2, r + 3) == 4) {
                float yaw = 2 * atan2f(r[1], r[3]), cy = cosf(yaw), sy = sinf(yaw);
                float wx = (b[0] - a[0]) / 2, wz = (b[2] - a[2]) / 2, mn = (wx < wz ? wx : wz), step = mn > 4 ? mn : 4;
                for (float u = a[0] + mn; u <= b[0] - mn + 0.1f; u += step)
                    for (float w = a[2] + mn; w <= b[2] - mn + 0.1f; w += step)
                        fl_stamp(thing, n, c[0] + u * cy + w * sy, c[2] - u * sy + w * cy, mn);
            }
            p = e;
        }
        free(t);
    }
}

static int fl_cmp(const void *a, const void *b)
{
    const fl_plant *p = a, *q = b;
    uint32_t i = (uint32_t)(p->z / FL_BUCKET) * g_fl.bw + (uint32_t)(p->x / FL_BUCKET), j = (uint32_t)(q->z / FL_BUCKET) * g_fl.bw + (uint32_t)(q->x / FL_BUCKET);
    return i < j ? -1 : i > j;
}
/* where the plants stand. cell / side: the map field_load has just made (2 m cells: grass, wild plants, field) */
static void flora_load(const char *level, const uint16_t *cell, uint32_t side)
{
    free(g_fl.plant); free(g_fl.bucket);
    g_fl.plant = NULL; g_fl.bucket = NULL; g_fl.nplant = 0;
    if (!look_flora_level() || !side || level[0] != 'r' || level[1] < '1' || level[1] > '4') return;
    double t0 = now_s();
    fl_models(level[1]);
    if (!g_fl.nmodel) { fprintf(stderr, "flora: no plant models for level '%s'\n", level); return; }
    size_t nh = 0, nw = 0;
    float *h = (float *)fl_map(level, "displace.bin", &nh);
    uint16_t *wa = (uint16_t *)fl_map(level, "water.raw", &nw);
    int n = (int)(side * GR_FCELL / 8), nwat = n / 4;
    if (!h || nh < (size_t)n * n * 4) { free(h); free(wa); fprintf(stderr, "flora: no heights for level '%s'\n", level); return; }
    if (nw < (size_t)nwat * nwat * 2) { free(wa); wa = NULL; }
    float *road = malloc((size_t)n * n * 4), *thing = malloc((size_t)n * n * 4);
    fl_obstacles(level, n, road, thing);
    int of[FL_KINDS][FL_MODELS], cnt[FL_KINDS] = {0};
    for (int i = 0; i < g_fl.nmodel; i++) if (g_fl.model[i].bare >= 0) of[g_fl.model[i].kind][cnt[g_fl.model[i].kind]++] = i;
    uint32_t cap = 0, made[FL_KINDS] = {0};
    /* round 0: trees on a 13 m grid, round 1: bushes on a 6 m grid */
    for (int round = 0; round < 2; round++) {
        const float grid = round ? 6.0f : 13.0f;
        int m = (int)(n * 8 / grid);
        for (int j = 3; j < m - 3; j++) for (int i = 3; i < m - 3; i++) {
            uint32_t s = fl_hash((uint32_t)i * 73856093u ^ (uint32_t)j * 19349663u ^ (uint32_t)round * 0x5bd1e995u);
            float x = (i + 0.1f + 0.8f * fl_rnd(s ^ 1)) * grid, z = (j + 0.1f + 0.8f * fl_rnd(s ^ 2)) * grid;
            float hx = x / 8, hz = z / 8;
            int a = (int)hx, b = (int)hz;
            if (a < 1 || b < 1 || a >= n - 2 || b >= n - 2) continue;
            float fx = hx - a, fz = hz - b;
            const float *q = h + (size_t)b * n + a;
            float y = (q[0] * (1 - fx) + q[1] * fx) * (1 - fz) + (q[n] * (1 - fx) + q[n + 1] * fx) * fz;
            float gx = (q[1] - q[0] + q[n + 1] - q[n]) / 16, gz = (q[n] - q[0] + q[n + 1] - q[1]) / 16, slope = sqrtf(gx * gx + gz * gz);
            if (slope > (round ? 0.85f : 0.70f)) continue;
            float dr = road[b * n + a], dt = thing[b * n + a];
            if (dr < (round ? 13 : 32) || dt < (round ? 5 : 14)) continue;
            if (wa) { /* the level of the water, in 1/8 m, per 32 m */
                float wl = 0;
                for (int dj = -1; dj <= 1; dj++) for (int di = -1; di <= 1; di++) {
                    int wi = (int)(x / 32) + di, wj = (int)(z / 32) + dj;
                    if (wi >= 0 && wj >= 0 && wi < nwat && wj < nwat && wa[wj * nwat + wi] / 8.0f > wl) wl = wa[wj * nwat + wi] / 8.0f;
                }
                if (wl > 0 && y < wl + 0.7f) continue;
            }
            int cx = (int)(x / GR_FCELL), cz = (int)(z / GR_FCELL), field = 0, border = 0;
            for (int dj = -7; dj <= 7; dj += 1) for (int di = -7; di <= 7; di += 1) {
                int u = cx + di, v = cz + dj;
                if (u < 0 || v < 0 || u >= (int)side || v >= (int)side || !(cell[(size_t)v * side + (size_t)u] & 0x4000)) continue;
                border = 1;
                if (di * di + dj * dj <= 9) field = 1;
            }
            if (field) continue;
            float green = (float)(cell[(size_t)cz * side + (size_t)cx] & 127) / 127.0f;
            float big = 0.65f * fl_noise(x, z, 170, 0x11) + 0.35f * fl_noise(x, z, 60, 0x12), mid = fl_noise(x, z, 34, 0x13);
            int kind;
            float r = fl_rnd(s ^ 3), p;
            if (!round) { /* groves, some lone trees; bare ground and steep slopes get dead ones */
                p = 0.42f * smoothstep_f(0.56f, 0.74f, big) * (0.25f + 0.75f * green) + 0.010f;
                p *= smoothstep_f(32, 60, dr);
                kind = fl_rnd(s ^ 4) < 0.05f + 0.55f * (1 - green) ? FL_DEAD : FL_TREE;
                if (slope > 0.45f && fl_rnd(s ^ 9) < 0.75f) kind = FL_DEAD;
                if (kind == FL_DEAD) p *= 0.5f;
            } else {
                p = 0.30f * smoothstep_f(0.44f, 0.72f, big * 0.55f + mid * 0.45f) * (0.18f + 0.82f * green) + 0.006f + 0.05f * smoothstep_f(0.25f, 0.45f, slope) * mid;
                p *= 1 - 0.93f * smoothstep_f(0.38f, 0.62f, slope); /* hardly anything on the rocks */
                if (border) p += 0.22f * smoothstep_f(0.35f, 0.6f, mid); /* hedges along the fences of the fields */
                kind = fl_rnd(s ^ 4) < 0.24f * smoothstep_f(18, 40, dr) * (1 - smoothstep_f(0.3f, 0.5f, slope)) ? FL_SHRUB : FL_BUSH;
            }
            if (r > p) continue;
            const int small = kind == FL_BUSH && !cnt[kind]; /* region 2 has no low bushes: few and small shrubs instead */
            if (small && fl_rnd(s ^ 11) > 0.30f) continue;
            if (!cnt[kind]) kind = kind == FL_BUSH ? FL_SHRUB : kind == FL_SHRUB ? FL_BUSH : kind == FL_DEAD ? FL_TREE : FL_DEAD;
            if (!cnt[kind]) continue;
            /* neighbours are mostly of one sort */
            float sort = 0.7f * fl_noise(x, z, 120, 0x21 + (uint32_t)kind) + 0.3f * fl_rnd(s ^ 5);
            int pick = (int)((sort * 1.6f - 0.3f) * cnt[kind]);
            pick = pick < 0 ? 0 : pick >= cnt[kind] ? cnt[kind] - 1 : pick;
            int model = of[kind][pick];
            if (g_fl.model[model].bare > 0 && fl_rnd(s ^ 10) < 0.22f + 0.60f * (1 - green)) model = g_fl.model[model].bare;
            float yaw = 6.2831853f * fl_rnd(s ^ 6), sc = (kind == FL_BUSH ? 0.65f : kind == FL_SHRUB ? 0.42f : 0.62f) + 0.45f * fl_rnd(s ^ 7);
            if (small) sc *= 0.55f;
            if (g_fl.nplant == cap) { cap = cap ? cap * 2 : 8192; g_fl.plant = realloc(g_fl.plant, cap * sizeof *g_fl.plant); }
            g_fl.plant[g_fl.nplant++] = (fl_plant){x, y - 0.15f - 0.35f * slope * (kind == FL_BUSH ? 1.5f : 1.0f), z, sc, cosf(yaw), sinf(yaw), (0.82f + 0.30f * fl_rnd(s ^ 8)) * g_fl.model[model].bright, (uint16_t)model, 0};
            made[kind]++;
        }
    }
    g_fl.bw = (uint32_t)(n * 8 / FL_BUCKET) + 1;
    if (g_fl.nplant) qsort(g_fl.plant, g_fl.nplant, sizeof *g_fl.plant, fl_cmp);
    g_fl.bucket = calloc((size_t)g_fl.bw * g_fl.bw + 1, 4);
    for (uint32_t i = 0; i < g_fl.nplant; i++) g_fl.bucket[(uint32_t)(g_fl.plant[i].z / FL_BUCKET) * g_fl.bw + (uint32_t)(g_fl.plant[i].x / FL_BUCKET) + 1]++;
    for (uint32_t i = 0; i < g_fl.bw * g_fl.bw; i++) g_fl.bucket[i + 1] += g_fl.bucket[i];
    free(h); free(wa); free(road); free(thing);
    fprintf(stderr, "flora: level '%s': %d models, %d textures; %u bushes, %u shrubs, %u trees, %u dead trees in %.0f ms\n", level, g_fl.nmodel, g_fl.ntex, made[0], made[1], made[2], made[3], (now_s() - t0) * 1000);
    if (getenv("HTA_VK_FLORADUMP")) { /* x z kind, to check the places on a map */
        FILE *f = fopen(getenv("HTA_VK_FLORADUMP"), "w");
        for (uint32_t i = 0; f && i < g_fl.nplant; i++) fprintf(f, "%.1f %.1f %.1f %d %.2f\n", g_fl.plant[i].x, g_fl.plant[i].y, g_fl.plant[i].z, g_fl.model[g_fl.plant[i].model].kind, g_fl.plant[i].scale);
        if (f) fclose(f);
    }
}

/* the game draws one of its own trees: how plants are lit now */
static void flora_observe(void)
{
    if (!rs[15] || rs[27] || psc[0][3] != 1.0f || !(vsc[4][1] > 0) || vsc[4][1] > 0.1f || !(vsc[4][0] > 10)) return;
    memcpy(g_fl.light, psc[0], 16);
    memcpy(g_fl.fogterm, vsc[4], 8);
    if (!rs[28]) g_fl.fogterm[0] = 1e9f;
    for (int i = 0; i < 3; i++) g_fl.fog[i] = (float)(rs[34] >> (16 - 8 * i) & 255) / 255.0f;
    g_fl.lit = 1;
}

static void fl_pipeline(int shade)
{
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, UB = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, TX = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    VkDescriptorSetLayoutBinding b[4] = {{0, SB, 1, VK_SHADER_STAGE_VERTEX_BIT}, {1, shade ? UB : SB, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
                                         {2, shade ? TX : UB, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT}, {3, TX, FL_TEX, VK_SHADER_STAGE_FRAGMENT_BIT}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = shade ? 3 : 4, .pBindings = b};
    VkDescriptorSetLayout l;
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &l));
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &l, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkPipelineLayout *layout = shade ? &g_fl.slayout : &g_fl.layout;
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, layout));
    VkShaderModule vm = load_spv(shade ? "flora_shade.vert.spv" : "flora.vert.spv"), fm = load_spv(shade ? "flora_shade.frag.spv" : "flora.frag.spv");
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fm, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    /* shades: the far sides of a box, so that they stay when the camera is inside it */
    VkPipelineRasterizationStateCreateInfo rsci = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                   .cullMode = shade ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = !shade, .depthWriteEnable = !shade,
                                                .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF, .blendEnable = shade, .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO, .dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR,
                                               .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM, df = VK_FORMAT_D32_SFLOAT_S8_UINT;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf,
                                         .depthAttachmentFormat = shade ? VK_FORMAT_UNDEFINED : df, .stencilAttachmentFormat = shade ? VK_FORMAT_UNDEFINED : df};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &pri, .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                        .pViewportState = &vps, .pRasterizationState = &rsci, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = *layout};
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, shade ? &g_fl.spipe : &g_fl.pipe));
    vkDestroyShaderModule(dev, vm, NULL);
    vkDestroyShaderModule(dev, fm, NULL);
    VkDescriptorPoolSize ps[3] = {{SB, 2}, {UB, 1}, {TX, FL_TEX}};
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &l};
    CHECK(vkAllocateDescriptorSets(dev, &ai, shade ? &g_fl.sset : &g_fl.set));
}

/* draws them into the scene colour and depth; before the grass, which then grows around them */
static void fx_flora(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    { /* the level, as in fx_grass (which may be off) */
        const char *lv = g_gr_land_seq == g_frame_seq && hd_tex_class(g_gr_land_id) == 9 ? hd_tex_name(g_gr_land_id) : NULL;
        if (lv) field_load(lv);
    }
    if (!g_fl.nplant || !g_fl.nmodel || !g_fl.lit || !color.img || !di || di->w < bb_w || di->h < bb_h || !look_update()) return;
    if (g_gr_land_seq != g_frame_seq) return; /* no terrain in this picture (garage, shop) */
    static VkSampler samp;
    if (!g_fl.pipe) {
        fl_pipeline(0); fl_pipeline(1);
        g_fl.inst = make_buffer((VkDeviceSize)FL_DRAWN * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
        g_fl.shade = make_buffer((VkDeviceSize)FL_SHADES * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT, .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT, .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT, .maxLod = 4.0f};
        CHECK(vkCreateSampler(dev, &si, NULL, &samp));
    }
    double cw[3];
    for (int j = 0; j < 3; j++) { cw[j] = 0; for (int c = 0; c < 3; c++) cw[j] -= (double)g_cam_view[12 + c] * g_cam_view[j * 4 + c]; }
    const float *V = g_cam_view, p00 = g_cam_proj[0], p11 = g_cam_proj[5], kx = 1 / sqrtf(p00 * p00 + 1), ky = 1 / sqrtf(p11 * p11 + 1);
    const float amount = look_flora_level() / 5.0f; /* above 5: nothing more to draw, they are only seen from farther */
    static uint32_t *vis;
    static float *vd;
    if (!vis) { vis = malloc(FL_DRAWN * 4); vd = malloc(FL_DRAWN * 4); }
    uint32_t nvis = 0, per[FL_MODELS] = {0}, nsh = 0;
    const float reach = k_fl_range[FL_TREE] * (amount > 1 ? 0.75f + 0.25f * amount : 1);
    float *sh = g_fl.shade.map;
    /* the sun on the ground: where the shades fall */
    float sw[3];
    for (int j = 0; j < 3; j++) { sw[j] = 0; for (int c = 0; c < 3; c++) sw[j] += g_look.sun[c] * V[j * 4 + c]; }
    float sl = sqrtf(sw[0] * sw[0] + sw[2] * sw[2]), cot = sw[1] > 0.15f ? sl / sw[1] : sl / 0.15f, dark = 0.20f + 0.30f * g_look.sun[3];
    if (cot > 2) cot = 2;
    for (uint32_t bz = 0; bz < g_fl.bw; bz++) for (uint32_t bx = 0; bx < g_fl.bw; bx++) {
        uint32_t f = g_fl.bucket[bz * g_fl.bw + bx], e = g_fl.bucket[bz * g_fl.bw + bx + 1];
        if (f == e) continue;
        float ex = (float)((bx + 0.5) * FL_BUCKET - cw[0]), ez = (float)((bz + 0.5) * FL_BUCKET - cw[2]);
        if (ex * ex + ez * ez > (reach + 91) * (reach + 91)) continue;
        for (uint32_t i = f; i < e; i++) {
            const fl_plant *p = &g_fl.plant[i];
            const fl_model *m = &g_fl.model[p->model];
            float r[3] = {(float)(p->x - cw[0]), (float)(p->y - cw[1]), (float)(p->z - cw[2])}, rng = k_fl_range[m->kind] * (amount > 1 ? 0.75f + 0.25f * amount : 1);
            float d2 = r[0] * r[0] + r[1] * r[1] + r[2] * r[2];
            if (d2 > rng * rng) continue;
            if (amount < 1 && fl_rnd(i ^ 0x77) > amount) continue;
            float hy = 0.5f * m->high * p->scale, R = (m->rad > hy ? m->rad * p->scale : hy) * 1.25f, v[3];
            for (int c = 0; c < 3; c++) v[c] = r[0] * V[c] + (r[1] + hy) * V[4 + c] + r[2] * V[8 + c];
            if (v[2] < -R || (fabsf(v[0] * p00) - v[2]) * kx > R || (fabsf(v[1] * p11) - v[2]) * ky > R) continue;
            if (nvis == FL_DRAWN) break;
            float d = sqrtf(d2);
            vis[nvis] = i; vd[nvis++] = 1 - smoothstep_f(0.82f * rng, rng, d); /* the last ones are small: no popping */
            per[p->model]++;
            if (d < 220 && nsh < FL_SHADES) {
                float rad = (m->kind == FL_DEAD ? 0.25f : 0.80f) * m->rad * p->scale, off = 0.45f * m->high * p->scale * cot, *o = sh + 8 * nsh++;
                if (off > 1.6f * rad) off = 1.6f * rad;
                o[0] = r[0]; o[1] = r[1]; o[2] = r[2]; o[3] = rad;
                o[4] = sl > 1e-3f ? -sw[0] / sl * off : 0; o[5] = sl > 1e-3f ? -sw[2] / sl * off : 0;
                o[6] = dark * (1 - smoothstep_f(130, 220, d)) * (m->kind == FL_DEAD ? 0.6f : 1); o[7] = 0;
            }
        }
    }
    g_fl.drawn = nvis; g_fl.tris = 0;
    if (!nvis) return;
    uint32_t at[FL_MODELS], pos[FL_MODELS], s0 = 0;
    for (int i = 0; i < g_fl.nmodel; i++) { at[i] = pos[i] = s0; s0 += per[i]; }
    float *io = g_fl.inst.map;
    for (uint32_t k = 0; k < nvis; k++) {
        const fl_plant *p = &g_fl.plant[vis[k]];
        float *o = io + 8 * pos[p->model]++;
        o[0] = (float)(p->x - cw[0]); o[1] = (float)(p->y - cw[1]); o[2] = (float)(p->z - cw[2]); o[3] = p->scale * vd[k];
        o[4] = p->c; o[5] = p->s; o[6] = p->tint; o[7] = (float)(vis[k] & 1023) * 0.37f;
    }
    end_pass();
    int timed = g_lt_on > 0 && g_lt_q && getenv("HTA_VK_FLORATIME"); /* timed as the headlight pass */
    if (timed) { vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 2); g_lt_head = 1; }
    float hx = 1.0f / bb_w, hy = -1.0f / bb_h;
    if (g_dlss_on) { hx += 2.0f * g_jx / bb_w; hy -= 2.0f * g_jy / bb_h; }
    struct { float p00, p11, p20, p21, p22, p32, hx, hy, light[4], fog[4], fogy; uint32_t tex; float w, h; } pc = {
        g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14], hx, hy, {g_fl.light[0], g_fl.light[1], g_fl.light[2], 1},
        {g_fl.fog[0], g_fl.fog[1], g_fl.fog[2], g_fl.fogterm[0]}, g_fl.fogterm[1], 0, (float)bb_w, (float)bb_h};
    _Static_assert(sizeof pc == 80, "push constants of flora.vert");
    VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
    if (nsh) { /* soft shades on the ground */
        rt_ao_write_set(g_fl.sset, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_NULL_HANDLE, g_fl.shade.buf);
        VkDescriptorImageInfo dii = {rt_sampler(), rt_depth_view(di), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fl.sset, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &lbi},
                                     {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fl.sset, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii}};
        vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
        to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        to_layout(fcb, &color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color.view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {bb_w, bb_h}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
        vkCmdBeginRendering(fcb, &ri);
        VkViewport vp = {0, (float)bb_h, (float)bb_w, -(float)bb_h, 0.0f, 1.0f};
        VkRect2D sc = {{0, 0}, {bb_w, bb_h}};
        vkCmdSetViewport(fcb, 0, 1, &vp);
        vkCmdSetScissor(fcb, 0, 1, &sc);
        vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fl.spipe);
        vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fl.slayout, 0, 1, &g_fl.sset, 0, NULL);
        vkCmdPushConstants(fcb, g_fl.slayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(fcb, 36, nsh, 0, 0);
        vkCmdEndRendering(fcb);
        rt_barrier(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
    }
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    rt_ao_write_set(g_fl.set, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_NULL_HANDLE, g_fl.vb.buf);
    rt_ao_write_set(g_fl.set, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_NULL_HANDLE, g_fl.inst.buf);
    VkDescriptorImageInfo ti[FL_TEX];
    for (int i = 0; i < FL_TEX; i++) ti[i] = (VkDescriptorImageInfo){samp, g_fl.tex[i < g_fl.ntex ? i : 0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fl.set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &lbi},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fl.set, .dstBinding = 3, .descriptorCount = FL_TEX, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = ti}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    gr_begin(color.view, di->view, 0, bb_w, bb_h, 1);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fl.pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fl.layout, 0, 1, &g_fl.set, 0, NULL);
    for (int i = 0; i < g_fl.nmodel; i++) {
        if (!per[i]) continue;
        for (int k = 0; k < g_fl.model[i].nmesh; k++) {
            const fl_mesh *m = &g_fl.model[i].mesh[k];
            pc.tex = (uint32_t)m->tex | (g_fl.model[i].kind == FL_BUSH ? 256u : 0u);
            vkCmdPushConstants(fcb, g_fl.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
            vkCmdDraw(fcb, m->count, per[i], m->first, at[i]);
            g_fl.tris += m->count / 3 * per[i];
        }
    }
    vkCmdEndRendering(fcb);
    if (timed) vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 3);
    if (getenv("HTA_VK_FLORALOG") && (!g_live || g_last_frame % 90 == 0)) fprintf(stderr, "flora: frame %u: %u of %u plants, %u triangles, %u shades, light %.2f %.2f %.2f\n", g_last_frame, nvis, g_fl.nplant, g_fl.tris, nsh, g_fl.light[0], g_fl.light[1], g_fl.light[2]);
}
