/* HD texture replacement: the background thread. For every uploaded level 0 it computes the hash of
   tools/texdump.py, looks for game/mods/<mod>/textures_hd/<hash>.png (mod load order), then
   out/texrep/hd/<hash>.png, reads it and makes the mip levels. With dump = 1 textures without a
   replacement are written to out/texrep/src/ for tools/texupscale.sh. */
#define _GNU_SOURCE
#include "hdtex.h"
#include <dirent.h>
#include <png.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define HD_MIN_SIZE 64          /* as tools/texdump.py: smaller in both dimensions is skipped */
#define HD_MAX_SIZE 4096
#define HD_MAX_BYTES (24u << 20) /* a replacement with its mips; the host's per-frame upload */
#define HD_QUEUED_MAX (256u << 20) /* finished pixels waiting for the host */
#define ALPHA_REF 105           /* the game's cut-out reference value */

typedef struct job {
    struct job *next;
    uint32_t id, gen, fmt, w, h, row, rows;
    uint8_t data[]; /* level 0, rows packed tightly */
} job_t;
typedef struct res {
    struct res *next;
    hd_result r;
} res_t;

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_work = PTHREAD_COND_INITIALIZER, g_done = PTHREAD_COND_INITIALIZER, g_room = PTHREAD_COND_INITIALIZER;
static job_t *g_jobs, **g_jobs_end = &g_jobs;
static res_t *g_res, **g_res_end = &g_res;
static size_t g_res_bytes;
static int g_working, g_started, g_dump;
static hd_counts g_c;
static int g_normals = 1;
static char g_root[1024];
static char g_dirs[64][1400];
static int g_ndirs;
static uint64_t *g_excl, *g_known; /* exclude.txt; hashes already in manifest.tsv or dumped */
static size_t g_nexcl, g_nknown, g_capknown;

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}

/* bytes of one row of level 0 and the number of rows; 0 for formats the library does not cover */
static int layout(uint32_t fmt, uint32_t w, uint32_t h, uint32_t *row, uint32_t *rows)
{
    uint32_t block = fmt == FOURCC('D', 'X', 'T', '1') ? 8
                     : (fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3') || fmt == FOURCC('D', 'X', 'T', '4') ||
                        fmt == FOURCC('D', 'X', 'T', '5')) ? 16 : 0;
    if (block) { *row = (w + 3) / 4 * block; *rows = (h + 3) / 4; return 1; }
    uint32_t bpp = (fmt == 21 || fmt == 22) ? 4 : (fmt >= 23 && fmt <= 26) || fmt == 51 ? 2 : (fmt == 28 || fmt == 50) ? 1 : 0;
    *row = w * bpp;
    *rows = h;
    return bpp != 0;
}

static uint64_t fnv1a64(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static void c565(uint32_t c, int *rgb)
{
    int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    rgb[0] = (r << 3) | (r >> 2);
    rgb[1] = (g << 2) | (g >> 4);
    rgb[2] = (b << 3) | (b >> 2);
}

/* level 0 -> RGBA8, channel mapping as tools/texdump.py */
static uint8_t *decode(const job_t *j)
{
    uint32_t w = j->w, h = j->h, fmt = j->fmt;
    uint8_t *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;
    int dxt1 = fmt == FOURCC('D', 'X', 'T', '1');
    int dxt3 = fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3');
    int dxt5 = fmt == FOURCC('D', 'X', 'T', '4') || fmt == FOURCC('D', 'X', 'T', '5');
    if (dxt1 || dxt3 || dxt5) {
        uint32_t bs = dxt1 ? 8 : 16;
        for (uint32_t by = 0; by < j->rows; by++)
            for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
                const uint8_t *blk = j->data + (size_t)by * j->row + (size_t)bx * bs, *col = blk + bs - 8;
                uint32_t c0 = col[0] | col[1] << 8, c1 = col[2] | col[3] << 8;
                uint32_t bits = col[4] | col[5] << 8 | col[6] << 16 | (uint32_t)col[7] << 24;
                int p[4][4] = {{0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}};
                c565(c0, p[0]);
                c565(c1, p[1]);
                for (int i = 0; i < 3; i++) {
                    p[2][i] = (2 * p[0][i] + p[1][i]) / 3;
                    p[3][i] = (p[0][i] + 2 * p[1][i]) / 3;
                    if (dxt1 && c0 <= c1) { p[2][i] = (p[0][i] + p[1][i]) / 2; p[3][i] = 0; }
                }
                if (dxt1 && c0 <= c1) p[3][3] = 0;
                uint32_t a[8] = {blk[0], blk[1]};
                uint64_t abits = 0;
                if (dxt5) {
                    if (a[0] > a[1])
                        for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7;
                    else {
                        for (int i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5;
                        a[6] = 0;
                        a[7] = 255;
                    }
                    for (int i = 0; i < 6; i++) abits |= (uint64_t)blk[2 + i] << (8 * i);
                }
                for (uint32_t k = 0; k < 16; k++) {
                    uint32_t x = bx * 4 + k % 4, y = by * 4 + k / 4;
                    if (x >= w || y >= h) continue;
                    uint8_t *o = out + ((size_t)y * w + x) * 4;
                    const int *c = p[(bits >> (2 * k)) & 3];
                    o[0] = (uint8_t)c[0];
                    o[1] = (uint8_t)c[1];
                    o[2] = (uint8_t)c[2];
                    o[3] = dxt3 ? (uint8_t)(((blk[k / 2] >> (4 * (k & 1))) & 15) * 17) : dxt5 ? (uint8_t)a[(abits >> (3 * k)) & 7] : (uint8_t)c[3];
                }
            }
        return out;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = j->data + (size_t)y * j->row;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *o = out + ((size_t)y * w + x) * 4;
            uint32_t v = (fmt >= 23 && fmt <= 26) ? (uint32_t)(s[x * 2] | s[x * 2 + 1] << 8) : 0;
            o[3] = 255;
            if (fmt == 21 || fmt == 22) {
                o[0] = s[x * 4 + 2];
                o[1] = s[x * 4 + 1];
                o[2] = s[x * 4];
                if (fmt == 21) o[3] = s[x * 4 + 3];
            } else if (fmt == 23) {
                int c[3];
                c565(v, c);
                o[0] = (uint8_t)c[0];
                o[1] = (uint8_t)c[1];
                o[2] = (uint8_t)c[2];
            } else if (fmt == 24 || fmt == 25) {
                for (int i = 0; i < 3; i++) {
                    uint32_t c = (v >> (10 - 5 * i)) & 31;
                    o[i] = (uint8_t)((c << 3) | (c >> 2));
                }
                if (fmt == 25) o[3] = (v >> 15) ? 255 : 0;
            } else if (fmt == 26) {
                o[0] = (uint8_t)(((v >> 8) & 15) * 17);
                o[1] = (uint8_t)(((v >> 4) & 15) * 17);
                o[2] = (uint8_t)((v & 15) * 17);
                o[3] = (uint8_t)((v >> 12) * 17);
            } else if (fmt == 28) {
                o[0] = o[1] = o[2] = 0;
                o[3] = s[x];
            } else if (fmt == 50) {
                o[0] = o[1] = o[2] = s[x];
            } else { /* A8L8 */
                o[0] = o[1] = o[2] = s[x * 2];
                o[3] = s[x * 2 + 1];
            }
        }
    }
    return out;
}

static int in_list(const uint64_t *l, size_t n, uint64_t h)
{
    for (size_t i = 0; i < n; i++)
        if (l[i] == h) return 1;
    return 0;
}

/* texture classes for the host (L2: which draws are vehicles): hashes of out/texrep/manifest.tsv files under models/vehicles,
   and a table texture id -> class filled by the worker for every texture it hashes */
static uint64_t *g_veh;
static uint8_t *g_vehcls;
static char **g_vehname;
static size_t g_nveh;
#define CLS_SLOTS 8192
static struct { uint32_t id; uint8_t cls; const char *name; uint64_t hash; float gr; } g_cls[CLS_SLOTS];

static void veh_load(const char *root)
{
    char path[1300];
    /* the list in the repository (hash, name), so that it also works without a texture dump of one's own */
    snprintf(path, sizeof path, "%s/vk/host/texclass.tsv", root);
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(path, sizeof path, "%s/out/texrep/manifest.tsv", root);
        f = fopen(path, "r");
    }
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        if (strspn(line, "0123456789abcdef") != 16) continue;
        char *last = strrchr(line, '\t');
        if (!last) continue;
        last++;
        int cls = 0;
        const char *base = strrchr(last, '/');
        base = base ? base + 1 : last;
        if (!strncmp(last, "models/vehicles", 15)) cls = 1;
        else if (!strncmp(last, "tiles/", 6)) cls = !strncmp(base, "mask", 4) ? 7 /* L4: the terrain's blend mask */
                  : strstr(base, "rock") || strstr(base, "ston") || strstr(base, "pebble") || strstr(base, "snow") || strstr(base, "water") ? 4 /* no grass on it */
                  : strstr(base, "ground_fall") || strstr(last, "region2/grass_3.") ? 8 /* ploughed fields: only crops */
                  : strstr(base, "grass") ? 2 : strstr(base, "ground") ? 6 /* soil: grass where the colour map is green */ : 4;
        else if (!strncmp(last, "maps/", 5)) cls = 9; /* the colour map of a level; the name kept is the level's folder */
        else if (!strncmp(last, "models/textures/nature/", 23) && (strstr(base, "tree") || strstr(base, "dub") || strstr(base, "elka") || strstr(base, "sosna") || strstr(base, "listv")))
            cls = 10; /* trees: their draws carry the colour of plants at this time of day */
        else if (strstr(last, "models/roads/")) cls = 5; /* L4: road strips */
        else if (strstr(last, "/dribs/") && (strstr(base, "grass") || strstr(base, "fern"))) cls = 3;   /* L4: the game's own blade textures */
        if (!cls) continue;
        g_veh = realloc(g_veh, (g_nveh + 1) * sizeof *g_veh);
        g_vehcls = realloc(g_vehcls, g_nveh + 1);
        g_vehcls[g_nveh] = (uint8_t)cls;
        g_vehname = realloc(g_vehname, (g_nveh + 1) * sizeof *g_vehname);
        g_vehname[g_nveh] = strdup(cls == 9 ? last + 5 : base);
        if (cls == 9) { char *sl = strchr(g_vehname[g_nveh], '/'); if (sl) *sl = 0; }
        { char *nl = strchr(g_vehname[g_nveh], '\n'); if (nl) *nl = 0; char *sc = strchr(g_vehname[g_nveh], ';'); if (sc) *sc = 0; }
        g_veh[g_nveh++] = strtoull(line, NULL, 16);
    }
    fclose(f);
}

static void cls_set(uint32_t id, int cls, const char *name, uint64_t hash, float gr)
{
    pthread_mutex_lock(&g_mx);
    uint32_t i = (id >> 3) * 2654435761u & (CLS_SLOTS - 1);
    for (int k = 0; k < 64 && g_cls[i].id && g_cls[i].id != id; k++) i = (i + 1) & (CLS_SLOTS - 1);
    g_cls[i].id = id;
    g_cls[i].cls = (uint8_t)cls;
    g_cls[i].name = name;
    g_cls[i].hash = hash;
    g_cls[i].gr = gr;
    pthread_mutex_unlock(&g_mx);
}

const char *hd_tex_name(uint32_t id)
{
    const char *n = NULL;
    pthread_mutex_lock(&g_mx);
    uint32_t i = (id >> 3) * 2654435761u & (CLS_SLOTS - 1);
    for (int k = 0; k < 64 && g_cls[i].id; k++) {
        if (g_cls[i].id == id) { n = g_cls[i].name; break; }
        i = (i + 1) & (CLS_SLOTS - 1);
    }
    pthread_mutex_unlock(&g_mx);
    return n;
}

uint64_t hd_tex_hash(uint32_t id)
{
    uint64_t h = 0;
    pthread_mutex_lock(&g_mx);
    uint32_t i = (id >> 3) * 2654435761u & (CLS_SLOTS - 1);
    for (int k = 0; k < 64 && g_cls[i].id; k++) {
        if (g_cls[i].id == id) { h = g_cls[i].hash; break; }
        i = (i + 1) & (CLS_SLOTS - 1);
    }
    pthread_mutex_unlock(&g_mx);
    return h;
}

float hd_tex_greenred(uint32_t id)
{
    float g = 0;
    pthread_mutex_lock(&g_mx);
    uint32_t i = (id >> 3) * 2654435761u & (CLS_SLOTS - 1);
    for (int k = 0; k < 64 && g_cls[i].id; k++) {
        if (g_cls[i].id == id) { g = g_cls[i].gr; break; }
        i = (i + 1) & (CLS_SLOTS - 1);
    }
    pthread_mutex_unlock(&g_mx);
    return g;
}

int hd_tex_class(uint32_t id)
{
    int c = 0;
    pthread_mutex_lock(&g_mx);
    uint32_t i = (id >> 3) * 2654435761u & (CLS_SLOTS - 1);
    for (int k = 0; k < 64 && g_cls[i].id; k++) {
        if (g_cls[i].id == id) { c = g_cls[i].cls; break; }
        i = (i + 1) & (CLS_SLOTS - 1);
    }
    pthread_mutex_unlock(&g_mx);
    return c;
}

static void known_add(uint64_t h)
{
    if (g_nknown == g_capknown) {
        g_capknown = g_capknown ? g_capknown * 2 : 512;
        g_known = realloc(g_known, g_capknown * sizeof *g_known);
    }
    g_known[g_nknown++] = h;
}

/* the first 16 hex digits of every line of a text file */
static void read_hashes(const char *path, void (*add)(uint64_t))
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (strspn(line, "0123456789abcdef") != 16) continue;
        add(strtoull(line, NULL, 16));
    }
    fclose(f);
}

static void excl_add(uint64_t h)
{
    g_excl = realloc(g_excl, (g_nexcl + 1) * sizeof *g_excl);
    g_excl[g_nexcl++] = h;
}

static void add_dir(const char *mod)
{
    if (g_ndirs < 63) snprintf(g_dirs[g_ndirs++], sizeof g_dirs[0], "%s/game/mods/%s/textures_hd", g_root, mod);
}

/* mods in the mod loader's order (mods/modlist.txt, else by name), then the library */
static void find_dirs(void)
{
    char path[1300];
    snprintf(path, sizeof path, "%s/game/mods/modlist.txt", g_root);
    FILE *f = fopen(path, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *s = line + strspn(line, " \t");
            s[strcspn(s, "\r\n")] = 0;
            if (*s && *s != '#' && *s != '-') add_dir(s);
        }
        fclose(f);
    } else {
        struct dirent **names;
        snprintf(path, sizeof path, "%s/game/mods", g_root);
        int n = scandir(path, &names, NULL, alphasort);
        for (int i = 0; i < n; i++) {
            if (names[i]->d_name[0] != '.') add_dir(names[i]->d_name);
            free(names[i]);
        }
        if (n >= 0) free(names);
    }
    snprintf(g_dirs[g_ndirs++], sizeof g_dirs[0], "%s/out/texrep/hd", g_root);
}

/* all levels of a w x h RGBA8 image: box filter on the stored values (as the game's own mips) */
static uint8_t *make_mips(uint8_t *base, uint32_t w, uint32_t h, uint32_t *levels, size_t *bytes)
{
    size_t total = 0;
    uint32_t n = 0;
    for (uint32_t x = w, y = h;; x = x > 1 ? x / 2 : 1, y = y > 1 ? y / 2 : 1) {
        total += (size_t)x * y * 4;
        n++;
        if (x == 1 && y == 1) break;
    }
    uint8_t *px = realloc(base, total);
    if (!px) { free(base); return NULL; }
    uint8_t *src = px;
    uint32_t sw = w, sh = h;
    for (uint32_t l = 1; l < n; l++) {
        uint8_t *dst = src + (size_t)sw * sh * 4;
        uint32_t dw = sw > 1 ? sw / 2 : 1, dh = sh > 1 ? sh / 2 : 1;
        for (uint32_t y = 0; y < dh; y++) {
            const uint8_t *r0 = src + (size_t)(2 * y < sh ? 2 * y : sh - 1) * sw * 4;
            const uint8_t *r1 = src + (size_t)(2 * y + 1 < sh ? 2 * y + 1 : sh - 1) * sw * 4;
            for (uint32_t x = 0; x < dw; x++) {
                uint32_t x0 = 2 * x < sw ? 2 * x : sw - 1, x1 = 2 * x + 1 < sw ? 2 * x + 1 : sw - 1;
                for (int c = 0; c < 4; c++)
                    dst[((size_t)y * dw + x) * 4 + c] = (uint8_t)((r0[x0 * 4 + c] + r0[x1 * 4 + c] + r1[x0 * 4 + c] + r1[x1 * 4 + c] + 2) / 4);
            }
        }
        src = dst;
        sw = dw;
        sh = dh;
    }
    *levels = n;
    *bytes = total;
    return px;
}

static uint8_t *read_png(const char *path, uint32_t *w, uint32_t *h)
{
    png_image im;
    memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&im, path)) return NULL;
    im.format = PNG_FORMAT_RGBA;
    uint8_t *px = (im.width && im.height && im.width <= HD_MAX_SIZE && im.height <= HD_MAX_SIZE) ? malloc(PNG_IMAGE_SIZE(im)) : NULL;
    if (!px || !png_image_finish_read(&im, NULL, px, 0, NULL)) {
        png_image_free(&im);
        free(px);
        return NULL;
    }
    *w = im.width;
    *h = im.height;
    return px;
}

/* HTA_VK_TEXDUMP: the texture as out/texrep/src/<hash>.png plus a manifest line */
static void dump_texture(const job_t *j, uint64_t hash)
{
    uint8_t *px = decode(j);
    if (!px) return;
    char path[1300];
    snprintf(path, sizeof path, "%s/out", g_root);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/out/texrep", g_root);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/out/texrep/src", g_root);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/out/texrep/src/%016llx.png", g_root, (unsigned long long)hash);
    png_image im;
    memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    im.width = j->w;
    im.height = j->h;
    im.format = PNG_FORMAT_RGBA;
    if (png_image_write_to_file(&im, path, 0, px, 0, NULL)) {
        size_t cut = 0, soft = 0, n = (size_t)j->w * j->h;
        for (size_t i = 0; i < n; i++) {
            cut += px[i * 4 + 3] <= ALPHA_REF;
            soft += px[i * 4 + 3] != 255;
        }
        snprintf(path, sizeof path, "%s/out/texrep/manifest.tsv", g_root);
        FILE *f = fopen(path, "a");
        if (f) {
            char name[8] = "";
            if (j->fmt > 255) memcpy(name, &j->fmt, 4);
            else {
                static const char *const plain[] = {"A8R8G8B8", "X8R8G8B8", "R5G6B5", "X1R5G5B5", "A1R5G5B5", "A4R4G4B4"};
                snprintf(name, sizeof name, "%.7s", j->fmt >= 21 && j->fmt <= 26 ? plain[j->fmt - 21] : j->fmt == 28 ? "A8" : j->fmt == 50 ? "L8" : "A8L8");
            }
            if (ftell(f) == 0) fprintf(f, "hash\tw\th\tformat\tformat_name\talpha\tcount\tstreams\tatest\tblend\n");
            /* atest: whether draws alpha test it is not known here - transparent texels stand for it */
            fprintf(f, "%016llx\t%u\t%u\t%u\t%s\t%d\t1\thost\t%d\t0\n", (unsigned long long)hash, j->w, j->h, j->fmt, name, soft != 0, cut * 1000 > n);
            fclose(f);
        }
        pthread_mutex_lock(&g_mx);
        g_c.dumped++;
        pthread_mutex_unlock(&g_mx);
    }
    free(px);
}

static res_t *run_job(const job_t *j)
{
    uint32_t head[3] = {j->fmt, j->w, j->h};
    uint64_t hash = fnv1a64(fnv1a64(0xcbf29ce484222325ull, head, sizeof head), j->data, (size_t)j->row * j->rows);
    static int log = -1;
    if (log < 0) log = getenv("HTA_VK_HDLOG") != NULL;
    {
        int cls = 0;
        const char *nm = NULL;
        for (size_t i = 0; i < g_nveh; i++)
            if (g_veh[i] == hash) { cls = g_vehcls[i]; nm = g_vehname[i]; break; }
        float gr = 0;
        if ((!cls || cls == 9) && j->fmt == 827611204u && j->w == j->h && j->w >= 512) { /* DXT1, maybe the colour map of the level: mean green / mean red */
            double r = 0, g = 0;
            for (uint32_t y = 0; y < j->rows; y++)
                for (uint32_t x = 0; x + 8 <= j->row; x += 8) {
                    const uint8_t *b = (const uint8_t *)j->data + (size_t)y * j->row + x;
                    uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
                    r += ((c0 >> 11) + (c1 >> 11)) / 31.0;
                    g += (((c0 >> 5) & 63) + ((c1 >> 5) & 63)) / 63.0;
                }
            gr = r > 0 ? (float)(g / r) : 0;
        }
        cls_set(j->id, cls, nm, hash, gr);
    }
    if (in_list(g_excl, g_nexcl, hash)) {
        if (log) fprintf(stderr, "hdtex: %016llx %ux%u excluded\n", (unsigned long long)hash, j->w, j->h);
        pthread_mutex_lock(&g_mx);
        g_c.excluded++;
        pthread_mutex_unlock(&g_mx);
        return NULL;
    }
    char path[1400];
    int found = 0;
    for (int i = 0; i < g_ndirs && !found; i++) {
        snprintf(path, sizeof path, "%.1300s/%016llx.png", g_dirs[i], (unsigned long long)hash);
        struct stat st;
        found = stat(path, &st) == 0;
    }
    if (log) fprintf(stderr, "hdtex: %016llx %ux%u %s\n", (unsigned long long)hash, j->w, j->h, found ? "replaced" : "no file");
    if (!found) {
        pthread_mutex_lock(&g_mx);
        g_c.missing++;
        pthread_mutex_unlock(&g_mx);
        if (g_dump && !in_list(g_known, g_nknown, hash)) {
            known_add(hash);
            dump_texture(j, hash);
        }
        return NULL;
    }
    double t0 = now_ms();
    uint32_t w = 0, h = 0, levels = 0;
    size_t bytes = 0;
    uint8_t *px = read_png(path, &w, &h);
    if (px && (uint64_t)w * h * 16 / 3 > HD_MAX_BYTES) {
        free(px); /* too large to upload in one frame (above 2048^2) */
        px = NULL;
    }
    if (px) px = make_mips(px, w, h, &levels, &bytes);
    uint32_t nw = 0, nh = 0, nlev = 0;
    size_t noff = 0;
    if (px && g_normals) { /* <hash>_n.png next to the colour image (tools/texnormal.py) */
        char np[1500];
        size_t pl = strlen(path);
        snprintf(np, sizeof np, "%.*s_n.png", (int)(pl > 4 ? pl - 4 : pl), path);
        struct stat st;
        if (stat(np, &st) == 0) {
            uint8_t *npx = read_png(np, &nw, &nh);
            size_t nb = 0;
            if (npx && nw <= 1024 && nh <= 1024) npx = make_mips(npx, nw, nh, &nlev, &nb);
            else { free(npx); npx = NULL; }
            if (npx) {
                uint8_t *both = realloc(px, bytes + nb);
                if (both) { px = both; memcpy(px + bytes, npx, nb); noff = bytes; bytes += nb; }
                else { nw = nh = nlev = 0; }
                free(npx);
            } else nw = nh = nlev = 0;
        }
    }
    res_t *r = px ? calloc(1, sizeof *r) : NULL;
    pthread_mutex_lock(&g_mx);
    if (r) {
        g_c.found++;
        g_c.decode_ms += now_ms() - t0;
    } else g_c.failed++;
    pthread_mutex_unlock(&g_mx);
    if (!r) {
        fprintf(stderr, "hdtex: cannot read %s\n", path);
        free(px);
        return NULL;
    }
    r->r = (hd_result){j->id, j->gen, w, h, levels, hash, px, bytes, nw, nh, nlev, noff};
    return r;
}

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_mx);
    for (;;) {
        while (!g_jobs) pthread_cond_wait(&g_work, &g_mx);
        job_t *j = g_jobs;
        g_jobs = j->next;
        if (!g_jobs) g_jobs_end = &g_jobs;
        g_working = 1;
        pthread_mutex_unlock(&g_mx);
        res_t *r = run_job(j);
        free(j);
        pthread_mutex_lock(&g_mx);
        if (r) {
            while (g_res_bytes && g_res_bytes + r->r.bytes > HD_QUEUED_MAX) pthread_cond_wait(&g_room, &g_mx);
            *g_res_end = r;
            g_res_end = &r->next;
            g_res_bytes += r->r.bytes;
        }
        g_working = 0;
        pthread_cond_broadcast(&g_done);
    }
    return NULL;
}

void hd_normals(int on) { g_normals = on; }

void hd_start(const char *root, int dump)
{
    if (g_started) return;
    g_started = 1;
    g_dump = dump;
    snprintf(g_root, sizeof g_root, "%s", root);
    find_dirs();
    char path[1300];
    snprintf(path, sizeof path, "%s/out/texrep/exclude.txt", g_root);
    read_hashes(path, excl_add);
    veh_load(g_root);
    if (dump) {
        snprintf(path, sizeof path, "%s/out/texrep/manifest.tsv", g_root);
        read_hashes(path, known_add);
    }
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL)) { g_started = 0; return; }
    pthread_detach(t);
}

void hd_submit(uint32_t id, uint32_t gen, uint32_t fmt, uint32_t w, uint32_t h, uint32_t pitch, const uint8_t *data, uint32_t n)
{
    uint32_t row, rows;
    if (!g_started || (w < HD_MIN_SIZE && h < HD_MIN_SIZE) || w > HD_MAX_SIZE || h > HD_MAX_SIZE || !layout(fmt, w, h, &row, &rows)) return;
    if (pitch < row || (uint64_t)pitch * (rows - 1) + row > n) return;
    job_t *j = malloc(sizeof *j + (size_t)row * rows);
    if (!j) return;
    *j = (job_t){NULL, id, gen, fmt, w, h, row, rows};
    for (uint32_t y = 0; y < rows; y++) memcpy(j->data + (size_t)y * row, data + (size_t)y * pitch, row);
    pthread_mutex_lock(&g_mx);
    g_c.jobs++;
    *g_jobs_end = j;
    g_jobs_end = &j->next;
    pthread_cond_signal(&g_work);
    pthread_mutex_unlock(&g_mx);
}

int hd_poll(hd_result *out, size_t max_bytes, int wait)
{
    int got = 0;
    pthread_mutex_lock(&g_mx);
    while (wait && !g_res && (g_jobs || g_working)) pthread_cond_wait(&g_done, &g_mx);
    res_t *r = g_res;
    if (r && r->r.bytes <= max_bytes) {
        g_res = r->next;
        if (!g_res) g_res_end = &g_res;
        g_res_bytes -= r->r.bytes;
        *out = r->r;
        free(r);
        got = 1;
        pthread_cond_signal(&g_room);
    }
    pthread_mutex_unlock(&g_mx);
    return got;
}

int hd_busy(void)
{
    pthread_mutex_lock(&g_mx);
    int b = g_jobs || g_working || g_res;
    pthread_mutex_unlock(&g_mx);
    return b;
}

void hd_get_counts(hd_counts *c)
{
    pthread_mutex_lock(&g_mx);
    *c = g_c;
    pthread_mutex_unlock(&g_mx);
}
