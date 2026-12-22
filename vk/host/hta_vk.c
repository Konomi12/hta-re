/*
 * hta-vk: Vulkan renderer host for Hard Truck Apocalypse (hta-re).
 *
 * Stage 1: replays a recorded D3D9 command stream (proxy/stream.c, HTA_STREAM) offscreen and
 * writes every presented frame as PPM. Draws to the back buffer are rendered with the game's
 * own shaders translated by tools/dxso2glsl.py; draws into render-target textures and the
 * fixed-function pipeline come in the next stages.
 *
 * usage: hta_vk stream.bin out_dir [repo_root]
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "stream.h"
#include "ring.h"
#include "hdtex.h"
#include "look_params.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <time.h>
#include <math.h>

/* live mode (window) */
static int g_live;
static SDL_Window *g_window;
static int g_menu_open;         /* F1 settings menu */
static void mouse_update(void); /* mouse capture follows the game's cursor */
static int g_win_show = -1; /* user32 ShowCursor state of the game (-1 unknown): 0 while driving, 1 in menus */
static int g_mouse_override; /* 0 follow the game, 1 force released, 2 force captured */
typedef struct {
    int upscaler;   /* 0 off (bilinear), 1 FSR 1, 2 DLSS */
    int quality;    /* render scale: 0 native, 1 quality 67%, 2 balanced 58%, 3 performance 50%, 4 ultra perf 33% */
    int sharpness;  /* RCAS 0..10 (0 = sharpest) */
    int vsync;      /* 0 off (mailbox), 1 on (fifo) */
    int fullscreen;
    int fps_limit;  /* 0 none, else frames per second */
    int pad_sens;   /* gamepad right stick speed 1..10 */
    int rt;         /* ray tracing mode: 0 off, 1 shadows, 2 shadows + ambient occlusion */
    int rt_shadow;  /* shadow strength 0..10 */
    int rt_ao;      /* ambient occlusion strength 0..10 */
    int fog;        /* volumetric fog and sun shafts 0..10 (0 off); on in the live game by default */
    int grade;      /* colour grading style: GRADE_*, 0 the original colours */
    int grade_str;  /* its strength 0..10 */
    int hdtex;      /* HD textures (read at startup) */
    int nrm;        /* L1: relief from normal maps 0..10 (0 off, 5 = the maps as made); the maps are read at startup */
    int head;       /* L2: headlights 0..10 (0 off); lit when the sun is low */
    int sky;        /* L3: better sky 0..10 (0 off) */
    int grass;      /* L4: dense grass 0..10 (0 off) */
    int flora;      /* L5: added bushes and trees 0..10 (0 off, 5 all of them, above: seen from farther) */
    int air;        /* L5: dust, leaves, motes and birds 0..10 (0 off) */
} hta_settings;
static hta_settings g_set = {1, 0, 2, 0, 0, 0, 5, 0, 5, 6, 0, 0, 5, 0, 0, 0}; /* fog, grading and HD textures off until the settings are loaded: replays stay as before */
#define FOG_DEFAULT 4
enum { GRADE_OFF, GRADE_NATURAL, GRADE_WARM, GRADE_COOL, GRADE_FILE, GRADE_COUNT };
#define GRADE_DEFAULT GRADE_NATURAL
#define HDTEX_DEFAULT 1
#define NRM_DEFAULT 5
#define HEAD_DEFAULT 5
#define SKY_DEFAULT 5
#define GRASS_DEFAULT 5
#define FLORA_DEFAULT 5
#define AIR_DEFAULT 5
static int look_grass_level(void);
static int look_flora_level(void);
static int look_air_level(void);
static float smoothstep_f(float a, float b, float x);
static int look_sky_level(void);
static int look_nrm_level(void);
static void relief_prebuild(const char *sbase);
static void relief_prebuild_all(void);
static int look_head_level(void);
static int look_any(void);
static int look_update(void);
#define RT_MODES 3
static const char *k_rt[RT_MODES] = {"wyl.", "cienie", "cienie + AO"};
static const float k_scale[5] = {1.0f, 0.667f, 0.58f, 0.5f, 0.333f};
static const char *k_quality[5] = {"Native (100%)", "Quality (67%)", "Balanced (58%)", "Performance (50%)", "Ultra perf. (33%)"};
static const int k_fps[5] = {0, 60, 120, 144, 240};
static int g_present_dirty; /* vsync changed: recreate swapchain */
static ring_header *g_ring_hdr;
/* DLSS (dlss.cpp or dlss_stub.c) */
int hta_dlss_required_extensions(unsigned *ni, const char ***inst, unsigned *nd, const char ***devx);
int hta_dlss_init(VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, const char *, const char *);
int hta_dlss_available(void);
int hta_dlss_create(VkCommandBuffer, unsigned, unsigned, unsigned, unsigned, int);
int hta_dlss_eval(VkCommandBuffer, VkImage, VkImageView, VkFormat, VkImage, VkImageView, VkFormat, VkImage, VkImageView, VkFormat,
                  VkImage, VkImageView, VkFormat, float, float, int, float);
static int g_dlss_exts_ok;
static int g_dlss_on, g_post;
static uint32_t g_dlss_index; /* counts DLSS frames (jitter phase, per-frame validity) */
static int g_scene_depth_draws; /* depth-tested draws into the back buffer this frame (before scene_end) */
static int g_scene_done;        /* scene_end() already ran this frame */
static int g_ck_post;           /* diagnostics: the first draw after scene_end() has been marked */
/* ray tracing (docs/RT_PLAN.md) */
static int g_rt_supported;      /* ray query + acceleration structures are enabled on the device */
static uint32_t g_rt_scratch_align;
static uint32_t g_rt_max_geoms, g_rt_max_prims; /* device limits of one bottom-level structure */
#define RT_MAX_TEXTURES 1024 /* cut-out textures per frame; same value in the Makefile (shaders) */
static int g_rt_on;             /* RT mode of this frame (0 off) */
static int g_fog_on;            /* volumetric fog this frame */
static int g_rt_build;          /* this frame builds the TLAS (ray tracing or fog; grass only captures) */
static int g_rt_geo;            /* this frame captures the geometry and builds the TLAS (ray tracing or fog) */
static float fog_strength(void);
static int grade_style(void);
static float grade_strength(void);
static int grade_file_available(void);
static int g_grade_on;          /* colour grading this frame */
static void scene_end(void);
static void rt_begin_frame(void);
static void rt_observe_draw(void);
static int prim_vertices(uint32_t pt, uint32_t n);
static void rt_debug_write(uint32_t frame);
static void rt_points_write(uint32_t frame);
static void rt_vis_write(uint32_t frame);
static void rt_mask_write(uint32_t frame);
static void rt_ao_write(uint32_t frame);
static void rt_timing(uint32_t frame);
static void rt_live_timing(void);
static double g_rt_ms;  /* live statistics (rt_live_timing) */
static int g_rt_frames;
/* HTA_VK_RTDEBUG (replay): 1 = view-space depth reconstructed from the depth buffer,
   2 = captured vertices projected back onto the frame, 3 = primary rays vs the depth buffer, 4 = shadow mask, 5 = ambient occlusion */
static int rt_debug(void) { static int t = -1; if (t < 0) t = getenv("HTA_VK_RTDEBUG") ? atoi(getenv("HTA_VK_RTDEBUG")) : 0; return t; }
static int rt_mode(void);
static int g_mv_on;    /* this frame records per-object motion vectors into g_mv (DLSS, or HTA_VK_MVTEST) */
static int g_pass_mv;  /* the active pass has g_mv as colour attachment 1 */
static float g_jx, g_jy;
static void dlss_point(void);
static void dlss_begin_frame(void);
static int dlss_trace(void);
static void set_game_cursor(const uint32_t *hdr, const uint8_t *px);
static void show_game_cursor(int show);
static void game_mouse_mode(int clip, int show, int capture);
static uint32_t g_last_frame; /* last frame number seen in the stream */
/* after the DLSS point the back buffer is g_final: game viewports (render pixels) are scaled */
static float post_sx(void);
static float post_sy(void);
static double now_s(void);
static double g_t_pipe, g_t_shader; static int g_n_pipe, g_n_shader; /* this frame: pipeline / shader creation (hitch report) */
static void hitch_report(uint32_t frame, double frame_s);
static double g_t_gpu, g_t_idle;
static double g_f_idle, g_f_gpu, g_f_events; /* this frame (hitch report) */
static double g_win_bytes; static uint32_t g_win_ops[64]; static double g_win_opbytes[64];
static void in_push(uint32_t type, uint32_t a, uint32_t b);
static VkSurfaceKHR g_surface;

/* ---- GPU crash diagnostics: where was the GPU when it failed? ----
   VK_NV_device_diagnostic_checkpoints markers are recorded into the command buffers; after a device loss
   (or a fence that never signals) the last markers each pipeline stage reached are printed.
   VK_EXT_device_fault adds what the driver knows about the fault. HTA_NO_DIAG=1 turns both off. */
enum { CK_FRAME = 1, CK_ONCE, CK_DRAW, CK_SCENE_END, CK_MV, CK_CAPTURE, CK_AS_BUILD, CK_TLAS_BUILD, CK_AS_DONE, CK_SHADOWS,
       CK_SHADOWS_DONE, CK_AO, CK_AO_DONE, CK_DLSS_EVAL, CK_DLSS_DONE, CK_RCAS, CK_RCAS_DONE, CK_SCENE_DONE, CK_POST, CK_FSR,
       CK_PRESENT, CK_FRAME_END, CK_FOG, CK_FOG_DONE, CK_GRADE, CK_GRADE_DONE, CK_HD, CK_STRETCH, CK_COUNT };
static const char *const k_ckpt[CK_COUNT] = {
    "?", "frame begin", "one-off upload", "draw", "scene_end", "motion vectors", "RT capture finish", "BLAS build", "TLAS build",
    "acceleration structures done", "RT shadows", "RT shadows done", "RT ambient occlusion", "RT ambient occlusion done",
    "DLSS evaluate (NGX)", "DLSS evaluate done", "RCAS", "RCAS done", "scene_end done", "game post-processing / HUD", "FSR",
    "present (window blit)", "frame command buffer end", "volumetric fog", "volumetric fog done", "colour grading", "colour grading done", "HD textures uploaded", "StretchRect"};
static PFN_vkCmdSetCheckpointNV pfn_ckpt;
static PFN_vkGetQueueCheckpointDataNV pfn_ckpt_data;
static PFN_vkGetDeviceFaultInfoEXT pfn_fault_info;
static uint32_t g_ckpt_frame; /* stream frame number, stored in every marker */
static void ckpt(VkCommandBuffer cb, int id, uint32_t detail)
{
    /* the marker is a value, not a pointer to memory: frame << 32 | detail << 8 | id */
    if (pfn_ckpt && cb)
        pfn_ckpt(cb, (const void *)(uintptr_t)(((uint64_t)g_ckpt_frame << 32) | ((uint64_t)(detail & 0xFFFFFF) << 8) | (uint64_t)id));
}
static void gpu_report(const char *where, VkResult r);

#define CHECK(x)                                                                              \
    do {                                                                                      \
        VkResult _r = (x);                                                                    \
        if (_r != VK_SUCCESS) {                                                               \
            if (_r == VK_ERROR_DEVICE_LOST) gpu_report(#x, _r);                               \
            die("%s:%d: %s = %d", __FILE__, __LINE__, #x, _r);                                \
        }                                                                                     \
    } while (0)

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static const char *g_root = ".";
static const char *g_outdir = ".";

/* ================= Vulkan core ================= */
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkCommandPool cpool;
static VkPhysicalDeviceMemoryProperties memprops;

static const char *vk_failure(VkResult r)
{
    return r == VK_TIMEOUT ? "VK_TIMEOUT (the work did not finish in time)" : r == VK_ERROR_DEVICE_LOST ? "VK_ERROR_DEVICE_LOST" : "error";
}

static void gpu_report(const char *where, VkResult r)
{
    static int done;
    if (done++) return;
    fprintf(stderr, "hta-vk: GPU FAILURE at %s, frame %u: %s (%d)\n", where, g_ckpt_frame, vk_failure(r), r);
    fflush(stderr);
    if (pfn_ckpt_data && queue) {
        uint32_t n = 0;
        pfn_ckpt_data(queue, &n, NULL);
        VkCheckpointDataNV d[32];
        if (n > 32) n = 32;
        for (uint32_t i = 0; i < n; i++) d[i] = (VkCheckpointDataNV){VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV};
        if (n) pfn_ckpt_data(queue, &n, d);
        fprintf(stderr, "hta-vk: %u checkpoint(s) (last marker each pipeline stage reached):\n", n);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t v = (uint64_t)(uintptr_t)d[i].pCheckpointMarker;
            uint32_t id = (uint32_t)(v & 0xFF);
            fprintf(stderr, "hta-vk:   stage 0x%08x: %s (frame %u, detail %u)\n", (unsigned)d[i].stage, id < CK_COUNT ? k_ckpt[id] : "?",
                    (uint32_t)(v >> 32), (uint32_t)((v >> 8) & 0xFFFFFF));
        }
    } else
        fprintf(stderr, "hta-vk: no checkpoint data (VK_NV_device_diagnostic_checkpoints not enabled)\n");
    if (pfn_fault_info && r == VK_ERROR_DEVICE_LOST) {
        VkDeviceFaultCountsEXT c = {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (pfn_fault_info(dev, &c, NULL) >= 0) {
            VkDeviceFaultAddressInfoEXT addr[16];
            VkDeviceFaultVendorInfoEXT ven[16];
            if (c.addressInfoCount > 16) c.addressInfoCount = 16;
            if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
            c.vendorBinarySize = 0;
            VkDeviceFaultInfoEXT info = {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = ven};
            if (pfn_fault_info(dev, &c, &info) >= 0) {
                fprintf(stderr, "hta-vk: device fault: %s\n", info.description);
                for (uint32_t i = 0; i < c.addressInfoCount; i++)
                    fprintf(stderr, "hta-vk:   address type %d at 0x%llx (precision 0x%llx)\n", (int)addr[i].addressType,
                            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
                for (uint32_t i = 0; i < c.vendorInfoCount; i++)
                    fprintf(stderr, "hta-vk:   vendor: %s (code 0x%llx, data 0x%llx)\n", ven[i].description,
                            (unsigned long long)ven[i].vendorFaultCode, (unsigned long long)ven[i].vendorFaultData);
            }
        }
    }
    fflush(stderr);
}

/* wait for a submitted frame; on failure print the diagnostics and stop submitting */
static void wait_frame_fence(VkFence f, const char *where)
{
    /* 2 s is far more than any frame needs; HTA_VK_FENCE_S raises it for replays under GPU-assisted
       validation, where a frame on the CPU device takes much longer */
    static uint64_t first;
    if (!first) first = (getenv("HTA_VK_FENCE_S") ? (uint64_t)atoi(getenv("HTA_VK_FENCE_S")) : 2) * 1000000000ull;
    VkResult r = vkWaitForFences(dev, 1, &f, VK_TRUE, first);
    if (r == VK_SUCCESS) return;
    if (r == VK_TIMEOUT) { /* nothing more is submitted; give the driver time to declare the device lost */
        VkResult r2 = vkWaitForFences(dev, 1, &f, VK_TRUE, 3000000000ull);
        if (r2 == VK_ERROR_DEVICE_LOST) r = r2;
    }
    gpu_report(where, r);
    die("GPU work did not finish: %s (%d) at %s - aborting to protect the system", vk_failure(r), r, where);
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    die("no memory type");
    return 0;
}

/* memory for read-backs: the CPU reads it, so it must be cached (reading write-combined memory takes ~0.6 s per 1440p frame) */
static uint32_t mem_type_readback(uint32_t bits)
{
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return mem_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    VkDeviceSize size;
} buffer_t;

static buffer_t make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, int host)
{
    buffer_t b = {0};
    b.size = size;
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
    CHECK(vkCreateBuffer(dev, &ci, NULL, &b.buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b.buf, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                               .memoryTypeIndex = mem_type(mr.memoryTypeBits, host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                                                                    : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (host && usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT) ai.memoryTypeIndex = mem_type_readback(mr.memoryTypeBits);
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ai.pNext = &af;
    CHECK(vkAllocateMemory(dev, &ai, NULL, &b.mem));
    CHECK(vkBindBufferMemory(dev, b.buf, b.mem, 0));
    if (host) CHECK(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map));
    return b;
}

static void free_buffer(buffer_t *b)
{
    if (!b->buf) return;
    vkDestroyBuffer(dev, b->buf, NULL);
    vkFreeMemory(dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    uint32_t w, h, levels, layers;
    VkImageLayout layout;
    VkImageAspectFlags aspect;
    uint32_t serial; /* unique per image: views cached elsewhere compare this, handles are reused */
} image_t;
static image_t g_final; /* DLSS output / post-processing target (output resolution) */

static image_t make_image(VkFormat fmt, uint32_t w, uint32_t h, uint32_t levels, int cube, VkImageUsageFlags usage,
                          VkImageAspectFlags aspect, VkComponentMapping swz)
{
    image_t im = {0};
    static uint32_t serial;
    im.serial = ++serial;
    im.fmt = fmt;
    im.w = w;
    im.h = h;
    im.levels = levels;
    im.layers = cube ? 6 : 1;
    im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    im.aspect = aspect;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1}, .mipLevels = levels,
                            .arrayLayers = im.layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    CHECK(vkCreateImage(dev, &ci, NULL, &im.img));
    if (getenv("HTA_VK_IMGLOG")) fprintf(stderr, "imglog: image 0x%llx %ux%u fmt %d usage 0x%x\n", (unsigned long long)(uintptr_t)im.img, w, h, (int)fmt, (unsigned)usage);
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, im.img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                               .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHECK(vkAllocateMemory(dev, &ai, NULL, &im.mem));
    CHECK(vkBindImageMemory(dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im.img,
                                .viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .components = swz, .subresourceRange = {aspect, 0, levels, 0, im.layers}};
    /* copy-only images (e.g. the F1 menu) get no view: views need a sampled/storage/attachment usage */
    if (usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        CHECK(vkCreateImageView(dev, &vi, NULL, &im.view));
    return im;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                    uint32_t layers, uint32_t levels);
static void to_layout(VkCommandBuffer cb, image_t *im, VkImageLayout to)
{
    if (im->layout == to) return;
    barrier(cb, im->img, im->aspect, im->layout, to, im->layers, im->levels);
    im->layout = to;
}

static VkCommandBuffer begin_once(void)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    CHECK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cb, &bi));
    ckpt(cb, CK_ONCE, 0);
    return cb;
}

static void submit_wait(VkCommandBuffer cb)
{
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    CHECK(vkCreateFence(dev, &fi, NULL, &f));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(queue, 1, &si, f));
    wait_frame_fence(f, "submit_wait");
    vkDestroyFence(dev, f, NULL);
}

static void end_once(VkCommandBuffer cb)
{
    CHECK(vkEndCommandBuffer(cb));
    submit_wait(cb);
    vkFreeCommandBuffers(dev, cpool, 1, &cb);
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                    uint32_t layers, uint32_t levels)
{
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {aspect, 0, levels, 0, layers}};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

static void init_vulkan(void)
{
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "hta-vk", .apiVersion = VK_API_VERSION_1_3};
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    int validate = getenv("HTA_VK_VALIDATE") != NULL;
    Uint32 next = 0;
    const char *const *iext = NULL;
    if (g_live) {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) die("SDL_Init: %s", SDL_GetError());
        g_window = SDL_CreateWindow("Hard Truck Apocalypse (Vulkan) - F1: ustawienia, F10: zwolnij/przechwyc mysz", 1600, 900, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
        if (!g_window) die("SDL_CreateWindow: %s", SDL_GetError());
        iext = SDL_Vulkan_GetInstanceExtensions(&next);
    }
    /* DLSS (NGX) needs a few extra instance/device extensions: ask before creating them */
    unsigned ngx_ni = 0, ngx_nd = 0;
    const char **ngx_inst = NULL, **ngx_dev = NULL;
    int want_dlss = (g_live || getenv("HTA_VK_DLSSTEST")) && !getenv("HTA_NO_DLSS") && hta_dlss_required_extensions(&ngx_ni, &ngx_inst, &ngx_nd, &ngx_dev);
    const char *all_iext[64];
    uint32_t n_iext = 0;
    for (Uint32 i = 0; i < next && n_iext < 64; i++) all_iext[n_iext++] = iext[i];
    if (want_dlss) {
        uint32_t na = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &na, NULL);
        VkExtensionProperties *av = calloc(na, sizeof *av);
        vkEnumerateInstanceExtensionProperties(NULL, &na, av);
        for (unsigned i = 0; i < ngx_ni && n_iext < 64; i++) {
            int dup = 0, ok = 0;
            for (uint32_t k = 0; k < n_iext; k++) if (!strcmp(all_iext[k], ngx_inst[i])) dup = 1;
            for (uint32_t k = 0; k < na; k++) if (!strcmp(av[k].extensionName, ngx_inst[i])) ok = 1;
            if (!dup && ok) all_iext[n_iext++] = ngx_inst[i];
        }
        free(av);
    }
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers,
                                .enabledExtensionCount = n_iext, .ppEnabledExtensionNames = all_iext};
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    if (g_live && !SDL_Vulkan_CreateSurface(g_window, inst, NULL, &g_surface)) die("SDL_Vulkan_CreateSurface: %s", SDL_GetError());
    uint32_t n = 8;
    VkPhysicalDevice pds[8];
    CHECK(vkEnumeratePhysicalDevices(inst, &n, pds));
    /* Safety: a broken replay can hang the GPU. Default to a CPU (lavapipe) or integrated
       device; the discrete GPU (usually driving the desktop) only with HTA_VK_DEVICE=discrete. */
    const char *want = getenv("HTA_VK_DEVICE");
    int pref[3] = {VK_PHYSICAL_DEVICE_TYPE_CPU, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, -1};
    if (want && !strcmp(want, "discrete")) { pref[0] = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU; pref[1] = -1; }
    else if (want && !strcmp(want, "integrated")) { pref[0] = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU; pref[1] = -1; }
    else if (want && !strcmp(want, "cpu")) { pref[1] = -1; }
    phys = VK_NULL_HANDLE;
    for (int k = 0; k < 3 && pref[k] >= 0 && !phys; k++)
        for (uint32_t i = 0; i < n; i++) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(pds[i], &p);
            if ((int)p.deviceType == pref[k]) { phys = pds[i]; break; }
        }
    if (!phys) die("no allowed Vulkan device (HTA_VK_DEVICE=cpu|integrated|discrete)");
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(phys, &p);
    fprintf(stderr, "hta-vk: %s\n", p.deviceName);
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    uint32_t nq = 16;
    VkQueueFamilyProperties qf[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    for (qfam = 0; qfam < nq; qfam++) {
        if (!(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 pres = VK_TRUE;
        if (g_live) vkGetPhysicalDeviceSurfaceSupportKHR(phys, qfam, g_surface, &pres);
        if (pres) break;
    }
    if (qfam == nq) die("no graphics queue that can present");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfam, .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE, .shaderDemoteToHelperInvocation = VK_TRUE};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13};
    f2.features.textureCompressionBC = VK_TRUE;
    f2.features.robustBufferAccess = VK_TRUE; /* out-of-range vertex/index/uniform reads become harmless */
    f2.features.fillModeNonSolid = VK_TRUE;
    f2.features.samplerAnisotropy = VK_TRUE;
    f2.features.shaderClipDistance = VK_TRUE;
    {
        VkPhysicalDeviceFeatures pf;
        vkGetPhysicalDeviceFeatures(phys, &pf);
        f2.features.shaderStorageImageExtendedFormats = pf.shaderStorageImageExtendedFormats; /* rg16f motion vectors */
        f2.features.independentBlend = pf.independentBlend; /* motion-vector attachment never blends */
        f2.features.vertexPipelineStoresAndAtomics = pf.vertexPipelineStoresAndAtomics; /* RT geometry capture */
        f2.features.shaderSampledImageArrayDynamicIndexing = pf.shaderSampledImageArrayDynamicIndexing; /* RT cut-outs */
    }
    const char *dext[64] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    uint32_t n_dext = g_live ? 1 : 0;
    if (want_dlss && p.vendorID == 0x10DE) { /* NVIDIA only; all NGX device extensions must exist */
        uint32_t na = 0;
        vkEnumerateDeviceExtensionProperties(phys, NULL, &na, NULL);
        VkExtensionProperties *av = calloc(na, sizeof *av);
        vkEnumerateDeviceExtensionProperties(phys, NULL, &na, av);
        int all = 1;
        for (unsigned i = 0; i < ngx_nd; i++) {
            int ok = 0;
            for (uint32_t k = 0; k < na; k++) if (!strcmp(av[k].extensionName, ngx_dev[i])) ok = 1;
            if (!ok) all = 0;
        }
        free(av);
        if (all) {
            for (unsigned i = 0; i < ngx_nd && n_dext < 64; i++) {
                int dup = 0;
                for (uint32_t k = 0; k < n_dext; k++) if (!strcmp(dext[k], ngx_dev[i])) dup = 1;
                if (!strcmp(ngx_dev[i], "VK_EXT_buffer_device_address")) dup = 1; /* core 1.2 feature enabled below */
                if (!dup) dext[n_dext++] = ngx_dev[i];
            }
            g_dlss_exts_ok = 1;
        }
    }
    /* ray query for the RT passes (docs/RT_PLAN.md): optional, only when the device has all of it */
    VkPhysicalDeviceRayQueryFeaturesKHR frq = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR fas = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &frq};
    {
        static const char *const rtx[3] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
                                           VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
        uint32_t na = 0;
        vkEnumerateDeviceExtensionProperties(phys, NULL, &na, NULL);
        VkExtensionProperties *av = calloc(na, sizeof *av);
        vkEnumerateDeviceExtensionProperties(phys, NULL, &na, av);
        int have = 0;
        for (int i = 0; i < 3; i++)
            for (uint32_t k = 0; k < na; k++)
                if (!strcmp(av[k].extensionName, rtx[i])) { have++; break; }
        free(av);
        if (have == 3 && !getenv("HTA_NO_RT")) { /* HTA_NO_RT: run as on a device without ray query */
            VkPhysicalDeviceVulkan12Features s12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &fas};
            VkPhysicalDeviceFeatures2 s2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &s12};
            vkGetPhysicalDeviceFeatures2(phys, &s2);
            g_rt_supported = fas.accelerationStructure && frq.rayQuery && s12.bufferDeviceAddress && f2.features.vertexPipelineStoresAndAtomics &&
                             /* alpha-tested cut-outs: a texture array indexed per ray */
                             f2.features.shaderSampledImageArrayDynamicIndexing && s12.shaderSampledImageArrayNonUniformIndexing &&
                             p.limits.maxPerStageDescriptorSamplers >= RT_MAX_TEXTURES + 16 &&
                             p.limits.maxPerStageDescriptorSampledImages >= RT_MAX_TEXTURES + 16;
        }
        if (g_rt_supported)
            for (int i = 0; i < 3 && n_dext < 64; i++) {
                int dup = 0;
                for (uint32_t k = 0; k < n_dext; k++) if (!strcmp(dext[k], rtx[i])) dup = 1;
                if (!dup) dext[n_dext++] = rtx[i];
            }
    }
    /* crash diagnostics (optional) and robust image access (out-of-range image accesses become harmless) */
    int diag_ckpt = 0, diag_fault = 0;
    VkPhysicalDeviceFaultFeaturesEXT ffault = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    {
        VkPhysicalDeviceVulkan13Features s13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 s2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &s13};
        vkGetPhysicalDeviceFeatures2(phys, &s2);
        f13.robustImageAccess = s13.robustImageAccess;
        uint32_t na = 0;
        vkEnumerateDeviceExtensionProperties(phys, NULL, &na, NULL);
        VkExtensionProperties *av = calloc(na, sizeof *av);
        vkEnumerateDeviceExtensionProperties(phys, NULL, &na, av);
        for (uint32_t k = 0; k < na && !getenv("HTA_NO_DIAG"); k++) {
            if (!strcmp(av[k].extensionName, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME)) diag_ckpt = 1;
            if (!strcmp(av[k].extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) diag_fault = 1;
        }
        free(av);
        if (diag_fault) {
            s2.pNext = &ffault;
            vkGetPhysicalDeviceFeatures2(phys, &s2);
            diag_fault = ffault.deviceFault;
        }
        const char *add[2] = {diag_ckpt ? VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME : NULL,
                              diag_fault ? VK_EXT_DEVICE_FAULT_EXTENSION_NAME : NULL};
        for (int i = 0; i < 2; i++) {
            int dup = 0;
            for (uint32_t k = 0; add[i] && k < n_dext; k++) if (!strcmp(dext[k], add[i])) dup = 1;
            if (add[i] && !dup && n_dext < 64) dext[n_dext++] = add[i];
        }
        ffault = (VkPhysicalDeviceFaultFeaturesEXT){VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE};
    }
    /* enable exactly what is used (the query above filled in every supported feature) */
    frq = (VkPhysicalDeviceRayQueryFeaturesKHR){VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, .rayQuery = VK_TRUE};
    fas = (VkPhysicalDeviceAccelerationStructureFeaturesKHR){VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &frq,
                                                             .accelerationStructure = VK_TRUE};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .bufferDeviceAddress = (g_dlss_exts_ok || g_rt_supported) ? VK_TRUE : VK_FALSE,
                                            .shaderSampledImageArrayNonUniformIndexing = g_rt_supported ? VK_TRUE : VK_FALSE,
                                            .pNext = g_rt_supported ? &fas : NULL};
    f13.pNext = &f12;
    if (diag_fault) {
        ffault.pNext = f12.pNext;
        f12.pNext = &ffault;
    }
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                              .enabledExtensionCount = n_dext, .ppEnabledExtensionNames = dext};
    CHECK(vkCreateDevice(phys, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    if (diag_ckpt) {
        pfn_ckpt = (PFN_vkCmdSetCheckpointNV)vkGetDeviceProcAddr(dev, "vkCmdSetCheckpointNV");
        pfn_ckpt_data = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr(dev, "vkGetQueueCheckpointDataNV");
    }
    if (diag_fault) pfn_fault_info = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(dev, "vkGetDeviceFaultInfoEXT");
    fprintf(stderr, "hta-vk: diagnostics: checkpoints %s, device fault %s, robust image access %s\n", pfn_ckpt ? "on" : "off",
            pfn_fault_info ? "on" : "off", f13.robustImageAccess ? "on" : "off");
    if (g_rt_supported) {
        VkPhysicalDeviceAccelerationStructurePropertiesKHR asp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &asp};
        vkGetPhysicalDeviceProperties2(phys, &p2);
        g_rt_scratch_align = asp.minAccelerationStructureScratchOffsetAlignment;
        g_rt_max_geoms = asp.maxGeometryCount > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)asp.maxGeometryCount;
        g_rt_max_prims = asp.maxPrimitiveCount > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)asp.maxPrimitiveCount;
        fprintf(stderr, "hta-vk: ray query available (scratch alignment %u)\n", g_rt_scratch_align);
    } else
        fprintf(stderr, "hta-vk: ray query not available\n");
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam};
    CHECK(vkCreateCommandPool(dev, &pci, NULL, &cpool));
    if (g_dlss_exts_ok) {
        char feat[1024], data[1024];
        snprintf(feat, sizeof feat, "%s/out/ngx", g_root);
        snprintf(data, sizeof data, "%s/out", g_root);
        hta_dlss_init(inst, phys, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, feat, data);
    }
}

/* ================= object tables ================= */
#define MAXOBJ 65536
#define OBJ_HASH (MAXOBJ * 2)
typedef struct {
    uint32_t id;
    int kind; /* 1 vb, 2 ib, 3 tex, 4 vs, 5 ps, 6 decl */
    buffer_t buf;
    uint8_t *cpu;     /* RAM copy of the buffer: never read mapped (write-combined) GPU memory */
    uint32_t used_seq; /* g_frame_seq of the last frame that drew from this buffer */
    uint32_t cpu_cap;
    uint32_t size, format;
    image_t img;
    int has_img, is_rt;
    image_t hi;         /* output-resolution copy of the back buffer (DLSS: the game's post-processing input) */
    uint32_t hi_index;  /* valid while equal to g_dlss_index (this frame) */
    uint32_t tex_fmt, tex_kind;
    /* shaders */
    VkShaderModule mod;
    int in_reg[16], in_usage[16], in_index[16], nin;
    int writes_fog;
    int ncon; /* VS constant registers declared by the translated shader (0 = 256) */
    uint32_t atex; /* PS: samplers the output alpha depends on */
    int8_t atc[8]; /* PS: texcoord set each sampler is read with, unchanged (-1: none or computed) */
    uint32_t tout; /* VS: texcoord outputs it writes */
    int tex_solid; /* texture: level 0 has (practically) no texel the game's alpha test would remove */
    image_t rep;      /* HD replacement (RGBA8), sampled instead of img when present */
    uint32_t rep_gen; /* the level 0 upload a pending replacement has to answer (0 none) */
    size_t rep_bytes; /* rep and nrm together */
    image_t nrm;      /* L1: normal map of the replacement (tangent space, RGBA8), 0 = none */
    VkShaderModule mod_n[8]; /* PS: variants with relief, by texcoord set (VK_NULL_HANDLE: not made, mod_n_fail: cannot) */
    uint8_t mod_n_fail[8];
    char sbase[48];   /* shader cache base name */
    /* surface (kind 7) */
    uint32_t sf_tex, sf_face, sf_level, sf_w, sf_h, sf_fmt, sf_usage;
    image_t own;          /* standalone render target / depth surface */
    VkImageView att_view; /* single face/level view for attachments */
    uint32_t att_serial;  /* the texture image att_view was made from */
    /* decl */
    uint8_t decl[64][8];
    int ndecl;
} obj_t;
static obj_t objs[MAXOBJ];
static int nobjs;

static int32_t obj_hash[OBJ_HASH]; /* index + 1, 0 = empty, -1 = deleted; key (id, kind) */
static int32_t obj_free[MAXOBJ];   /* recycled object slots */
static int nobj_free, obj_tombs;
static uint32_t obj_slot(uint32_t id, int kind) { return ((id >> 3) * 2654435761u ^ (uint32_t)kind * 40503u) & (OBJ_HASH - 1); }

static obj_t *get_obj(uint32_t id, int kind, int create)
{
    if (!id) return NULL;
    uint32_t i = obj_slot(id, kind);
    int64_t free_slot = -1;
    while (obj_hash[i]) {
        if (obj_hash[i] < 0) { if (free_slot < 0) free_slot = i; }
        else {
            obj_t *o = &objs[obj_hash[i] - 1];
            if (o->id == id && o->kind == kind) return o;
        }
        i = (i + 1) & (OBJ_HASH - 1);
    }
    if (!create) return NULL;
    int idx;
    if (nobj_free) idx = obj_free[--nobj_free];
    else {
        if (nobjs == MAXOBJ) die("too many objects");
        idx = nobjs++;
    }
    obj_t *o = &objs[idx];
    memset(o, 0, sizeof *o);
    o->id = id;
    o->kind = kind;
    if (free_slot >= 0) { i = (uint32_t)free_slot; obj_tombs--; }
    obj_hash[i] = idx + 1;
    return o;
}

/* ---------- host-visible buffer pool ----------
 * A buffer replaced while the current frame is being recorded may still be read by earlier draws,
 * so it is retired and only reused after the frame's fence was waited on (begin_frame). */
#define POOL_BUCKETS 32
#define POOL_PER 512
typedef struct { buffer_t b[POOL_PER]; VkBufferUsageFlags u[POOL_PER]; int n; } pool_bucket;
static pool_bucket g_free_b[POOL_BUCKETS], g_ret_b[POOL_BUCKETS];
static VkCommandBuffer fcb;

static int pool_bucket_of(VkDeviceSize size) { int k = 8; while (((VkDeviceSize)1 << k) < size && k < POOL_BUCKETS - 1) k++; return k; }

static buffer_t pool_get(VkDeviceSize size, VkBufferUsageFlags usage)
{
    int k = pool_bucket_of(size);
    pool_bucket *pb = &g_free_b[k];
    for (int i = pb->n - 1; i >= 0; i--)
        if (pb->u[i] == usage) {
            buffer_t b = pb->b[i];
            pb->b[i] = pb->b[pb->n - 1]; pb->u[i] = pb->u[pb->n - 1]; pb->n--;
            return b;
        }
    return make_buffer((VkDeviceSize)1 << k, usage, 1);
}

static void buffer_retire(buffer_t *b, VkAccelerationStructureKHR as);
static void pool_put(buffer_t *b, VkBufferUsageFlags usage, int in_flight)
{
    if (!b->buf) return;
    int k = pool_bucket_of(b->size);
    pool_bucket *pb = in_flight ? &g_ret_b[k] : &g_free_b[k];
    if (pb->n < POOL_PER) { pb->b[pb->n] = *b; pb->u[pb->n++] = usage; }
    else if (in_flight) buffer_retire(b, VK_NULL_HANDLE); /* full: destroy, but not under the frame that uses it */
    else free_buffer(b);
    memset(b, 0, sizeof *b);
}

static void pool_frame_done(void) /* previous frame finished on the GPU */
{
    for (int k = 0; k < POOL_BUCKETS; k++) {
        pool_bucket *r = &g_ret_b[k], *f = &g_free_b[k];
        for (int i = 0; i < r->n; i++) {
            if (f->n < POOL_PER) { f->b[f->n] = r->b[i]; f->u[f->n++] = r->u[i]; }
            else free_buffer(&r->b[i]);
        }
        r->n = 0;
    }
}

/* GPU objects of released D3D objects die only after the frame that may still use them */
typedef struct {
    VkImage img; VkImageView v1, v2; VkDeviceMemory mem; VkShaderModule mod; VkPipeline pipe;
    VkBuffer buf; VkAccelerationStructureKHR as; /* destroyed before mem (the buffer's memory) */
} dead_t;
static PFN_vkDestroyAccelerationStructureKHR pfn_as_destroy;
static dead_t *g_dead;
static int g_ndead, g_dead_cap;
static void dead_flush(void) /* call when no frame is in flight */
{
    for (int i = 0; i < g_ndead; i++) {
        if (g_dead[i].pipe) vkDestroyPipeline(dev, g_dead[i].pipe, NULL);
        if (g_dead[i].v1) vkDestroyImageView(dev, g_dead[i].v1, NULL);
        if (g_dead[i].v2) vkDestroyImageView(dev, g_dead[i].v2, NULL);
        if (g_dead[i].img) vkDestroyImage(dev, g_dead[i].img, NULL);
        if (g_dead[i].as) pfn_as_destroy(dev, g_dead[i].as, NULL);
        if (g_dead[i].buf) vkDestroyBuffer(dev, g_dead[i].buf, NULL);
        if (g_dead[i].mem) vkFreeMemory(dev, g_dead[i].mem, NULL);
        if (g_dead[i].mod) vkDestroyShaderModule(dev, g_dead[i].mod, NULL);
    }
    g_ndead = 0;
}
static dead_t *dead_slot(void)
{
    if (g_ndead == g_dead_cap) { /* grow: flushing here would destroy objects the frame being recorded still uses */
        int cap = g_dead_cap ? g_dead_cap * 2 : 16384;
        dead_t *n = realloc(g_dead, (size_t)cap * sizeof *n);
        if (!n) die("out of memory (dead list)");
        g_dead = n;
        g_dead_cap = cap;
    }
    memset(&g_dead[g_ndead], 0, sizeof g_dead[0]);
    return &g_dead[g_ndead++];
}
static void dead_push(VkImage img, VkImageView v1, VkImageView v2, VkDeviceMemory mem, VkShaderModule mod, VkPipeline pipe)
{
    dead_t *d = dead_slot();
    d->img = img; d->v1 = v1; d->v2 = v2; d->mem = mem; d->mod = mod; d->pipe = pipe;
}
/* a buffer (and the acceleration structure living in it) that commands of this frame may still use */
static void buffer_retire(buffer_t *b, VkAccelerationStructureKHR as)
{
    if (b->buf || as) {
        dead_t *d = dead_slot();
        d->buf = b->buf; d->mem = b->mem; d->as = as; /* freeing the memory also unmaps it */
    }
    memset(b, 0, sizeof *b);
}

/* An image replaced while a frame is being recorded (size change) may still be used by commands already
   recorded in that frame: destroying it at once let the driver hand its handle to the next new image, and
   the GPU then ran those commands on the wrong image (Xid 69). Retire it until the frame has finished. */
static void image_retire(image_t *im)
{
    if (im->img) dead_push(im->img, im->view, VK_NULL_HANDLE, im->mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
    memset(im, 0, sizeof *im);
}

static void cpu_copy_ensure(obj_t *o, uint32_t size)
{
    if (o->cpu_cap >= size) return;
    free(o->cpu);
    o->cpu = malloc(size ? size : 4);
    o->cpu_cap = o->cpu ? size : 0;
}

/* ---------- uploads without stalls ----------
 * Frames are waited for at present, so everything in a frame's staging area is free again at the next
 * begin_frame. Texture data is copied into this ring and the copy is recorded into the frame's command
 * buffer (in order with the draws) instead of a separate submit + wait per mip level. */
#define STAGE_SIZE (128u << 20)
static buffer_t g_stage;
static VkDeviceSize g_stage_off;
static uint32_t g_frame_seq = 1;
static void end_pass(void);
static int stage_alloc(VkDeviceSize n, VkDeviceSize *off)
{
    if (!fcb || n > STAGE_SIZE) return 0;
    if (!g_stage.buf) g_stage = make_buffer(STAGE_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
    VkDeviceSize o = (g_stage_off + 15) & ~(VkDeviceSize)15;
    if (o + n > STAGE_SIZE) return 0; /* full this frame: caller uploads synchronously */
    *off = o;
    g_stage_off = o + n;
    return 1;
}

static void upload_buffer(obj_t *o, const void *data, uint32_t size, VkBufferUsageFlags usage)
{
    pool_put(&o->buf, usage, fcb != VK_NULL_HANDLE);
    o->buf = pool_get(size ? size : 4, usage);
    memcpy(o->buf.map, data, size);
    cpu_copy_ensure(o, size);
    if (o->cpu) memcpy(o->cpu, data, size);
    o->size = size;
}

/* partial update; D3DLOCK_DISCARD (0x2000) mid-frame gets a fresh buffer so earlier draws keep their data */
static void update_buffer(obj_t *o, uint32_t off, uint32_t flags, const void *data, uint32_t n, VkBufferUsageFlags usage)
{
    if (!o || !o->buf.buf || (uint64_t)off + n > o->size) return;
    if (fcb && !(flags & 0x1000) && o->used_seq == g_frame_seq) { /* only if a draw of this frame may read it */
        /* DISCARD: fresh buffer; plain write: copy-on-write - earlier draws of this frame keep the old data */
        buffer_t nb = pool_get(o->size, usage);
        if (!(flags & 0x2000) && o->cpu) memcpy(nb.map, o->cpu, o->size); /* source is the RAM copy */
        pool_put(&o->buf, usage, 1);
        o->buf = nb;
    }
    memcpy((char *)o->buf.map + off, data, n);
    if (o->cpu) memcpy(o->cpu + off, data, n);
}

/* ---------- textures ---------- */
#define D3DFMT_A8R8G8B8 21
#define D3DFMT_X8R8G8B8 22
#define D3DFMT_R5G6B5 23
#define D3DFMT_X1R5G5B5 24
#define D3DFMT_A1R5G5B5 25
#define D3DFMT_A4R4G4B4 26
#define D3DFMT_A8 28
#define D3DFMT_L8 50
#define D3DFMT_A8L8 51
#define D3DFMT_V8U8 60
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

typedef struct {
    VkFormat vk;
    VkComponentMapping swz;
    int block_bytes; /* 0 = not compressed */
    int texel_bytes;
} fmtinfo;

#define SWZ_ID {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY}

static int tex_format(uint32_t f, fmtinfo *fi)
{
    VkComponentMapping id = SWZ_ID;
    fi->swz = id;
    fi->block_bytes = 0;
    switch (f) {
    case D3DFMT_A8R8G8B8: fi->vk = VK_FORMAT_B8G8R8A8_UNORM; fi->texel_bytes = 4; return 1;
    case D3DFMT_X8R8G8B8: fi->vk = VK_FORMAT_B8G8R8A8_UNORM; fi->texel_bytes = 4; fi->swz.a = VK_COMPONENT_SWIZZLE_ONE; return 1;
    case D3DFMT_R5G6B5: fi->vk = VK_FORMAT_R5G6B5_UNORM_PACK16; fi->texel_bytes = 2; return 1;
    case D3DFMT_X1R5G5B5: fi->vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16; fi->texel_bytes = 2; fi->swz.a = VK_COMPONENT_SWIZZLE_ONE; return 1;
    case D3DFMT_A1R5G5B5: fi->vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16; fi->texel_bytes = 2; return 1;
    case D3DFMT_A4R4G4B4: fi->vk = VK_FORMAT_A4R4G4B4_UNORM_PACK16; fi->texel_bytes = 2; return 1;
    case D3DFMT_A8: fi->vk = VK_FORMAT_R8_UNORM; fi->texel_bytes = 1;
        fi->swz = (VkComponentMapping){VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R}; return 1;
    case D3DFMT_L8: fi->vk = VK_FORMAT_R8_UNORM; fi->texel_bytes = 1;
        fi->swz = (VkComponentMapping){VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE}; return 1;
    case D3DFMT_A8L8: fi->vk = VK_FORMAT_R8G8_UNORM; fi->texel_bytes = 2;
        fi->swz = (VkComponentMapping){VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G}; return 1;
    case D3DFMT_V8U8: fi->vk = VK_FORMAT_R8G8_SNORM; fi->texel_bytes = 2; return 1;
    }
    if (f == FOURCC('D', 'X', 'T', '1')) { fi->vk = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; fi->block_bytes = 8; return 1; }
    if (f == FOURCC('D', 'X', 'T', '2') || f == FOURCC('D', 'X', 'T', '3')) { fi->vk = VK_FORMAT_BC2_UNORM_BLOCK; fi->block_bytes = 16; return 1; }
    if (f == FOURCC('D', 'X', 'T', '4') || f == FOURCC('D', 'X', 'T', '5')) { fi->vk = VK_FORMAT_BC3_UNORM_BLOCK; fi->block_bytes = 16; return 1; }
    return 0;
}

static VkFormat rt_format(uint32_t f)
{
    switch (f) {
    case 21: case 22: return VK_FORMAT_B8G8R8A8_UNORM;
    case 35: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case 111: return VK_FORMAT_R16_SFLOAT;
    case 112: return VK_FORMAT_R16G16_SFLOAT;
    case 113: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 114: return VK_FORMAT_R32_SFLOAT;
    case 115: return VK_FORMAT_R32G32_SFLOAT;
    case 116: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 23: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    }
    return VK_FORMAT_B8G8R8A8_UNORM;
}

static image_t g_white, g_black, g_white_cube;

static image_t solid_image(uint32_t rgba, int cube)
{
    VkComponentMapping id = SWZ_ID;
    image_t im = make_image(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, cube, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, id);
    buffer_t st = make_buffer(4 * 6, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
    for (int i = 0; i < 6; i++) ((uint32_t *)st.map)[i] = rgba;
    VkCommandBuffer cb = begin_once();
    to_layout(cb, &im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (uint32_t l = 0; l < im.layers; l++) {
        VkBufferImageCopy c = {.bufferOffset = 4 * l, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, l, 1}, .imageExtent = {1, 1, 1}};
        vkCmdCopyBufferToImage(cb, st.buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    }
    to_layout(cb, &im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    end_once(cb);
    free_buffer(&st);
    return im;
}

/* ---------- HD textures (docs/FX_PLAN.md FX3b) ----------
   hdtex.c reads the replacement on its own thread; here, on the Vulkan thread, the image is made and
   filled in the frame's command buffer before the first draw (a descriptor never changes under a draw),
   a few per frame. Until then, and for textures without a replacement, the original is used. */
#define HD_FRAME_BYTES (26u << 20) /* uploaded per frame (one 2048^2 chain is 22.4 MB) */
static int g_hd_on, g_hd_sync;
static uint32_t g_hd_gen;
static size_t g_hd_limit, g_hd_used;
static unsigned g_hd_live, g_hd_applied, g_hd_over;
static buffer_t g_hd_stage;
static double g_hd_max_ms, g_hd_first, g_hd_last;

static void hd_drop(obj_t *o)
{
    o->rep_gen = 0;
    if (!o->rep.img) return;
    g_hd_used -= o->rep_bytes;
    g_hd_live--;
    image_retire(&o->rep);
    if (o->nrm.img) image_retire(&o->nrm);
}

static void hd_init(void)
{
    const char *e = getenv("HTA_VK_HDTEX");
    g_hd_on = e ? atoi(e) != 0 : g_set.hdtex;
    int dump = getenv("HTA_VK_TEXDUMP") && atoi(getenv("HTA_VK_TEXDUMP"));
    int want = g_hd_on || dump;
    g_hd_on = want || look_head_level() || look_grass_level() || look_flora_level(); /* those only need to know which texture is which */
    if (!g_hd_on) return;
    g_hd_sync = getenv("HTA_VK_HDSYNC") != NULL; /* tests: wait for the replacements, same image every run */
    g_hd_limit = (size_t)(getenv("HTA_VK_HDTEX_MB") ? atoi(getenv("HTA_VK_HDTEX_MB")) : 3072) << 20;
    if (e && !atoi(e)) g_hd_limit = 0; /* dump only */
    else if (!want) g_hd_limit = 0;
    hd_normals(look_nrm_level() > 0);
    hd_start(g_root, dump);
}

static void hd_report(const char *when)
{
    if (!g_hd_on) return;
    hd_counts c;
    hd_get_counts(&c);
    fprintf(stderr, "hdtex: %s: %u in use, %.0f MB of %zu MB; uploads %u, no file %u, excluded %u, unreadable %u, over the limit %u, dumped %u; "
            "background %.0f ms, window %.1f s, longest on the render thread %.2f ms\n", when, g_hd_live, g_hd_used / 1048576.0,
            g_hd_limit >> 20, g_hd_applied, c.missing, c.excluded, c.failed, g_hd_over, c.dumped, c.decode_ms, g_hd_last - g_hd_first, g_hd_max_ms);
}

static void hd_apply(VkCommandBuffer cb, const hd_result *r, VkDeviceSize off)
{
    obj_t *o = get_obj(r->id, 3, 0);
    if (!o || !o->has_img || o->rep_gen != r->gen) return; /* destroyed or uploaded again meanwhile */
    if (g_hd_used + r->bytes > g_hd_limit) { g_hd_over++; return; }
    memcpy((char *)g_hd_stage.map + off, r->px, r->bytes);
    VkComponentMapping id = SWZ_ID;
    image_retire(&o->rep);
    o->rep = make_image(VK_FORMAT_R8G8B8A8_UNORM, r->w, r->h, r->levels, 0, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, id);
    o->rep_bytes = r->bytes;
    to_layout(cb, &o->rep, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c[16];
    VkDeviceSize at = off;
    uint32_t w = r->w, h = r->h;
    for (uint32_t l = 0; l < r->levels && l < 16; l++) {
        c[l] = (VkBufferImageCopy){.bufferOffset = at, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1}, .imageExtent = {w, h, 1}};
        at += (VkDeviceSize)w * h * 4;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    vkCmdCopyBufferToImage(cb, g_hd_stage.buf, o->rep.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, r->levels, c);
    to_layout(cb, &o->rep, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (o->nrm.img) image_retire(&o->nrm);
    if (r->nlevels && look_nrm_level() > 0) {
        o->nrm = make_image(VK_FORMAT_R8G8B8A8_UNORM, r->nw, r->nh, r->nlevels, 0, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, id);
        to_layout(cb, &o->nrm, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        at = off + r->noff;
        w = r->nw;
        h = r->nh;
        for (uint32_t l = 0; l < r->nlevels && l < 16; l++) {
            c[l] = (VkBufferImageCopy){.bufferOffset = at, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1}, .imageExtent = {w, h, 1}};
            at += (VkDeviceSize)w * h * 4;
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
        }
        vkCmdCopyBufferToImage(cb, g_hd_stage.buf, o->nrm.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, r->nlevels, c);
        to_layout(cb, &o->nrm, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    g_hd_used += r->bytes;
    g_hd_live++;
    g_hd_applied++;
}

/* start of a frame (the previous one has completed, so the staging buffer is free) */
static void hd_frame(void)
{
    static int was_busy;
    if (!g_hd_on) return;
    int busy = hd_busy();
    if (busy) {
        double t0 = now_s();
        if (!g_hd_first) g_hd_first = t0;
        if (!g_hd_stage.buf) g_hd_stage = make_buffer(HD_FRAME_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
        size_t used = 0;
        hd_result r;
        /* tests (HTA_VK_HDSYNC): wait for everything, one submit per texture, the same image every run */
        while (hd_poll(&r, HD_FRAME_BYTES - used, g_hd_sync)) {
            if (g_hd_sync) {
                VkCommandBuffer cb = begin_once();
                hd_apply(cb, &r, 0);
                end_once(cb);
            } else {
                hd_apply(fcb, &r, used);
                used += (r.bytes + 15) & ~(size_t)15;
                if (used > HD_FRAME_BYTES) used = HD_FRAME_BYTES;
            }
            free(r.px);
        }
        g_hd_last = now_s();
        double ms = (g_hd_last - t0) * 1000;
        if (!g_hd_sync && ms > g_hd_max_ms) g_hd_max_ms = ms;
    }
    if (was_busy && !busy) hd_report("loaded");
    was_busy = busy;
}

static void def_tex(const uint32_t *p)
{
    obj_t *o = get_obj(p[0], 3, 1);
    hd_drop(o);
    if (o->has_img) { /* redefined: the old image dies after the frames that may use it */
        dead_push(o->img.img, o->img.view, VK_NULL_HANDLE, o->img.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
        memset(&o->img, 0, sizeof o->img);
        o->has_img = 0;
    }
    if (o->hi.img) { dead_push(o->hi.img, o->hi.view, VK_NULL_HANDLE, o->hi.mem, VK_NULL_HANDLE, VK_NULL_HANDLE); memset(&o->hi, 0, sizeof o->hi); }
    o->tex_kind = p[1];
    o->tex_fmt = p[2];
    o->tex_solid = 0; /* until its level 0 arrives */
    uint32_t usage = p[6];
    o->is_rt = (usage & 1) != 0; /* D3DUSAGE_RENDERTARGET */
    fmtinfo fi;
    if (o->is_rt && p[1] <= 1) {
        VkComponentMapping id = SWZ_ID;
        o->img = make_image(rt_format(p[2]), p[3], p[4], p[5] ? p[5] : 1, p[1] == 1,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, id);
        o->has_img = 1;
        if (fcb) end_pass();
        VkCommandBuffer cb = fcb ? fcb : begin_once();
        to_layout(cb, &o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue black = {{0, 0, 0, 0}};
        VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, 0, o->img.levels, 0, o->img.layers};
        vkCmdClearColorImage(cb, o->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
        to_layout(cb, &o->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (cb != fcb) end_once(cb);
        return;
    }
    if (p[1] > 1 || o->is_rt || !tex_format(p[2], &fi)) {
        if (!o->is_rt && p[1] <= 1) fprintf(stderr, "texture %08x: unsupported format %u (%.4s)\n", p[0], p[2], (const char *)&p[2]);
        return;
    }
    uint32_t w = p[3], h = p[4], levels = p[5] ? p[5] : 1;
    if (fi.block_bytes && ((w & 3) || (h & 3)) && w > 4) {
        /* BC needs block-aligned base level for Vulkan; D3D allows odd sizes only on small mips */
    }
    o->img = make_image(fi.vk, w, h, levels, p[1] == 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, fi.swz);
    o->has_img = 1;
    if (fcb) end_pass();
    VkCommandBuffer cb = fcb ? fcb : begin_once();
    to_layout(cb, &o->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (cb != fcb) end_once(cb);
}

/* RT: does level 0 contain texels with alpha <= RT_ALPHA_REF (more than 0.1 %)? Textures either have none
   (the alpha test is only nominally on) or a sizeable cut-out part, so the threshold is not delicate. */
#define RT_ALPHA_REF 105 /* the game's cut-out reference value */
static int tex_is_solid(uint32_t fmt, const uint8_t *d, uint32_t n, uint32_t w, uint32_t h, uint32_t pitch)
{
    int dxt1 = fmt == FOURCC('D', 'X', 'T', '1'), dxt3 = fmt == FOURCC('D', 'X', 'T', '2') || fmt == FOURCC('D', 'X', 'T', '3');
    int dxt5 = fmt == FOURCC('D', 'X', 'T', '4') || fmt == FOURCC('D', 'X', 'T', '5');
    if (fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_R5G6B5 || fmt == D3DFMT_X1R5G5B5 || fmt == D3DFMT_L8 || fmt == D3DFMT_V8U8) return 1;
    uint64_t cut = 0, all = 0;
    if (dxt1 || dxt3 || dxt5) {
        uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bs = dxt1 ? 8 : 16;
        for (uint32_t y = 0; y < bh; y++) {
            if ((uint64_t)y * pitch + (uint64_t)bw * bs > n) return 0;
            for (uint32_t x = 0; x < bw; x++) {
                const uint8_t *b = d + (size_t)y * pitch + (size_t)x * bs;
                all += 16;
                if (dxt1) {
                    uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8, bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
                    if (c0 <= c1)
                        for (int i = 0; i < 16; i++) cut += ((bits >> (2 * i)) & 3) == 3;
                } else if (dxt3) {
                    for (int i = 0; i < 16; i++) cut += ((b[i / 2] >> (4 * (i & 1))) & 15) * 17 <= RT_ALPHA_REF;
                } else {
                    uint32_t a0 = b[0], a1 = b[1], pal[8] = {a0, a1};
                    if (a0 > a1)
                        for (int i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * a0 + i * a1) / 7;
                    else {
                        for (int i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * a0 + i * a1) / 5;
                        pal[6] = 0;
                        pal[7] = 255;
                    }
                    uint64_t bits = 0;
                    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
                    for (int i = 0; i < 16; i++) cut += pal[(bits >> (3 * i)) & 7] <= RT_ALPHA_REF;
                }
            }
        }
    } else {
        uint32_t bpp = fmt == D3DFMT_A8R8G8B8 ? 4 : (fmt == D3DFMT_A4R4G4B4 || fmt == D3DFMT_A1R5G5B5 || fmt == D3DFMT_A8L8) ? 2 : fmt == D3DFMT_A8 ? 1 : 0;
        if (!bpp) return 0; /* unknown format: treat as a cut-out */
        for (uint32_t y = 0; y < h; y++) {
            if ((uint64_t)y * pitch + (uint64_t)w * bpp > n) return 0;
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t *t = d + (size_t)y * pitch + (size_t)x * bpp;
                uint32_t a = fmt == D3DFMT_A4R4G4B4 ? (t[1] >> 4) * 17u : fmt == D3DFMT_A1R5G5B5 ? (t[1] >> 7) * 255u : t[bpp - 1];
                cut += a <= RT_ALPHA_REF;
                all++;
            }
        }
    }
    return all && cut * 1000 <= all;
}

static void tex_level(const uint32_t *p, const uint8_t *data, uint32_t n)
{
    obj_t *o = get_obj(p[0], 3, 0);
    if (!o || !o->has_img || !p[5]) return;
    uint32_t face = p[1], level = p[2], w = p[3], h = p[4], pitch = p[5];
    fmtinfo fi;
    if (!tex_format(o->tex_fmt, &fi)) return;
    if (level >= o->img.levels) return;
    if (g_rt_supported && !level && !face) o->tex_solid = tex_is_solid(o->tex_fmt, data, n, w, h, pitch);
    VkDeviceSize soff = 0;
    int staged = stage_alloc(n, &soff);
    /* staging full: a buffer of its own. It still has to be recorded into the frame: a separate submit
       would run before the layout change this frame recorded for a new image, and be discarded by it */
    int framed = staged || fcb;
    buffer_t st = staged ? g_stage : make_buffer(n, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
    memcpy((char *)st.map + soff, data, n);
    uint32_t row_texels = fi.block_bytes ? pitch / fi.block_bytes * 4 : pitch / fi.texel_bytes;
    uint32_t ew = w, eh = h;
    if (fi.block_bytes) { ew = (w + 3) & ~3u; eh = (h + 3) & ~3u; }
    /* Vulkan wants the real mip extent for block formats, rounded only within the image */
    uint32_t mw = o->img.w >> level, mh = o->img.h >> level;
    if (!mw) mw = 1;
    if (!mh) mh = 1;
    (void)ew; (void)eh;
    VkBufferImageCopy c = {.bufferOffset = soff, .bufferRowLength = row_texels, .bufferImageHeight = 0,
                           .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1}, .imageExtent = {mw, mh, 1}};
    if (framed) end_pass(); /* transfers are recorded outside dynamic rendering */
    VkCommandBuffer cb = framed ? fcb : begin_once();
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = o->img.img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, face, 1}};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
    vkCmdCopyBufferToImage(cb, st.buf, o->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier2(cb, &di);
    if (!framed) { end_once(cb); free_buffer(&st); }
    else if (!staged) buffer_retire(&st, VK_NULL_HANDLE);
    if (!level && !face) {
        hd_drop(o); /* new contents: whatever replaced the old ones no longer fits */
        if (g_hd_on && !o->is_rt && o->tex_kind == 0) {
            o->rep_gen = ++g_hd_gen;
            hd_submit(o->id, o->rep_gen, o->tex_fmt, w, h, pitch, data, n);
        }
    }
}

/* ---------- shaders ---------- */
static uint32_t fnv(const void *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 16777619u;
    return h;
}

static void *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { fclose(f); free(b); return NULL; }
    ((char *)b)[*n] = 0;
    fclose(f);
    return b;
}

static void def_shader(uint32_t id, int ps, const void *code, uint32_t n)
{
    obj_t *o = get_obj(id, ps ? 5 : 4, 1);
    if (o->mod) return;
    char dir[1024], base[64], path[1200], cmd[4096];
    snprintf(dir, sizeof dir, "%s/out/shadercache", g_root);
    mkdir(dir, 0755);
    snprintf(base, sizeof base, "%s_%08x_r2", ps ? "ps" : "vs", fnv(code, n)); /* _r2: generator with motion vectors, RT capture (positions, UV), atex/atc/tout */
    snprintf(path, sizeof path, "%s/%s.spv", dir, base);
    snprintf(o->sbase, sizeof o->sbase, "%s", base);
    if (access(path, R_OK) != 0) {
        double t0 = now_s();
        g_n_shader++;
        char bin[1200];
        snprintf(bin, sizeof bin, "%s/%s.bin", dir, base);
        FILE *f = fopen(bin, "wb");
        fwrite(code, 1, n, f);
        fclose(f);
        snprintf(cmd, sizeof cmd, "python3 %s/tools/dxso2glsl.py %s %s >/dev/null && glslc --target-env=vulkan1.3 -O -o %s %s/%s.%s",
                 g_root, bin, dir, path, dir, base, ps ? "frag" : "vert");
        if (system(cmd) != 0) { fprintf(stderr, "shader %s failed to translate\n", base); return; }
        g_t_shader += now_s() - t0;
    }
    if (ps && look_nrm_level()) relief_prebuild(base); /* cached: no cost; new: with the base shader, not at the first draw */
    size_t sn;
    uint32_t *spv = read_file(path, &sn);
    if (!spv) return;
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sn, .pCode = spv};
    CHECK(vkCreateShaderModule(dev, &ci, NULL, &o->mod));
    free(spv);
    o->atex = 0xFFFF; /* unknown: assume every sampler */
    memset(o->atc, -1, sizeof o->atc);
    o->tout = 0;
    snprintf(path, sizeof path, "%s/%s.meta", dir, base);
    size_t mn;
    char *meta = read_file(path, &mn);
    if (meta) {
        char *line = strtok(meta, "\n");
        while (line) {
            int a, b, c;
            if (sscanf(line, "in %d %d %d", &a, &b, &c) == 3 && o->nin < 16) {
                o->in_reg[o->nin] = a;
                o->in_usage[o->nin] = b;
                o->in_index[o->nin] = c;
                o->nin++;
            } else if (sscanf(line, "fog %d", &a) == 1) {
                o->writes_fog = a;
            } else if (sscanf(line, "ncon %d", &a) == 1) {
                o->ncon = a;
            } else if (sscanf(line, "atex %d", &a) == 1) {
                o->atex = (uint32_t)a;
            } else if (sscanf(line, "atc %d %d", &a, &b) == 2) {
                if (a >= 0 && a < 8 && b >= 0 && b < 8) o->atc[a] = (int8_t)b;
            } else if (sscanf(line, "tout %d", &a) == 1) {
                o->tout = (uint32_t)a;
            }
            line = strtok(NULL, "\n");
        }
        free(meta);
    }
}

/* ================= device state ================= */
static uint32_t rs[256];
static uint32_t ss[16][16];
static float vsc[256][4], psc[32][4];
static float clip_planes[6][4];
static uint32_t tss[8][33];
static float xf_world[16], xf_view[16], xf_proj[16];
static float mat9[17];                    /* D3DMATERIAL9: diffuse, ambient, specular, emissive, power */
static struct { uint32_t type; float diffuse[4], specular[4], ambient[4], pos[3], dir[3], range, falloff, att0, att1, att2, theta, phi; } lights9[8];
static int light_on[8];
static obj_t ffp_vs_xyz, ffp_vs_rhw, ffp_ps;
static uint32_t cur_vs, cur_ps, cur_decl, cur_ib, cur_tex[16];
static uint32_t stream_vb[16], stream_off[16], stream_stride[16];
static uint32_t backbuffer_id, cur_rt, main_ds, cur_ds;
static uint32_t bb_w = 1920, bb_h = 1080;
static float vp[6];

/* ================= pipelines ================= */
static VkDescriptorSetLayout dsl;
static VkPipelineLayout playout;
static buffer_t g_rt_dummy; /* bindings 12/13 while RT is off (vertex push rt.x = -1: nothing is written) */
static buffer_t g_rt_uv;    /* RT: texture coordinate of every captured cut-out vertex (slots as g_rt_pos) */
static VkDescriptorPool dpool;
static buffer_t ubo_ring;
static VkDeviceSize ubo_off;
static VkDeviceSize ubo_align;
static buffer_t zero_vb;

typedef struct {
    uint32_t vs, ps, decl;
    uint8_t topo_class, fill, blend_en, sep_alpha;
    uint8_t src, dst, op, srca, dsta, opa, wmask;
    uint32_t cfmt, has_depth;
    uint8_t mv, mvw; /* motion-vector attachment present / written */
    uint8_t nv;      /* relief variant of the pixel shader: texcoord set + 1, 0 = the original */
} pkey;
typedef struct {
    pkey k;
    VkPipeline p;
} pentry;
static pentry pipes[4096];
static VkShaderModule g_flat;
static int npipes;

static VkFormat decl_format(int t)
{
    switch (t) {
    case 0: return VK_FORMAT_R32_SFLOAT;
    case 1: return VK_FORMAT_R32G32_SFLOAT;
    case 2: return VK_FORMAT_R32G32B32_SFLOAT;
    case 3: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 4: return VK_FORMAT_B8G8R8A8_UNORM;
    case 5: return VK_FORMAT_R8G8B8A8_USCALED;
    case 6: return VK_FORMAT_R16G16_SSCALED;
    case 7: return VK_FORMAT_R16G16B16A16_SSCALED;
    case 8: return VK_FORMAT_R8G8B8A8_UNORM;
    case 9: return VK_FORMAT_R16G16_SNORM;
    case 10: return VK_FORMAT_R16G16B16A16_SNORM;
    case 11: return VK_FORMAT_R16G16_UNORM;
    case 12: return VK_FORMAT_R16G16B16A16_UNORM;
    case 15: return VK_FORMAT_R16G16_SFLOAT;
    case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;
    }
    return VK_FORMAT_UNDEFINED;
}

static VkBlendFactor blendf(uint32_t b)
{
    static const VkBlendFactor m[] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
                                      VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                      VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
                                      VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_SRC_ALPHA,
                                      VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR};
    return b < 16 ? m[b] : VK_BLEND_FACTOR_ONE;
}

static VkBlendOp blendop(uint32_t o)
{
    switch (o) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    }
    return VK_BLEND_OP_ADD;
}

static int topo_class(uint32_t pt) { return pt == 1 ? 0 : (pt <= 3 ? 1 : 2); }

static VkFormat g_pass_cfmt;
static int g_pass_depth;

static VkPipeline get_pipeline(obj_t *vs, obj_t *ps, obj_t *decl, uint32_t primtype, int nv)
{
    pkey k;
    memset(&k, 0, sizeof k);
    k.vs = vs->id;
    k.ps = ps->id;
    k.decl = decl->id;
    k.topo_class = topo_class(primtype);
    k.fill = rs[8] == 2 ? 1 : 0;
    k.blend_en = rs[27] != 0;
    k.sep_alpha = rs[206] != 0;
    k.src = rs[19];
    k.dst = rs[20];
    k.op = rs[171];
    k.srca = rs[207];
    k.dsta = rs[208];
    k.opa = rs[209];
    k.wmask = rs[168] & 0xF;
    k.cfmt = g_pass_cfmt;
    k.has_depth = g_pass_depth;
    k.mv = g_pass_mv;
    k.mvw = g_pass_mv && (rs[14] || !rs[27]); /* translucent draws without depth writes keep the motion behind them */
    k.nv = (uint8_t)nv;
    for (int i = 0; i < npipes; i++)
        if (!memcmp(&pipes[i].k, &k, sizeof k)) return pipes[i].p;

    VkVertexInputBindingDescription binds[17];
    VkVertexInputAttributeDescription attrs[16];
    int nb = 0, na = 0;
    int used_stream[16] = {0};
    for (int i = 0; i < vs->nin; i++) {
        int found = -1;
        for (int e = 0; e < decl->ndecl; e++) {
            uint8_t *el = decl->decl[e];
            if (el[6] == vs->in_usage[i] && el[7] == vs->in_index[i]) { found = e; break; }
        }
        if (found >= 0) {
            uint8_t *el = decl->decl[found];
            uint16_t stream = el[0] | el[1] << 8, off = el[2] | el[3] << 8;
            VkFormat f = decl_format(el[4]);
            if (f == VK_FORMAT_UNDEFINED) f = VK_FORMAT_R32G32B32A32_SFLOAT;
            attrs[na++] = (VkVertexInputAttributeDescription){(uint32_t)vs->in_reg[i], stream, f, off};
            used_stream[stream] = 1;
        } else {
            attrs[na++] = (VkVertexInputAttributeDescription){(uint32_t)vs->in_reg[i], 16, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
            used_stream[15] |= 0;
        }
    }
    for (int s = 0; s < 16; s++)
        if (used_stream[s]) binds[nb++] = (VkVertexInputBindingDescription){(uint32_t)s, 16, VK_VERTEX_INPUT_RATE_VERTEX};
    binds[nb++] = (VkVertexInputBindingDescription){16, 0, VK_VERTEX_INPUT_RATE_VERTEX};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = nb,
                                               .pVertexBindingDescriptions = binds, .vertexAttributeDescriptionCount = na,
                                               .pVertexAttributeDescriptions = attrs};
    static const VkPrimitiveTopology topo[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo[k.topo_class]};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rsci = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                   .polygonMode = k.fill ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {
        .blendEnable = k.blend_en, .srcColorBlendFactor = blendf(k.src), .dstColorBlendFactor = blendf(k.dst), .colorBlendOp = blendop(k.op),
        .srcAlphaBlendFactor = blendf(k.sep_alpha ? k.srca : k.src), .dstAlphaBlendFactor = blendf(k.sep_alpha ? k.dsta : k.dst),
        .alphaBlendOp = blendop(k.sep_alpha ? k.opa : k.op), .colorWriteMask = k.wmask};
    VkPipelineColorBlendAttachmentState cbas[2] = {cba, {.colorWriteMask = k.mvw ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT : 0}};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = k.mv ? 2 : 1, .pAttachments = cbas};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                            VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = sizeof dyn / sizeof *dyn, .pDynamicStates = dyn};
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs->mod, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,   .module = g_flat ? g_flat : nv ? ps->mod_n[nv - 1] : ps->mod, .pName = "main"}};
    VkFormat cfmt[2] = {g_pass_cfmt, VK_FORMAT_R16G16_SFLOAT};
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k.mv ? 2 : 1,
                                        .pColorAttachmentFormats = cfmt,
                                        .depthAttachmentFormat = g_pass_depth ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_UNDEFINED,
                                        .stencilAttachmentFormat = g_pass_depth ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &pr, .stageCount = 2, .pStages = st,
                                        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
                                        .pRasterizationState = &rsci, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                        .pColorBlendState = &cb, .pDynamicState = &dy, .layout = playout};
    VkPipeline p;
    double t0 = now_s();
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p));
    g_t_pipe += now_s() - t0; g_n_pipe++;
    if (npipes < 4096) pipes[npipes++] = (pentry){k, p};
    return p;
}

/* ---------- samplers ---------- */
typedef struct {
    uint32_t key[7];
    VkSampler s;
} sentry;
static sentry samplers[512];
static int nsamplers;

static VkSamplerAddressMode addr(uint32_t a)
{
    switch (a) {
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    }
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

static VkSampler get_sampler(int stage)
{
    uint32_t k[7] = {ss[stage][1], ss[stage][2], ss[stage][3], ss[stage][5], ss[stage][6], ss[stage][7], ss[stage][4]};
    for (int i = 0; i < nsamplers; i++)
        if (!memcmp(samplers[i].key, k, sizeof k)) return samplers[i].s;
    int aniso = k[4] == 3;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .magFilter = k[3] >= 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                              .minFilter = k[4] >= 2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                              .mipmapMode = k[5] == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = addr(k[0]), .addressModeV = addr(k[1]), .addressModeW = addr(k[2]),
                              .anisotropyEnable = aniso, .maxAnisotropy = aniso ? 8.0f : 1.0f,
                              .minLod = 0, .maxLod = k[5] == 0 ? 0.25f : VK_LOD_CLAMP_NONE,
                              .borderColor = (k[6] >> 24) < 0x80 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                                             : (k[6] & 0x808080) == 0x808080 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                                             : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK};
    VkSampler s;
    CHECK(vkCreateSampler(dev, &ci, NULL, &s));
    if (nsamplers < 512) samplers[nsamplers++] = (sentry){{k[0], k[1], k[2], k[3], k[4], k[5], k[6]}, s};
    return s;
}

/* ================= frame ================= */
static image_t color, depth;
static int rendering;
static int frame_draws, frame_skipped_ffp, frame_skipped_rt, frame_skipped_other;

static void init_pipeline_layout(void)
{
    VkDescriptorSetLayoutBinding b[16];
    b[0] = (VkDescriptorSetLayoutBinding){0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT};
    b[1] = (VkDescriptorSetLayoutBinding){1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT};
    for (int i = 0; i < 8; i++)
        b[2 + i] = (VkDescriptorSetLayoutBinding){(uint32_t)(2 + i), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT};
    b[10] = (VkDescriptorSetLayoutBinding){10, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT};
    b[11] = (VkDescriptorSetLayoutBinding){11, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}; /* previous frame's VS constants */
    b[12] = (VkDescriptorSetLayoutBinding){12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}; /* RT positions */
    b[13] = (VkDescriptorSetLayoutBinding){13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}; /* RT cut-out UVs */
    b[14] = (VkDescriptorSetLayoutBinding){14, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}; /* L1: normal map */
    b[15] = (VkDescriptorSetLayoutBinding){15, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT};         /* look_params */
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 16, .pBindings = b};
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl));
    VkPushConstantRange pc[2] = {{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80}, {VK_SHADER_STAGE_VERTEX_BIT, 80, 32}};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                      .pushConstantRangeCount = 2, .pPushConstantRanges = pc};
    CHECK(vkCreatePipelineLayout(dev, &pci, NULL, &playout));
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 5 * 8192}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 9 * 8192},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * 8192}};
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192, .poolSizeCount = 3, .pPoolSizes = ps};
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &dpool));
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(phys, &p);
    ubo_align = p.limits.minUniformBufferOffsetAlignment;
    ubo_ring = make_buffer(64u << 20, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1);
    zero_vb = make_buffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 1);
    memset(zero_vb.map, 0, 64);
    g_rt_dummy = make_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
}

static void ensure_color(void);
static void mv_image(void);
static image_t g_mv;
static int g_mv_cleared; /* g_mv was cleared this frame */
/* ---------- render targets ---------- */
static uint32_t pass_rt, pass_ds; /* targets of the active dynamic-rendering pass */
static uint32_t pass_w, pass_h;

static void surface_retire(obj_t *o)
{
    if (o->own.img) dead_push(o->own.img, o->own.view, o->att_view, o->own.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
    else if (o->att_view) dead_push(VK_NULL_HANDLE, o->att_view, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    memset(&o->own, 0, sizeof o->own);
    o->att_view = VK_NULL_HANDLE;
    o->att_serial = 0;
}

static void def_surface(const uint32_t *p)
{
    obj_t *o = get_obj(p[0], 7, 1);
    if ((o->own.img || o->att_view) && (o->sf_tex != p[1] || o->sf_face != p[2] || o->sf_level != p[3] || o->sf_w != p[4] ||
                                        o->sf_h != p[5] || o->sf_fmt != p[6] || o->sf_usage != p[7])) {
        /* the game released the surface and got another one at the same address: the old image must not
           stand in for it (a colour image bound as depth faults the GPU) */
        fprintf(stderr, "surface %08x redefined at frame %u: tex %08x %ux%u fmt %u usage %u -> tex %08x %ux%u fmt %u usage %u\n", p[0],
                g_last_frame, o->sf_tex, o->sf_w, o->sf_h, o->sf_fmt, o->sf_usage, p[1], p[4], p[5], p[6], p[7]);
        if (fcb) end_pass();
        surface_retire(o);
    }
    o->sf_tex = p[1]; o->sf_face = p[2]; o->sf_level = p[3];
    o->sf_w = p[4]; o->sf_h = p[5]; o->sf_fmt = p[6]; o->sf_usage = p[7];
}

/* color target for a surface id: image + single-subresource view */
static image_t *color_target(uint32_t id, VkImageView *view)
{
    if (id == backbuffer_id) {
        if (g_post) { *view = g_final.view; return &g_final; } /* after DLSS: output resolution */
        ensure_color(); *view = color.view; return &color;
    }
    obj_t *sf = get_obj(id, 7, 0);
    if (!sf) return NULL;
    if (sf->sf_tex) {
        obj_t *t = get_obj(sf->sf_tex, 3, 0);
        if (!t || !t->has_img || !t->is_rt) return NULL;
        if (sf->att_view && sf->att_serial != t->img.serial) surface_retire(sf); /* the texture got a new image */
        if (!sf->att_view) {
            sf->att_serial = t->img.serial;
            VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img.img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                        .format = t->img.fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, sf->sf_level, 1, sf->sf_face, 1}};
            CHECK(vkCreateImageView(dev, &vi, NULL, &sf->att_view));
        }
        *view = sf->att_view;
        return &t->img;
    }
    if (sf->own.img && sf->own.aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        fprintf(stderr, "surface %08x: depth surface bound as colour target (frame %u)\n", id, g_last_frame);
        surface_retire(sf);
    }
    if (!sf->own.img) {
        VkComponentMapping id0 = SWZ_ID;
        sf->own = make_image(rt_format(sf->sf_fmt), sf->sf_w, sf->sf_h, 1, 0,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, id0);
    }
    *view = sf->own.view;
    return &sf->own;
}

static image_t *depth_target(uint32_t id)
{
    obj_t *sf = get_obj(id, 7, 0);
    if (!sf) return NULL;
    if (sf->own.img && !(sf->own.aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        fprintf(stderr, "surface %08x: colour surface bound as depth target (frame %u)\n", id, g_last_frame);
        surface_retire(sf);
    }
    if (!sf->own.img) {
        VkComponentMapping id0 = SWZ_ID;
        /* D3D's D24S8 -> depth + 8-bit stencil (the target contour is masked with stencil) */
        sf->own = make_image(VK_FORMAT_D32_SFLOAT_S8_UINT, sf->sf_w, sf->sf_h, 1, 0,
                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | /* sampled: motion vectors */
                                 (rt_debug() ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                             VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, id0);
    }
    return &sf->own;
}

static void end_pass(void)
{
    if (rendering) { vkCmdEndRendering(fcb); rendering = 0; }
}

/* start (or keep) the pass for the current RT/DS; returns 0 if the target is unknown */
static int ensure_pass(void)
{
    if (!fcb) return 0;
    if (rendering && pass_rt == cur_rt && pass_ds == cur_ds) return 1;
    end_pass();
    VkImageView cview;
    image_t *ci = color_target(cur_rt, &cview);
    if (!ci) return 0;
    {
        obj_t *rsf = get_obj(cur_rt, 7, 0);
        obj_t *rt = rsf && rsf->sf_tex ? get_obj(rsf->sf_tex, 3, 0) : NULL;
        if (rt) rt->hi_index = 0; /* drawn into at its own resolution: the output-resolution copy is stale */
    }
    image_t *di = cur_ds ? depth_target(cur_ds) : NULL;
    if (ci == &g_final && di && (di->w < ci->w || di->h < ci->h)) di = NULL; /* post-DLSS: render-res depth does not fit */
    if (di && (di->w < ci->w >> (0) && 0)) di = NULL;
    to_layout(fcb, ci, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (di) to_layout(fcb, di, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    obj_t *sf = get_obj(cur_rt, 7, 0);
    uint32_t w = ci->w, h = ci->h;
    if (sf && sf->sf_tex) { w = sf->sf_w; h = sf->sf_h; }
    if (di) { if (di->w < w) w = di->w; if (di->h < h) h = di->h; }
    /* never let the render area exceed the actual attachment */
    if (w > ci->w) w = ci->w;
    if (h > ci->h) h = ci->h;
    if (!w || !h) return 0;
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = cview,
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = di ? di->view : VK_NULL_HANDLE,
                                    .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    /* scene of a DLSS frame: per-object motion vectors go to attachment 1 (cleared to the "unknown" sentinel) */
    int mv = g_mv_on && !g_post && ci == &color;
    VkRenderingAttachmentInfo cas[2] = {ca};
    if (mv) {
        mv_image();
        if (!g_mv_cleared) {
            to_layout(fcb, &g_mv, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue cv = {{60000.0f, 60000.0f, 0, 0}};
            VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(fcb, g_mv.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &sr);
            g_mv_cleared = 1;
        }
        to_layout(fcb, &g_mv, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        cas[1] = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_mv.view,
                                             .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                             .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    }
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = mv ? 2 : 1, .pColorAttachments = cas, .pDepthAttachment = di ? &da : NULL,
                          .pStencilAttachment = di ? &da : NULL};
    vkCmdBeginRendering(fcb, &ri);
    rendering = 1;
    pass_rt = cur_rt;
    pass_ds = cur_ds;
    pass_w = w;
    pass_h = h;
    g_pass_cfmt = ci->fmt;
    g_pass_depth = di != NULL;
    g_pass_mv = mv;
    return 1;
}

static void ensure_color(void)
{
    if (color.img && color.w == bb_w && color.h == bb_h) return;
    image_retire(&color);
    VkComponentMapping id = SWZ_ID;
    color = make_image(VK_FORMAT_B8G8R8A8_UNORM, bb_w, bb_h, 1, 0,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, id);
}

/* HTA_VK_LOOKTIME=1: GPU time from the start of the frame to the end of the scene (every scene draw), averaged over the replay */
static VkQueryPool g_lt_q;
static int g_lt_armed, g_lt_on = -1;
static double g_lt_sum, g_lt_period, g_lt_hsum;
static unsigned g_lt_hn;
static int g_lt_head;
static unsigned g_lt_n;
static void look_time_begin(void)
{
    if (g_lt_on < 0) g_lt_on = getenv("HTA_VK_LOOKTIME") != NULL;
    if (!g_lt_on) return;
    if (!g_lt_q) {
        VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4};
        CHECK(vkCreateQueryPool(dev, &qi, NULL, &g_lt_q));
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(phys, &pp);
        g_lt_period = pp.limits.timestampPeriod;
    }
    if (g_lt_armed) { /* the previous frame has completed */
        uint64_t t[4] = {0};
        if (vkGetQueryPoolResults(dev, g_lt_q, 0, 2, 16, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && g_last_frame > 3) {
            g_lt_sum += (t[1] - t[0]) * g_lt_period * 1e-6;
            g_lt_n++;
            if (g_lt_head && vkGetQueryPoolResults(dev, g_lt_q, 2, 2, 16, t + 2, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                g_lt_hsum += (t[3] - t[2]) * g_lt_period * 1e-6;
                g_lt_hn++;
            }
        }
        g_lt_head = 0;
    }
    g_lt_armed = 0;
    vkCmdResetQueryPool(fcb, g_lt_q, 0, 4);
    vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 0);
}
static void look_time_end(void)
{
    if (!g_lt_on || !g_lt_q) return;
    vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 1);
    g_lt_armed = 1;
}

static void begin_frame(void)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    CHECK(vkAllocateCommandBuffers(dev, &ai, &fcb));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(fcb, &bi));
    g_ckpt_frame = g_last_frame;
    ckpt(fcb, CK_FRAME, 0);
    ubo_off = 0;
    g_stage_off = 0;
    g_frame_seq++;
    pool_frame_done();
    dead_flush();
    dlss_begin_frame();
    rt_begin_frame();
    hd_frame();
    ckpt(fcb, CK_HD, g_hd_applied);
    look_time_begin();
    CHECK(vkResetDescriptorPool(dev, dpool, 0));
    frame_draws = frame_skipped_ffp = frame_skipped_rt = frame_skipped_other = 0;
}

static void rt_barrier(VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da);
static void stretch(const uint32_t *p)
{
    if (!fcb) return;
    if (getenv("HTA_VK_MAXDRAW") && frame_draws + frame_skipped_other >= atoi(getenv("HTA_VK_MAXDRAW"))) return;
    /* (the game copies the back buffer mid-scene for water refraction: not a DLSS point) */
    if (dlss_trace()) fprintf(stderr, "post stretch: %08x -> %08x rects %u/%u\n", p[0], p[1], p[2], p[7]);
    VkImageView v1, v2;
    image_t *src = color_target(p[0], &v1), *dst = color_target(p[1], &v2);
    if (!src || !dst) return;
    end_pass();
    ckpt(fcb, CK_STRETCH, (uint32_t)frame_draws);
    obj_t *ss_ = get_obj(p[0], 7, 0), *ds_ = get_obj(p[1], 7, 0);
    uint32_t sw = ss_ && ss_->sf_tex ? ss_->sf_w : src->w, sh = ss_ && ss_->sf_tex ? ss_->sf_h : src->h;
    uint32_t dw = ds_ && ds_->sf_tex ? ds_->sf_w : dst->w, dh = ds_ && ds_->sf_tex ? ds_->sf_h : dst->h;
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, ss_ ? ss_->sf_level : 0, ss_ ? ss_->sf_face : 0, 1},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, ds_ ? ds_->sf_level : 0, ds_ ? ds_->sf_face : 0, 1}};
    b.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1};
    b.dstOffsets[1] = (VkOffset3D){(int32_t)dw, (int32_t)dh, 1};
    {   /* rectangles are in game pixels; the back buffer may be the output-resolution image */
        float ssx = (g_post && p[0] == backbuffer_id) ? (float)g_final.w / bb_w : 1.0f, ssy = (g_post && p[0] == backbuffer_id) ? (float)g_final.h / bb_h : 1.0f;
        if (p[2]) { b.srcOffsets[0] = (VkOffset3D){(int32_t)(p[3] * ssx), (int32_t)(p[4] * ssy), 0}; b.srcOffsets[1] = (VkOffset3D){(int32_t)(p[5] * ssx), (int32_t)(p[6] * ssy), 1}; }
    }
    {
        float dsx = (g_post && p[1] == backbuffer_id) ? (float)g_final.w / bb_w : 1.0f, dsy = (g_post && p[1] == backbuffer_id) ? (float)g_final.h / bb_h : 1.0f;
        if (p[7]) { b.dstOffsets[0] = (VkOffset3D){(int32_t)(p[8] * dsx), (int32_t)(p[9] * dsy), 0}; b.dstOffsets[1] = (VkOffset3D){(int32_t)(p[10] * dsx), (int32_t)(p[11] * dsy), 1}; }
    }
    if (getenv("HTA_VK_TRACE"))
        fprintf(stderr, "stretch %08x(%ux%u lvl%u) -> %08x(%ux%u) src_is_bb=%d dst_is_bb=%d rects %u/%u filter %u\n", p[0], sw, sh,
                ss_ ? ss_->sf_level : 0, p[1], dw, dh, src == &color, dst == &color, p[2], p[7], p[12]);
    if (src == dst) return;
    to_layout(fcb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    /* the same pair may be copied again with both layouts already right: still one after the other */
    rt_barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
               VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdBlitImage(fcb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   p[12] == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    /* After DLSS the game copies the whole back buffer into a texture of about its (render) size and draws it
       full-screen again (colour/glow post-processing): keep an output-resolution copy so that pass does not
       throw the upscaled detail away. Draws in this frame sample the copy instead. */
    if (g_post && src == &g_final && !p[2] && !p[7] && ds_ && ds_->sf_tex && ds_->sf_level == 0 && ds_->sf_face == 0 &&
        (uint64_t)dw * dh * 2 >= (uint64_t)bb_w * bb_h) {
        obj_t *t = get_obj(ds_->sf_tex, 3, 0);
        if (t && t->has_img && t->tex_kind == 0) {
            uint32_t hw = (uint32_t)((uint64_t)dw * g_final.w / bb_w), hh = (uint32_t)((uint64_t)dh * g_final.h / bb_h);
            if (!t->hi.img || t->hi.w != hw || t->hi.h != hh || t->hi.fmt != t->img.fmt) {
                if (t->hi.img) dead_push(t->hi.img, t->hi.view, VK_NULL_HANDLE, t->hi.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
                VkComponentMapping id = SWZ_ID;
                t->hi = make_image(t->img.fmt, hw, hh, 1, 0, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT, id);
            }
            VkImageBlit hb = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
            hb.srcOffsets[1] = (VkOffset3D){(int32_t)g_final.w, (int32_t)g_final.h, 1};
            hb.dstOffsets[1] = (VkOffset3D){(int32_t)hw, (int32_t)hh, 1};
            to_layout(fcb, &t->hi, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdBlitImage(fcb, g_final.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->hi.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &hb,
                           VK_FILTER_LINEAR);
            to_layout(fcb, &t->hi, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            t->hi_index = g_dlss_index;
        }
    } else if (ds_ && ds_->sf_tex) {
        obj_t *t = get_obj(ds_->sf_tex, 3, 0);
        if (t) t->hi_index = 0; /* overwritten at its own resolution */
    }
}

static void write_ppm(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    uint8_t *row = malloc(w * 3);
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = bgra + (y * w + x) * 4;
            row[x * 3] = p[2];
            row[x * 3 + 1] = p[1];
            row[x * 3 + 2] = p[0];
        }
        fwrite(row, 1, w * 3, f);
    }
    free(row);
    fclose(f);
}

/* ---------- window presentation (live mode) ---------- */
static VkSwapchainKHR g_swap;
static VkImage g_swap_img[8];
static uint32_t g_nswap, g_swap_w, g_swap_h;
static VkFormat g_swap_fmt;
static VkSemaphore g_acquire_sem, g_render_sem[8]; /* one "render done" semaphore per swapchain image */

static void create_swapchain(void)
{
    vkDeviceWaitIdle(dev);
    VkSurfaceCapabilitiesKHR caps;
    CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, g_surface, &caps));
    uint32_t nf = 32;
    VkSurfaceFormatKHR fmts[32];
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, g_surface, &nf, fmts);
    VkSurfaceFormatKHR f = fmts[0];
    for (uint32_t i = 0; i < nf; i++) /* only the core sRGB colour space (no VK_EXT_swapchain_colorspace) */
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) f = fmts[i];
    int ww, wh;
    SDL_GetWindowSizeInPixels(g_window, &ww, &wh);
    VkExtent2D ext = caps.currentExtent.width != 0xFFFFFFFFu ? caps.currentExtent : (VkExtent2D){(uint32_t)ww, (uint32_t)wh};
    if (!ext.width || !ext.height) return;
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    /* MAILBOX: newest frame wins, no tearing, lowest latency; FIFO is always available */
    VkPresentModeKHR pmode = VK_PRESENT_MODE_FIFO_KHR, modes[8];
    uint32_t nm = 8;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, g_surface, &nm, modes);
    for (uint32_t i = 0; i < nm && !g_set.vsync; i++)
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) pmode = VK_PRESENT_MODE_MAILBOX_KHR;
    VkSwapchainKHR old = g_swap;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_surface, .minImageCount = count,
                                   .imageFormat = f.format, .imageColorSpace = f.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
                                   .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                   .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                   .presentMode = pmode, .clipped = VK_TRUE, .oldSwapchain = old};
    CHECK(vkCreateSwapchainKHR(dev, &ci, NULL, &g_swap));
    if (old) vkDestroySwapchainKHR(dev, old, NULL);
    g_nswap = 8;
    CHECK(vkGetSwapchainImagesKHR(dev, g_swap, &g_nswap, g_swap_img));
    g_swap_w = ext.width;
    g_swap_h = ext.height;
    g_swap_fmt = f.format;
    if (!g_acquire_sem) {
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        CHECK(vkCreateSemaphore(dev, &si, NULL, &g_acquire_sem));
        for (int i = 0; i < 8; i++) CHECK(vkCreateSemaphore(dev, &si, NULL, &g_render_sem[i]));
    }
}

/* finishes the frame command buffer: game image -> window (aspect kept), submit, present */

/* ======================= settings (F1 menu) ======================= */

static void settings_path(char *out, size_t n) { snprintf(out, n, "%s/game/hta_vk.cfg", g_root); }
static void settings_load(void)
{
    g_set.fog = FOG_DEFAULT; /* unless the file says otherwise */
    g_set.grade = GRADE_DEFAULT;
    g_set.hdtex = HDTEX_DEFAULT;
    g_set.nrm = NRM_DEFAULT;
    g_set.head = HEAD_DEFAULT;
    g_set.sky = SKY_DEFAULT;
    g_set.grass = GRASS_DEFAULT;
    g_set.flora = FLORA_DEFAULT;
    g_set.air = AIR_DEFAULT;
    char path[1024];
    settings_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        int v;
        if (sscanf(line, "upscaler=%d", &v) == 1) g_set.upscaler = v;
        else if (sscanf(line, "quality=%d", &v) == 1) g_set.quality = v;
        else if (sscanf(line, "sharpness=%d", &v) == 1) g_set.sharpness = v;
        else if (sscanf(line, "vsync=%d", &v) == 1) g_set.vsync = v;
        else if (sscanf(line, "fullscreen=%d", &v) == 1) g_set.fullscreen = v;
        else if (sscanf(line, "fps_limit=%d", &v) == 1) g_set.fps_limit = v;
        else if (sscanf(line, "pad_sens=%d", &v) == 1) g_set.pad_sens = v < 1 ? 1 : v > 10 ? 10 : v;
        /* kept as written on a device without ray query: the menu then shows it as unavailable */
        else if (sscanf(line, "rt=%d", &v) == 1) g_set.rt = v < 0 ? 0 : v >= RT_MODES ? RT_MODES - 1 : v;
        else if (sscanf(line, "rt_shadow=%d", &v) == 1) g_set.rt_shadow = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "rt_ao=%d", &v) == 1) g_set.rt_ao = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "fog=%d", &v) == 1) g_set.fog = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "grade=%d", &v) == 1) g_set.grade = v < 0 || v >= GRADE_COUNT ? GRADE_OFF : v;
        else if (sscanf(line, "hdtex=%d", &v) == 1) g_set.hdtex = v != 0;
        else if (sscanf(line, "nrm=%d", &v) == 1) g_set.nrm = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "head=%d", &v) == 1) g_set.head = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "sky=%d", &v) == 1) g_set.sky = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "grass=%d", &v) == 1) g_set.grass = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "flora=%d", &v) == 1) g_set.flora = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "air=%d", &v) == 1) g_set.air = v < 0 ? 0 : v > 10 ? 10 : v;
        else if (sscanf(line, "grade_str=%d", &v) == 1) g_set.grade_str = v < 0 ? 0 : v > 10 ? 10 : v;
    }
    fclose(f);
    if (g_set.quality < 0 || g_set.quality > 4) g_set.quality = 0;
    if (g_set.upscaler > 1 && !hta_dlss_available()) g_set.upscaler = 1; /* no DLSS here: use FSR */
}
static void settings_save(void)
{
    char path[1024];
    settings_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) return;
    int ow = 0, oh = 0;
    SDL_DisplayID d = g_window ? SDL_GetDisplayForWindow(g_window) : 0;
    const SDL_DisplayMode *m = d ? SDL_GetDesktopDisplayMode(d) : NULL;
    if (m) { ow = (int)(m->w * m->pixel_density); oh = (int)(m->h * m->pixel_density); }
    fprintf(f, "# hta-vk settings (F1 menu). quality = render scale, applied when the game starts\n");
    fprintf(f, "upscaler=%d\nquality=%d\nsharpness=%d\nvsync=%d\nfullscreen=%d\nfps_limit=%d\npad_sens=%d\n", g_set.upscaler, g_set.quality,
            g_set.sharpness, g_set.vsync, g_set.fullscreen, g_set.fps_limit, g_set.pad_sens);
    fprintf(f, "rt=%d\nrt_shadow=%d\nrt_ao=%d\nfog=%d\n", g_set.rt, g_set.rt_shadow, g_set.rt_ao, g_set.fog);
    fprintf(f, "grade=%d\ngrade_str=%d\nhdtex=%d\nnrm=%d\nhead=%d\nsky=%d\ngrass=%d\nflora=%d\nair=%d\n", g_set.grade, g_set.grade_str, g_set.hdtex, g_set.nrm, g_set.head, g_set.sky, g_set.grass, g_set.flora, g_set.air);
    if (ow) fprintf(f, "output_w=%d\noutput_h=%d\nrender_w=%d\nrender_h=%d\n", ow, oh, (int)(ow * k_scale[g_set.quality]) & ~1,
                    (int)(oh * k_scale[g_set.quality]) & ~1);
    fclose(f);
}

/* ======================= FSR 1 ======================= */
void hta_fsr_easu_con(uint32_t c[16], float in_w, float in_h, float out_w, float out_h);
void hta_fsr_rcas_con(uint32_t c[4], float sharpness_stops);
static VkPipeline g_fsr_easu, g_fsr_rcas;
static VkPipelineLayout g_fsr_layout;
static VkDescriptorSetLayout g_fsr_dsl;
static VkDescriptorPool g_fsr_pool;
static VkDescriptorSet g_fsr_set[3]; /* EASU, RCAS (FSR), RCAS after DLSS */
static VkSampler g_fsr_sampler;
static image_t g_fsr_mid, g_fsr_out;

static VkShaderModule load_spv(const char *name)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/out/%s", g_root, name);
    size_t sn;
    uint32_t *spv = read_file(path, &sn);
    if (!spv) die("missing %s (make -C vk/host shaders)", path);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sn, .pCode = spv};
    VkShaderModule m;
    CHECK(vkCreateShaderModule(dev, &ci, NULL, &m));
    free(spv);
    return m;
}

static void fsr_init(void)
{
    if (g_fsr_easu) return;
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &g_fsr_dsl));
    VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_fsr_dsl,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    CHECK(vkCreatePipelineLayout(dev, &pci, NULL, &g_fsr_layout));
    const char *names[2] = {"fsr_easu.spv", "fsr_rcas.spv"};
    VkPipeline *out[2] = {&g_fsr_easu, &g_fsr_rcas};
    for (int i = 0; i < 2; i++) {
        VkShaderModule m = load_spv(names[i]);
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                          .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                          .layout = g_fsr_layout};
        CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, out[i]));
        vkDestroyShaderModule(dev, m, NULL);
    }
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3}};
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 3, .poolSizeCount = 2, .pPoolSizes = ps};
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &g_fsr_pool));
    VkDescriptorSetLayout ls[3] = {g_fsr_dsl, g_fsr_dsl, g_fsr_dsl};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = g_fsr_pool, .descriptorSetCount = 3, .pSetLayouts = ls};
    CHECK(vkAllocateDescriptorSets(dev, &ai, g_fsr_set));
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
                               .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    CHECK(vkCreateSampler(dev, &sci, NULL, &g_fsr_sampler));
}

static void fsr_images(uint32_t w, uint32_t h)
{
    if (g_fsr_out.img && g_fsr_out.w == w && g_fsr_out.h == h) return;
    image_retire(&g_fsr_mid);
    image_retire(&g_fsr_out);
    VkComponentMapping id = SWZ_ID;
    g_fsr_mid = make_image(VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 0, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, id);
    g_fsr_out = make_image(VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 0, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, id);
}

/* color (game resolution) -> EASU -> RCAS -> g_fsr_out (w x h, TRANSFER_SRC) */
static void fsr_run(uint32_t w, uint32_t h)
{
    fsr_init();
    fsr_images(w, h);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(fcb, &g_fsr_mid, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &g_fsr_out, VK_IMAGE_LAYOUT_GENERAL);
    VkDescriptorImageInfo in0 = {g_fsr_sampler, color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo out0 = {VK_NULL_HANDLE, g_fsr_mid.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo in1 = {g_fsr_sampler, g_fsr_mid.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo out1 = {VK_NULL_HANDLE, g_fsr_out.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[4] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fsr_set[0], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &in0},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fsr_set[0], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &out0},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fsr_set[1], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &in1},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fsr_set[1], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &out1}};
    vkUpdateDescriptorSets(dev, 4, wr, 0, NULL);
    uint32_t con[16];
    hta_fsr_easu_con(con, (float)bb_w, (float)bb_h, (float)w, (float)h);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr_easu);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr_layout, 0, 1, &g_fsr_set[0], 0, NULL);
    vkCmdPushConstants(fcb, g_fsr_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, con);
    vkCmdDispatch(fcb, (w + 7) / 8, (h + 7) / 8, 1);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(fcb, &di);
    uint32_t rc[16] = {0};
    hta_fsr_rcas_con(rc, g_set.sharpness * 0.2f);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr_rcas);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr_layout, 0, 1, &g_fsr_set[1], 0, NULL);
    vkCmdPushConstants(fcb, g_fsr_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, rc);
    vkCmdDispatch(fcb, (w + 7) / 8, (h + 7) / 8, 1);
    to_layout(fcb, &g_fsr_out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
}


/* ======================= DLSS ======================= */
static int g_dlss_on;          /* DLSS active for the current frame */
static int g_mv_ready;         /* this frame's motion vectors are complete (per object + camera) */
static int g_post;             /* past the DLSS point: the back buffer is g_final (output resolution) */
static uint32_t g_depth_view_serial;
static VkImageView g_depth_view;
static float g_jx, g_jy;       /* jitter of this frame in render pixels (x right, y down) */
/* g_dlss_index: declared at the top */
static float g_cam_view[16], g_cam_proj[16], g_prev_vp[16];
static int g_have_prev_vp, g_dlss_reset = 1;
static uint32_t g_out_w, g_out_h; /* letterboxed output size */
static VkPipeline g_mv_pipe;
static VkPipelineLayout g_mv_layout;
static VkDescriptorSetLayout g_mv_dsl;
static VkDescriptorPool g_mv_pool;
static VkDescriptorSet g_mv_set;

static void mat4_mul(const float *a, const float *b, float *o) /* row-major o = a * b */
{
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float v = 0;
            for (int k = 0; k < 4; k++) v += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = v;
        }
    memcpy(o, t, sizeof t);
}
static int mat4_inv(const float *m, float *o)
{
    float inv[16];
    inv[0] = m[5]*m[10]*m[15]-m[5]*m[11]*m[14]-m[9]*m[6]*m[15]+m[9]*m[7]*m[14]+m[13]*m[6]*m[11]-m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15]+m[4]*m[11]*m[14]+m[8]*m[6]*m[15]-m[8]*m[7]*m[14]-m[12]*m[6]*m[11]+m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15]-m[4]*m[11]*m[13]-m[8]*m[5]*m[15]+m[8]*m[7]*m[13]+m[12]*m[5]*m[11]-m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]+m[4]*m[10]*m[13]+m[8]*m[5]*m[14]-m[8]*m[6]*m[13]-m[12]*m[5]*m[10]+m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15]+m[1]*m[11]*m[14]+m[9]*m[2]*m[15]-m[9]*m[3]*m[14]-m[13]*m[2]*m[11]+m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15]-m[0]*m[11]*m[14]-m[8]*m[2]*m[15]+m[8]*m[3]*m[14]+m[12]*m[2]*m[11]-m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15]+m[0]*m[11]*m[13]+m[8]*m[1]*m[15]-m[8]*m[3]*m[13]-m[12]*m[1]*m[11]+m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14]-m[0]*m[10]*m[13]-m[8]*m[1]*m[14]+m[8]*m[2]*m[13]+m[12]*m[1]*m[10]-m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15]-m[1]*m[7]*m[14]-m[5]*m[2]*m[15]+m[5]*m[3]*m[14]+m[13]*m[2]*m[7]-m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15]+m[0]*m[7]*m[14]+m[4]*m[2]*m[15]-m[4]*m[3]*m[14]-m[12]*m[2]*m[7]+m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15]-m[0]*m[7]*m[13]-m[4]*m[1]*m[15]+m[4]*m[3]*m[13]+m[12]*m[1]*m[7]-m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]+m[0]*m[6]*m[13]+m[4]*m[1]*m[14]-m[4]*m[2]*m[13]-m[12]*m[1]*m[6]+m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11]+m[1]*m[7]*m[10]+m[5]*m[2]*m[11]-m[5]*m[3]*m[10]-m[9]*m[2]*m[7]+m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11]-m[0]*m[7]*m[10]-m[4]*m[2]*m[11]+m[4]*m[3]*m[10]+m[8]*m[2]*m[7]-m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]+m[0]*m[7]*m[9]+m[4]*m[1]*m[11]-m[4]*m[3]*m[9]-m[8]*m[1]*m[7]+m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10]-m[0]*m[6]*m[9]-m[4]*m[1]*m[10]+m[4]*m[2]*m[9]+m[8]*m[1]*m[6]-m[8]*m[2]*m[5];
    float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (det == 0) return 0;
    for (int i = 0; i < 16; i++) o[i] = inv[i] / det;
    return 1;
}
static float halton(uint32_t i, uint32_t b)
{
    float f = 1, r = 0;
    while (i > 0) { f /= b; r += f * (i % b); i /= b; }
    return r;
}

/* decide at the start of a frame whether DLSS runs and pick this frame's jitter */
static int mv_test(void) { static int t = -1; if (t < 0) t = getenv("HTA_VK_MVTEST") ? atoi(getenv("HTA_VK_MVTEST")) : 0; return t; }
static void mv_frame_begin(void);
static void dlss_begin_frame(void)
{
    g_post = 0;
    g_scene_depth_draws = 0;
    g_dlss_on = 0;
    g_mv_on = 0;
    g_mv_cleared = 0;
    g_mv_ready = 0;
    if (mv_test()) { g_mv_on = 1; mv_frame_begin(); return; } /* motion vectors without DLSS (lavapipe test) */
    /* HTA_VK_DLSSTEST=<output/render ratio>: DLSS on a replayed stream (quality HTA_VK_DLSSQ, default 0 = DLAA) */
    static float test_ratio = -1;
    if (test_ratio < 0) test_ratio = getenv("HTA_VK_DLSSTEST") ? (float)atof(getenv("HTA_VK_DLSSTEST")) : 0;
    if (test_ratio > 0 && hta_dlss_available() && bb_w) {
        g_set.quality = getenv("HTA_VK_DLSSQ") ? atoi(getenv("HTA_VK_DLSSQ")) : 0;
    } else if (!g_live || g_set.upscaler != 2 || !hta_dlss_available() || !g_swap_w || !bb_w) { mv_frame_begin(); return; }
    float sx = test_ratio > 0 ? test_ratio : (float)g_swap_w / bb_w, sy = test_ratio > 0 ? test_ratio : (float)g_swap_h / bb_h, sc = sx < sy ? sx : sy;
    g_out_w = (uint32_t)(bb_w * sc) & ~1u;
    g_out_h = (uint32_t)(bb_h * sc) & ~1u;
    if (g_out_w < bb_w) { mv_frame_begin(); return; } /* DLSS does not downscale */
    float ratio = (float)g_out_w / bb_w;
    uint32_t phases = (uint32_t)(8.0f * ratio * ratio + 0.5f);
    if (phases < 8) phases = 8;
    g_dlss_index++;
    uint32_t i = 1 + g_dlss_index % phases;
    g_jx = halton(i, 2) - 0.5f;
    g_jy = halton(i, 3) - 0.5f;
    g_dlss_on = 1;
    g_mv_on = 1;
    mv_frame_begin();
}

/* ---- per-object motion vectors: each scene draw's vertex constants, matched with the previous frame's ----
   A draw is identified by shader, vertex/index buffer and range; repeats of the same key in one frame
   (instances of a mesh) are told apart by their order. */
#define MVK_SLOTS 16384u
#define MVA_SIZE (16u << 20)
typedef struct { uint64_t key; uint32_t off, len; } mvk_t;
static mvk_t *g_mvk[2];
static uint8_t *g_mva[2];
static uint32_t g_mva_used[2];
static int g_mvcur, g_mv_was_on;
static void mv_frame_begin(void)
{
    if (!g_mvk[0]) {
        for (int i = 0; i < 2; i++) { g_mvk[i] = calloc(MVK_SLOTS, sizeof(mvk_t)); g_mva[i] = malloc(MVA_SIZE); }
    }
    if ((g_rt_supported && rt_mode() >= 2) || fog_strength() > 0) g_mv_on = 1; /* AO and fog reproject their history */
    if (!g_mv_on) { g_mv_was_on = 0; return; }
    if (!g_mv_was_on) memset(g_mvk[g_mvcur], 0, MVK_SLOTS * sizeof(mvk_t)); /* nothing valid from before */
    g_mv_was_on = 1;
    g_mvcur ^= 1;
    memset(g_mvk[g_mvcur], 0, MVK_SLOTS * sizeof(mvk_t));
    g_mva_used[g_mvcur] = 0;
}
static mvk_t *mvk_find(int t, uint64_t key)
{
    uint32_t i = (uint32_t)(key ^ (key >> 31)) & (MVK_SLOTS - 1);
    for (uint32_t n = 0; n < MVK_SLOTS; n++, i = (i + 1) & (MVK_SLOTS - 1))
        if (!g_mvk[t][i].key || g_mvk[t][i].key == key) return &g_mvk[t][i];
    return NULL;
}
static uint64_t mv_draw_key(uint32_t shader, uint32_t pt, int indexed, int32_t base, uint32_t start, uint32_t count)
{
    uint32_t f[10] = {shader, pt, (uint32_t)indexed, (uint32_t)base, start, count, stream_vb[0], stream_off[0], indexed ? cur_ib : 0, stream_vb[1]};
    uint64_t h = 1469598103934665603ull;
    const uint8_t *b = (const uint8_t *)f;
    for (size_t i = 0; i < sizeof f; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
/* remember this draw's constants; returns the previous frame's (NULL: no match) */
static const void *mv_prev_consts(uint64_t key0, const void *data, uint32_t len)
{
    mvk_t *e = NULL;
    uint64_t key = 0;
    for (uint64_t occ = 0; occ < 4096; occ++) {
        key = (key0 + occ * 0x9E3779B97F4A7C15ull) | 1;
        e = mvk_find(g_mvcur, key);
        if (!e) return NULL;
        if (!e->key) break;
        e = NULL;
    }
    if (!e) return NULL;
    if (g_mva_used[g_mvcur] + len <= MVA_SIZE) {
        e->key = key; e->off = g_mva_used[g_mvcur]; e->len = len;
        memcpy(g_mva[g_mvcur] + e->off, data, len);
        g_mva_used[g_mvcur] += (len + 15) & ~15u;
    }
    mvk_t *p = mvk_find(g_mvcur ^ 1, key);
    if (!p || !p->key || p->len != len) return NULL;
    return g_mva[g_mvcur ^ 1] + p->off;
}

static void mv_init(void)
{
    if (g_mv_pipe) return;
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &g_mv_dsl));
    VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 128};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_mv_dsl,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    CHECK(vkCreatePipelineLayout(dev, &pci, NULL, &g_mv_layout));
    VkShaderModule m = load_spv("dlss_mv.spv");
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = g_mv_layout};
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_mv_pipe));
    vkDestroyShaderModule(dev, m, NULL);
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps};
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &g_mv_pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = g_mv_pool, .descriptorSetCount = 1, .pSetLayouts = &g_mv_dsl};
    CHECK(vkAllocateDescriptorSets(dev, &ai, &g_mv_set));
}

static image_t g_dlss_raw; /* DLSS output before RCAS sharpening (output resolution) */
static void dlss_images(void)
{
    VkComponentMapping id = SWZ_ID;
    if (!g_dlss_raw.img || g_dlss_raw.w != g_out_w || g_dlss_raw.h != g_out_h) {
        image_retire(&g_dlss_raw);
        /* NGX clears its output on a reset: TRANSFER_DST is required (without it: Xid 69 on the RTX) */
        g_dlss_raw = make_image(VK_FORMAT_R8G8B8A8_UNORM, g_out_w, g_out_h, 1, 0,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT, id);
    }
    if (!g_final.img || g_final.w != g_out_w || g_final.h != g_out_h) {
        image_retire(&g_final);
        g_final = make_image(VK_FORMAT_R8G8B8A8_UNORM, g_out_w, g_out_h, 1, 0,
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, id);
        g_dlss_reset = 1;
    }
    mv_image();
}

static void mv_image(void)
{
    VkComponentMapping id = SWZ_ID;
    if (!g_mv.img || g_mv.w != bb_w || g_mv.h != bb_h) {
        image_retire(&g_mv);
        g_mv = make_image(VK_FORMAT_R16G16_SFLOAT, bb_w, bb_h, 1, 0,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, id);
    }
}

static image_t *depth_target(uint32_t id);
static void end_pass(void);
static int g_dlss_ran;

/* Motion vectors of the finished scene: the per-object ones are in g_mv already; fill the rest with
   camera motion from the depth. Used by ambient occlusion and by DLSS. */
static buffer_t g_mvdump;  /* HTA_VK_MVTEST: copy of the motion vectors of this frame */
static void mv_finish(void)
{
    if (!g_mv_on || g_post) return;
    ckpt(fcb, CK_MV, 0);
    g_mv_on = 0; /* motion vectors of this frame are complete */
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!di || !color.img || !g_mv_cleared) { g_dlss_on = 0; return; }
    end_pass();
    mv_init();
    if (g_dlss_on) dlss_images();
    else mv_image();
    if (g_depth_view_serial != di->serial) {
        if (g_depth_view) dead_push(VK_NULL_HANDLE, g_depth_view, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = di->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = di->fmt, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(dev, &vi, NULL, &g_depth_view));
        g_depth_view_serial = di->serial;
    }
    /* camera motion vectors from depth */
    float vp[16], inv[16];
    mat4_mul(g_cam_view, g_cam_proj, vp);
    if (!mat4_inv(vp, inv)) memcpy(inv, vp, sizeof inv);
    if (!g_have_prev_vp) { memcpy(g_prev_vp, vp, sizeof vp); g_have_prev_vp = 1; g_dlss_reset = 1; }
    to_layout(fcb, di, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &g_mv, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_GENERAL);
    if (g_dlss_on) { to_layout(fcb, &g_final, VK_IMAGE_LAYOUT_GENERAL); to_layout(fcb, &g_dlss_raw, VK_IMAGE_LAYOUT_GENERAL); }
    VkDescriptorImageInfo din = {g_fsr_sampler ? g_fsr_sampler : VK_NULL_HANDLE, g_depth_view, VK_IMAGE_LAYOUT_GENERAL};
    if (!din.sampler) { fsr_init(); din.sampler = g_fsr_sampler; }
    VkDescriptorImageInfo dout = {VK_NULL_HANDLE, g_mv.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_mv_set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &din},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_mv_set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &dout}};
    vkUpdateDescriptorSets(dev, 2, wr, 0, NULL);
    float pc[32];
    memcpy(pc, inv, 64);       /* row-major D3D matrix read as GLSL column-major = transpose: mat * v works */
    memcpy(pc + 16, g_prev_vp, 64);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mv_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_mv_layout, 0, 1, &g_mv_set, 0, NULL);
    vkCmdPushConstants(fcb, g_mv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 128, pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(fcb, &dep);
    if (mv_test() || (!g_live && getenv("HTA_VK_MVDUMP"))) { /* HTA_VK_MVTEST: keep the vectors for end_frame */
        if (!g_mvdump.buf) g_mvdump = make_buffer((VkDeviceSize)bb_w * bb_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {bb_w, bb_h, 1}};
        vkCmdCopyImageToBuffer(fcb, g_mv.img, VK_IMAGE_LAYOUT_GENERAL, g_mvdump.buf, 1, &c);
        vkCmdPipelineBarrier2(fcb, &dep);
    }
    memcpy(g_prev_vp, vp, sizeof vp);
    g_mv_ready = 1;
}

/* DLSS step of scene_end(): upscale the finished scene and continue the frame at output resolution. */
static void dlss_point(void)
{
    mv_finish();
    if (!g_mv_ready || !g_dlss_on || g_post) return;
    image_t *di = depth_target(main_ds);
    end_pass();
    to_layout(fcb, di, VK_IMAGE_LAYOUT_GENERAL); /* the RT passes may have moved them since mv_finish() */
    to_layout(fcb, &g_mv, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &g_final, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &g_dlss_raw, VK_IMAGE_LAYOUT_GENERAL);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    int q = g_set.quality; /* 0 native = DLAA */
    float js = getenv("HTA_DLSS_JSIGN") ? -1.0f : 1.0f;
    if (g_ring_hdr) g_ring_hdr->host_heartbeat++; /* feature creation can take seconds: tell the game we live */
    ckpt(fcb, CK_DLSS_EVAL, (uint32_t)g_dlss_reset);
    int ok = hta_dlss_create(fcb, bb_w, bb_h, g_out_w, g_out_h, q) &&
             hta_dlss_eval(fcb, color.img, color.view, color.fmt, di->img, g_depth_view, di->fmt, g_mv.img, g_mv.view, g_mv.fmt,
                           g_dlss_raw.img, g_dlss_raw.view, g_dlss_raw.fmt, js * g_jx, js * g_jy, g_dlss_reset, 0.0f);
    ckpt(fcb, CK_DLSS_DONE, (uint32_t)ok);
    vkCmdPipelineBarrier2(fcb, &dep);
    if (ok) { /* DLSS 3+ does not sharpen: RCAS with the menu's sharpness, raw -> g_final */
        VkDescriptorImageInfo in = {g_fsr_sampler, g_dlss_raw.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo out = {VK_NULL_HANDLE, g_final.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w2[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fsr_set[2], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &in},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fsr_set[2], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &out}};
        vkUpdateDescriptorSets(dev, 2, w2, 0, NULL);
        uint32_t rc[16] = {0};
        static int sh_env = -2;
        if (sh_env == -2) sh_env = getenv("HTA_DLSS_SHARP") ? atoi(getenv("HTA_DLSS_SHARP")) : -1; /* test: 0..10 like the menu field */
        hta_fsr_rcas_con(rc, (sh_env >= 0 ? sh_env : g_set.sharpness) * 0.2f);
        ckpt(fcb, CK_RCAS, 0);
        vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr_rcas);
        vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fsr_layout, 0, 1, &g_fsr_set[2], 0, NULL);
        vkCmdPushConstants(fcb, g_fsr_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, rc);
        vkCmdDispatch(fcb, (g_out_w + 7) / 8, (g_out_h + 7) / 8, 1);
        vkCmdPipelineBarrier2(fcb, &dep);
        ckpt(fcb, CK_RCAS_DONE, 0);
    }
    g_dlss_reset = 0;
    if (!ok) { g_dlss_on = 0; return; }
    g_post = 1;
    g_dlss_ran = 1;
}

/* ======================= ray tracing (docs/RT_PLAN.md) ======================= */
/* Stage 1: no rays yet. Checks and logs the camera matrices and the sun the later passes use. */
#define RT_SUNS 16
static struct { float dir[3], color[3]; int votes; } g_rt_sunv[RT_SUNS]; /* this frame: light 0 of world-space draws */
static float g_rt_sun_color[3] = {1.0f, 0.85f, 0.6f};
static struct { int valid; float color[3], start, end; } g_game_fog; /* D3D fog of the scene draws */
static int g_rt_nsun;
static int g_rt_vp_draws, g_rt_vp_col, g_rt_vp_row; /* shader draws seen / c0..c3 == View*P (as columns / rows) */
static float g_rt_vp_err, g_rt_vp_best;             /* max |difference| of matching draws / smallest relative one */
static float g_rt_sun[3];                           /* sun: direction the light travels, world space */
static int g_rt_sun_valid;
static buffer_t g_rtdbg;
static struct { uint32_t w, h; float p00, p11, p22, p32; } g_rtdbg_info;
static int g_rtdbg_pending;

/* ---- geometry capture (stage 2): scene draws write their clip-space positions into g_rt_pos from the
   vertex shader; the host builds a triangle list per draw (indices relative to the draw's first slot).
   Hard limits: a draw that does not fit is left out of RT, never written past a buffer. ---- */
#define RT_MAX_VERTS (4u << 20)
#define RT_MAX_INDICES (12u << 20)
#define RT_MAX_GEOMS 8192u
#define RT_KIND_SCENE 0  /* in the TLAS */
#define RT_KIND_WALL 1   /* depth-only wall: never in the TLAS, its pixels are recognised by it */
#define RT_KIND_CUTOUT 2 /* alpha-tested: a second BLAS whose hits are confirmed by the shader */
#define RT_KIND_RECV 3   /* alpha-blended with depth write (road strips, patches lying on the terrain): its own
                            BLAS, not an occluder - rays only use it to recognise the surface of a pixel */
#define RT_KIND_GRASS 4  /* L4: terrain layers / roads without a depth write: captured for the grass only, never in a BLAS */
#define RT_BLAS 3        /* scene, cut-outs, receivers */
#define RT_MAX_WALL 64u  /* wall triangles kept for the shaders */
typedef struct { uint32_t first_slot, nverts, first_index, nindices, kind, tex, alpha, gcls; } rt_geom; /* L4 gcls: 1 grass tile, 2 road strip, 4 other terrain, 8 rock / paved terrain, 16 ploughed field */ /* tex/alpha: cut-outs */
/* textures of this frame's cut-outs (index = rt_geom.tex); the views stay alive until the frame is done */
static VkImageView g_cut_view[RT_MAX_TEXTURES];
static VkSampler g_cut_samp[RT_MAX_TEXTURES];
static uint32_t g_cut_ntex;
static int g_cut_written; /* the cut-out descriptor set holds this frame's textures */
static uint32_t g_rt_wall[RT_MAX_WALL][3], g_rt_nwall; /* absolute slots */
static buffer_t g_rt_pos, g_rt_idx, g_rt_idx_stage;
static rt_geom g_rt_geoms[RT_MAX_GEOMS];
static uint32_t g_rt_ngeom, g_rt_nverts, g_rt_nidx;
static struct { int alpha, depth_only, viewport, limit, bad, cut; } g_rt_skip; /* this frame; alpha: cut-outs left out */
static int g_rt_ready; /* this frame's capture is complete and visible to compute / AS builds */
static int g_rt_tlas_ready; /* the TLAS was built this frame: only then may it be traced */

static void rt_buffers(void)
{
    if (g_rt_pos.buf) return;
    VkBufferUsageFlags u = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                           VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    g_rt_pos = make_buffer((VkDeviceSize)RT_MAX_VERTS * 16, u, 0);
    g_rt_idx = make_buffer((VkDeviceSize)RT_MAX_INDICES * 4, u | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
    g_rt_uv = make_buffer((VkDeviceSize)RT_MAX_VERTS * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
    g_rt_idx_stage = make_buffer((VkDeviceSize)RT_MAX_INDICES * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
}

/* Can the alpha test punch holes into this draw? The game leaves the test on for nearly every model
   (truck, buildings), whose shaders write a constant alpha or sample textures without transparent texels.
   Only draws whose output alpha comes from a texture with transparent texels are cut-outs (leaves, fences). */
static int rt_cutout(const obj_t *ps)
{
    if (!rs[15] || rs[25] == 8) return 0;
    if ((rs[25] != 5 && rs[25] != 7) || (rs[24] & 0xFF) > RT_ALPHA_REF) return 1; /* not the usual GREATER(EQUAL) test */
    /* blended surfaces with a depth write and a low reference (roads: 10) only trim their invisible fringe */
    if (rs[27] && (rs[24] & 0xFF) < 64) return 0;
    for (int s = 0; s < 8; s++) {
        if (!(ps->atex & (1u << s)) || !cur_tex[s]) continue; /* no texture: white */
        obj_t *t = get_obj(cur_tex[s], 3, 0);
        if (!t || !t->has_img || t->is_rt || !t->tex_solid) return 1;
    }
    return 0;
}

/* Where a cut-out's alpha comes from: the one sampler of its output alpha whose texture has transparent
   texels, read with an unchanged texture coordinate that the vertex shader writes. Returns that texcoord
   set (>= 0) and the sampler stage, -1 when the draw cannot be alpha tested by a ray. */
static int rt_cutout_source(const obj_t *vs, const obj_t *ps, int ffp_v, int *stage)
{
    if (rs[25] != 5 && rs[25] != 7) return -1; /* only GREATER / GREATEREQUAL are reproduced */
    int found = -1;
    for (int s = 0; s < 8; s++) {
        if (!(ps->atex & (1u << s)) || !cur_tex[s]) continue;
        obj_t *t = get_obj(cur_tex[s], 3, 0);
        if (t && t->has_img && !t->is_rt && t->tex_solid) continue; /* this one never cuts */
        if (found >= 0 || !t || !t->has_img || t->is_rt || t->tex_kind != 0) return -1; /* two, or not a 2D texture */
        found = s;
    }
    if (found < 0) return -1;
    int tc = ps->atc[found];
    if (tc < 0 || (ffp_v ? tc != 0 : !(vs->tout & (1u << tc)))) return -1;
    *stage = found;
    return tc;
}

/* index of the stage's texture + sampler in this frame's table, -1 when full */
static int rt_cut_texture(int stage)
{
    obj_t *t = get_obj(cur_tex[stage], 3, 0);
    VkImageView v = t->rep.img ? t->rep.view : t->img.view;
    VkSampler sm = get_sampler(stage);
    for (uint32_t i = 0; i < g_cut_ntex; i++)
        if (g_cut_view[i] == v && g_cut_samp[i] == sm) return (int)i;
    if (g_cut_ntex >= RT_MAX_TEXTURES) return -1;
    g_cut_view[g_cut_ntex] = v;
    g_cut_samp[g_cut_ntex] = sm;
    return (int)g_cut_ntex++;
}

/* Called for every draw right before it is recorded (all skip paths are behind us). Fills the vertex
   push constants: rt[0] = first slot (-1: do not write), rt[1] = first gl_VertexIndex, rt[2] = slots,
   rt[3] = texcoord set to capture for a cut-out (-1: none). */
static uint32_t g_gr_land_id; static uint64_t g_gr_land_seq; static float g_gr_land_uv[2]; /* L4: the level's colour map */
static void rt_capture_draw(int32_t rt[4], uint32_t pt, int indexed, int32_t base, uint32_t start, uint32_t count,
                            uint32_t min_index, uint32_t num_vertices, int ffp_v, const obj_t *ib, const obj_t *vs, const obj_t *ps)
{
    rt[0] = rt[3] = -1;
    rt[1] = rt[2] = 0;
    /* L4: which terrain layer / road strip this is (texture classes from hdtex.c) */
    if (getenv("HTA_VK_TILELOG") && g_last_frame == (uint32_t)atoi(getenv("HTA_VK_TILELOG")) && !ffp_v) {
        int any = 0;
        for (int sg = 0; sg < 8; sg++) { int cl = cur_tex[sg] ? hd_tex_class(cur_tex[sg]) : 0; if (cl == 2 || cl == 4 || cl == 5) any = 1; }
        if (any) {
            fprintf(stderr, "tile: tris %u z %u zw %u zf %u blend %u %u>%u atest %u vs %s ps %s :", count, rs[7], rs[14], rs[23], rs[27], rs[19], rs[20], rs[15], vs ? vs->sbase : "-", ps ? ps->sbase : "-");
            for (int sg = 0; sg < 8; sg++) if (cur_tex[sg]) { const char *nm = hd_tex_name(cur_tex[sg]); obj_t *to = get_obj(cur_tex[sg], 3, 0); fprintf(stderr, " %d=%d/%s/%016llx/%ux%u", sg, hd_tex_class(cur_tex[sg]), nm ? nm : "?", (unsigned long long)hd_tex_hash(cur_tex[sg]), to ? to->img.w : 0, to ? to->img.h : 0); }
            fprintf(stderr, "\n");
        }
    }
    uint32_t gcls = 0;
    if ((look_grass_level() || look_flora_level()) && !ffp_v) {
        int c0 = cur_tex[0] ? hd_tex_class(cur_tex[0]) : 0, c1 = cur_tex[1] ? hd_tex_class(cur_tex[1]) : 0;
        if (c0 == 5 || c1 == 5) gcls = 2;
        else if (rs[14] && !rs[27] && (c0 == 7 || c1 == 2 || c1 == 4 || c1 == 6 || c1 == 8)) { /* the opaque layer of a terrain tile */
            gcls = c1 == 2 ? 1 : c1 == 4 ? 8 : c1 == 8 ? 16 : 4;
            /* the third texture is the colour map of the whole level, addressed by world x, z times constant 9 */
            if (c0 == 7 && cur_tex[2] && vsc[9][0] != 0) { g_gr_land_id = cur_tex[2]; g_gr_land_uv[0] = vsc[9][0]; g_gr_land_uv[1] = vsc[9][1]; g_gr_land_seq = g_frame_seq; }
        }
    }
    /* opaque scene geometry: back buffer before the end of the scene, depth tested and written, triangles */
    if (!g_rt_geo || g_scene_done || g_post || cur_rt != backbuffer_id || !g_pass_depth || ffp_v == 2 || !rs[7] || pt < 4 || pt > 6)
        return;
    int grass_only = 0;
    if (!rs[14]) { /* a layer drawn without a depth write: only the grass wants it */
        if (!gcls) return;
        grass_only = 1;
    }
    /* Depth only (colour mask 0): not visible geometry. The game draws six such quads per frame as a wall
       ~1100-1500 units ahead (the "sky depth"); in the TLAS they would block every ray to the sun. Their
       vertices are still captured so that the wall's pixels can be recognised. */
    uint32_t kind = RT_KIND_SCENE, alpha = 0;
    int texcoord = -1, stage = 0;
    if (grass_only) kind = RT_KIND_GRASS;
    else if (!(rs[168] & 0xF)) { g_rt_skip.depth_only++; kind = RT_KIND_WALL; }
    else if (rt_cutout(ps)) { /* leaves, fences: alpha tested by the rays */
        texcoord = rt_cutout_source(vs, ps, ffp_v, &stage);
        if (texcoord < 0) { g_rt_skip.alpha++; return; }
        kind = RT_KIND_CUTOUT;
        alpha = (rs[24] & 0xFF) | (rs[25] == 7 ? 256u : 0u);
    }
    /* Blended surfaces lie just above the ground and are see-through at their edges: as occluders they
       put black holes along the roads. Checked after the cut-outs, which may blend too. */
    if (kind == RT_KIND_SCENE && rs[27]) kind = RT_KIND_RECV;
    if (vp[0] != 0 || vp[1] != 0 || vp[2] != (float)bb_w || vp[3] != (float)bb_h || vp[4] != 0 || vp[5] != 1) { g_rt_skip.viewport++; return; }
    uint32_t nelem = prim_vertices(pt, count); /* vertices / indices the draw consumes */
    uint32_t nv = indexed ? num_vertices : nelem;
    if (!count || !nv) return;
    if (count > RT_MAX_INDICES / 3 || nv > RT_MAX_VERTS - g_rt_nverts || count * 3 > RT_MAX_INDICES - g_rt_nidx || g_rt_ngeom >= RT_MAX_GEOMS) {
        g_rt_skip.limit++;
        return;
    }
    uint32_t isz = 0;
    if (indexed) {
        isz = ib->format == 102 ? 4 : 2;
        if (!ib->cpu || (uint64_t)(start + nelem) * isz > ib->size || ib->size > ib->cpu_cap) { g_rt_skip.bad++; return; }
    }
    rt_buffers();
    uint32_t *out = (uint32_t *)g_rt_idx_stage.map + g_rt_nidx, n = 0;
    for (uint32_t t = 0; t < count; t++) {
        uint32_t e[3];
        if (pt == 4) { e[0] = 3 * t; e[1] = 3 * t + 1; e[2] = 3 * t + 2; }
        else if (pt == 5) { e[0] = t + (t & 1); e[1] = t + 1 - (t & 1); e[2] = t + 2; } /* every other one is flipped */
        else { e[0] = 0; e[1] = t + 1; e[2] = t + 2; }
        uint32_t v[3];
        for (int k = 0; k < 3; k++) {
            if (!indexed) v[k] = e[k];
            else if (isz == 4) v[k] = ((const uint32_t *)ib->cpu)[start + e[k]] - min_index;
            else v[k] = (uint32_t)((const uint16_t *)ib->cpu)[start + e[k]] - min_index;
        }
        if (v[0] >= nv || v[1] >= nv || v[2] >= nv) continue; /* index outside the declared range */
        if (v[0] == v[1] || v[1] == v[2] || v[0] == v[2]) continue; /* degenerate (strip joints) */
        out[n] = v[0]; out[n + 1] = v[1]; out[n + 2] = v[2];
        n += 3;
        if (kind == RT_KIND_WALL && g_rt_nwall < RT_MAX_WALL) { /* remembered on the CPU: out[] is never read */
            for (int k = 0; k < 3; k++) g_rt_wall[g_rt_nwall][k] = g_rt_nverts + v[k];
            g_rt_nwall++;
        }
    }
    if (!n) return;
    int tex = 0;
    if (kind == RT_KIND_CUTOUT) {
        tex = rt_cut_texture(stage);
        if (tex < 0) { g_rt_skip.alpha++; return; }
        g_rt_skip.cut++;
        rt[3] = texcoord;
    }
    if (kind == RT_KIND_WALL) gcls = 0;
    g_rt_geoms[g_rt_ngeom++] = (rt_geom){g_rt_nverts, nv, g_rt_nidx, n, kind, (uint32_t)tex, alpha, gcls};
    rt[0] = (int32_t)g_rt_nverts;
    rt[1] = indexed ? (int32_t)((uint32_t)base + min_index) : (int32_t)start;
    rt[2] = (int32_t)nv;
    g_rt_nverts += nv;
    g_rt_nidx += n;
}

/* scene complete: upload the indices and make the vertex shaders' writes visible to compute and AS builds */
static void rt_capture_finish(void)
{
    if (!g_rt_ngeom) return;
    end_pass();
    VkBufferCopy c = {0, 0, (VkDeviceSize)g_rt_nidx * 4};
    vkCmdCopyBuffer(fcb, g_rt_idx_stage.buf, g_rt_idx.buf, 1, &c);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                           .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(fcb, &dep);
    g_rt_ready = 1;
}

static void rt_log_geometry(uint32_t frame)
{
    static uint32_t n;
    if (g_live && n++ % 600) return;
    uint32_t ng = 0, nv = 0, nt = 0, ct = 0; /* what goes into the TLAS */
    for (uint32_t i = 0; i < g_rt_ngeom; i++) {
        if (g_rt_geoms[i].kind == RT_KIND_SCENE) { ng++; nv += g_rt_geoms[i].nverts; nt += g_rt_geoms[i].nindices / 3; }
        if (g_rt_geoms[i].kind == RT_KIND_CUTOUT) ct += g_rt_geoms[i].nindices / 3;
    }
    fprintf(stderr, "rt: frame %u: geometry: %u draws, %u vertices, %u triangles; cut-outs: %d draws, %u triangles, %u textures; left out: "
                    "cut-outs %d, depth only (sky wall) %d, other viewport %d, limits %d, bad indices %d\n",
            frame, ng, nv, nt, g_rt_skip.cut, ct, g_cut_ntex, g_rt_skip.alpha, g_rt_skip.depth_only, g_rt_skip.viewport, g_rt_skip.limit,
            g_rt_skip.bad);
}

/* ---- HTA_VK_RTDEBUG=2 (replay): compute projects the captured vertices back onto the scene ---- */
static VkPipeline g_pts_pipe;
static VkPipelineLayout g_pts_layout;
static VkDescriptorSet g_pts_set;
static buffer_t g_pts_out, g_pts_color;
static uint32_t g_pts_depth_serial;
static VkImageView g_pts_depth_view;
static VkSampler g_pts_sampler;

static VkSampler rt_sampler(void)
{
    if (!g_pts_sampler) {
        VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        CHECK(vkCreateSampler(dev, &sci, NULL, &g_pts_sampler));
    }
    return g_pts_sampler;
}

/* depth-aspect view of the scene depth buffer for sampling in compute */
static VkImageView rt_depth_view(image_t *di)
{
    if (g_pts_depth_serial != di->serial) {
        if (g_pts_depth_view) dead_push(VK_NULL_HANDLE, g_pts_depth_view, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = di->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = di->fmt, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        CHECK(vkCreateImageView(dev, &vi, NULL, &g_pts_depth_view));
        g_pts_depth_serial = di->serial;
    }
    return g_pts_depth_view;
}
static uint32_t g_pts_w, g_pts_h;
static int g_pts_pending;

static void rt_points_init(void)
{
    if (g_pts_pipe) return;
    VkDescriptorSetLayoutBinding b[4];
    for (int i = 0; i < 4; i++)
        b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, i == 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                              1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = b};
    VkDescriptorSetLayout l;
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &l));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 28};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &l,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &g_pts_layout));
    VkShaderModule m = load_spv("rt_points.spv");
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = g_pts_layout};
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_pts_pipe));
    vkDestroyShaderModule(dev, m, NULL);
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}};
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &l};
    CHECK(vkAllocateDescriptorSets(dev, &ai, &g_pts_set));
}

static void rt_debug_points(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!di || !color.img || !g_rt_ready || di->w < bb_w || di->h < bb_h) return;
    rt_points_init();
    end_pass();
    VkDeviceSize n = ((VkDeviceSize)bb_w * bb_h + 8) * 4;
    if (g_pts_out.size < n) { /* replay only: nothing in flight uses them */
        free_buffer(&g_pts_out);
        free_buffer(&g_pts_color);
        g_pts_out = make_buffer(n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
        g_pts_color = make_buffer((VkDeviceSize)bb_w * bb_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
    }
    memset(g_pts_out.map, 0, n);
    VkImageView dview = rt_depth_view(di);
    /* the scene colour as it is now (no HUD yet), to draw the points over */
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy cc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {bb_w, bb_h, 1}};
    vkCmdCopyImageToBuffer(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_pts_color.buf, 1, &cc);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkDescriptorBufferInfo bi[3] = {{g_rt_pos.buf, 0, VK_WHOLE_SIZE}, {g_rt_idx.buf, 0, VK_WHOLE_SIZE}, {g_pts_out.buf, 0, n}};
    VkDescriptorImageInfo ii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w[4];
    for (int i = 0; i < 4; i++)
        w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_pts_set, .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                      .descriptorType = i == 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                      .pBufferInfo = i < 3 ? &bi[i] : NULL, .pImageInfo = i == 3 ? &ii : NULL};
    vkUpdateDescriptorSets(dev, 4, w, 0, NULL);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_pts_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_pts_layout, 0, 1, &g_pts_set, 0, NULL);
    for (uint32_t i = 0; i < g_rt_ngeom; i++) {
        const rt_geom *g = &g_rt_geoms[i];
        if (g->kind != RT_KIND_SCENE) continue;
        struct { uint32_t first_slot, first_idx, n_idx, w, h; float p22, p32; } pc = {g->first_slot, g->first_index, g->nindices, bb_w, bb_h,
                                                                                    g_cam_proj[10], g_cam_proj[14]};
        vkCmdPushConstants(fcb, g_pts_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        vkCmdDispatch(fcb, (g->nindices / 3 + 63) / 64, 1, 1); /* one invocation per triangle */
    }
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(fcb, &dep);
    g_pts_w = bb_w;
    g_pts_h = bb_h;
    g_pts_pending = 1;
}

/* rtpts_<frame>.ppm: the scene darkened, points of the captured triangles painted over it: green on the
   surface (should follow the visible geometry), faint red where only hidden points land, magenta in front
   of the depth buffer (wrong position, or a silhouette). */
static void rt_points_write(uint32_t frame)
{
    if (!g_pts_pending) return;
    g_pts_pending = 0;
    uint32_t w = g_pts_w, h = g_pts_h;
    const uint32_t *n = g_pts_out.map, *mark = n + 8;
    uint8_t *px = malloc((size_t)w * h * 4);
    const uint8_t *src = g_pts_color.map;
    for (size_t k = 0; k < (size_t)w * h * 4; k++) px[k] = src[k] / 2;
    static const uint8_t col[4][3] = {{0, 0, 0}, {40, 40, 200}, {255, 0, 255}, {0, 255, 0}}; /* BGR */
    for (size_t k = 0; k < (size_t)w * h; k++) {
        uint32_t m = mark[k];
        if (!m || m > 3) continue;
        if (m == 1)
            for (int c = 0; c < 3; c++) px[k * 4 + c] = (uint8_t)((px[k * 4 + c] * 3 + col[1][c]) / 4);
        else
            memcpy(px + k * 4, col[m], 3);
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/rtpts_%06u.ppm", g_outdir, frame);
    write_ppm(path, px, w, h);
    free(px);
    uint32_t on_screen = n[2] + n[3] + n[4];
    fprintf(stderr, "rt: frame %u: reprojected triangle points: %u behind the camera, %u off screen, %u on screen: %.1f%% on the surface, "
                    "%.1f%% hidden, %.2f%% in front of the depth -> %s\n",
            frame, n[0], n[1], on_screen, on_screen ? 100.0 * n[4] / on_screen : 0, on_screen ? 100.0 * n[2] / on_screen : 0,
            on_screen ? 100.0 * n[3] / on_screen : 0, path);
}

/* the RT mode asked for: the setting, overridden by HTA_VK_RT (tests) */
/* fog strength 0..1: the setting fog (0..10), overridden by HTA_VK_FOG (tests) */
static float fog_strength(void)
{
    static float env = -2;
    if (env == -2) env = getenv("HTA_VK_FOG") ? (float)atof(getenv("HTA_VK_FOG")) : -1;
    float s = env >= 0 ? env : (float)g_set.fog;
    return (s > 10 ? 10 : s) * 0.1f;
}

static int rt_mode(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_RT") ? atoi(getenv("HTA_VK_RT")) : -1;
    return env >= 0 ? env : g_set.rt;
}

static void rt_begin_frame(void)
{
    /* the mode is fixed for a whole frame: a menu change takes effect with the next one */
    int mode = rt_mode();
    static int warned;
    if (mode && !g_rt_supported && !warned) { fprintf(stderr, "rt: requested, but the device has no ray query - off\n"); warned = 1; }
    g_rt_on = g_rt_supported ? mode : 0;
    g_fog_on = fog_strength() > 0;
    g_rt_build = g_rt_supported && (g_rt_on || g_fog_on);
    g_rt_geo = g_rt_supported && (g_rt_on || g_fog_on || look_grass_level() || look_flora_level());
    g_grade_on = grade_style() != GRADE_OFF && grade_strength() > 0;
    g_scene_done = 0;
    g_rt_nsun = 0;
    g_rt_vp_draws = g_rt_vp_col = g_rt_vp_row = 0;
    g_rt_vp_err = 0;
    g_rt_vp_best = 1e30f;
    g_rt_ngeom = g_rt_nverts = g_rt_nidx = 0;
    memset(&g_rt_skip, 0, sizeof g_rt_skip);
    g_rt_ready = 0;
    g_rt_tlas_ready = 0;
    g_rt_nwall = 0;
    g_cut_ntex = 0;
    g_cut_written = 0;
    if (g_rt_geo) rt_buffers();
}

/* A depth-tested shader draw of the scene. Terrain and other world-space meshes have c0..c3 = View*P
   (world = identity): compare, and take the sun from light 0 of those draws. The game re-sets light 0
   per object with the direction in object space, so "the last SetLight" is not the sun. */
static void rt_observe_draw(void)
{
    float vp[16], ec = 0, er = 0, m = 1;
    mat4_mul(g_cam_view, g_cam_proj, vp);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float a = fabsf(vsc[c][r] - vp[r * 4 + c]), b = fabsf(vsc[r][c] - vp[r * 4 + c]);
            if (a > ec) ec = a;
            if (b > er) er = b;
            if (fabsf(vp[r * 4 + c]) > m) m = fabsf(vp[r * 4 + c]);
        }
    float d = ec < er ? ec : er;
    g_rt_vp_draws++;
    if (rs[28]) { /* fog: colour (D3DRS_FOGCOLOR), linear start / end (floats) */
        g_game_fog.valid = 1;
        g_game_fog.color[0] = ((rs[34] >> 16) & 0xFF) / 255.0f;
        g_game_fog.color[1] = ((rs[34] >> 8) & 0xFF) / 255.0f;
        g_game_fog.color[2] = (rs[34] & 0xFF) / 255.0f;
        memcpy(&g_game_fog.start, &rs[36], 4);
        memcpy(&g_game_fog.end, &rs[37], 4);
    }
    if (d / m < g_rt_vp_best) g_rt_vp_best = d / m;
    if (!(d / m < 1e-5f)) return;
    if (ec <= er) g_rt_vp_col++;
    else g_rt_vp_row++;
    if (d > g_rt_vp_err) g_rt_vp_err = d;
    const float *l = lights9[0].dir, *df = lights9[0].diffuse;
    float len = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
    if (!light_on[0] || lights9[0].type != 3 || !(df[0] + df[1] + df[2] > 0.01f) || !(fabsf(len - 1.0f) < 0.05f)) return;
    int k = 0;
    while (k < g_rt_nsun && fabsf(g_rt_sunv[k].dir[0] - l[0]) + fabsf(g_rt_sunv[k].dir[1] - l[1]) + fabsf(g_rt_sunv[k].dir[2] - l[2]) > 0.003f) k++;
    if (k == g_rt_nsun) {
        if (k == RT_SUNS) return;
        memcpy(g_rt_sunv[k].dir, l, sizeof g_rt_sunv[k].dir);
        memcpy(g_rt_sunv[k].color, df, sizeof g_rt_sunv[k].color);
        g_rt_sunv[k].votes = 0;
        g_rt_nsun++;
    }
    g_rt_sunv[k].votes++;
}

/* direction (world) -> view space: row vector times the rotation of View, normalized */
static void rt_dir_view(const float *w, float *v)
{
    for (int c = 0; c < 3; c++) v[c] = w[0] * g_cam_view[c] + w[1] * g_cam_view[4 + c] + w[2] * g_cam_view[8 + c];
    float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 0) for (int c = 0; c < 3; c++) v[c] /= len;
}

#define SUN_HOLD 8  /* frames */
#define SUN_FADE 60 /* frames from no sun to full sun */
static float g_day = -1; /* 0..1, -1 until the first sun */

/* How much of a daytime sun a light direction is: 1 by day, 0 at dusk and night. The game then puts its
   sun light on the horizon (r1m1 in the evening: world direction (-0.71, 0, -0.71)); sharp shadows and
   shafts from there stripe the whole scene. Fades between 17 and 3 degrees of elevation. */
static float rt_day_of(const float *s)
{
    float len = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    float t = len > 0 ? (-s[1] / len - 0.05f) / 0.25f : 0.0f;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return t * t * (3 - 2 * t);
}

static float rt_day(void) { return g_day < 0 ? 0.0f : g_day; }

/* this frame's sun: the direction with the most votes (a frame without any keeps the previous one);
   returns its index, -1 without votes, and the number of votes cast */
static int rt_pick_sun(int *total)
{
    int best = -1;
    *total = 0;
    for (int k = 0; k < g_rt_nsun; k++) {
        *total += g_rt_sunv[k].votes;
        if (best < 0 || g_rt_sunv[k].votes > g_rt_sunv[best].votes) best = k;
    }
    if (best >= 0) {
        /* A new direction has to win SUN_HOLD frames in a row: a single frame in which another light gets
           the most draws must not turn the shadows and shafts around and back. */
        static float seen[3];
        static int held;
        const float *d = g_rt_sunv[best].dir;
        float moved = fabsf(d[0] - g_rt_sun[0]) + fabsf(d[1] - g_rt_sun[1]) + fabsf(d[2] - g_rt_sun[2]);
        if (fabsf(d[0] - seen[0]) + fabsf(d[1] - seen[1]) + fabsf(d[2] - seen[2]) > 0.02f) held = 0;
        memcpy(seen, d, sizeof seen);
        held++;
        /* A small change (the sun moving with the time of day) is followed at once. A turn is made in the
           dark: the effects fade out with the old direction, then fade in with the new one. */
        int turn = g_rt_sun_valid && moved >= 0.02f && held >= SUN_HOLD;
        if (!g_rt_sun_valid || moved < 0.02f || (turn && !(g_day > 0))) {
            memcpy(g_rt_sun, d, sizeof g_rt_sun);
            memcpy(g_rt_sun_color, g_rt_sunv[best].color, sizeof g_rt_sun_color);
            g_rt_sun_valid = 1;
            turn = 0;
        }
        /* how much of a daytime sun this is, changing over about a second */
        float target = turn ? 0.0f : rt_day_of(g_rt_sun), step = 1.0f / SUN_FADE;
        g_day = g_day < 0 ? target : target > g_day + step ? g_day + step : target < g_day - step ? g_day - step : target;
    }
    return best;
}

static void rt_log(uint32_t frame)
{
    const float *P = g_cam_proj, *V = g_cam_view;
    int total;
    int best = rt_pick_sun(&total);
    static uint32_t n;
    if (g_live && n++ % 600) return;
    fprintf(stderr, "rt: frame %u: P00 %.6f P11 %.6f P20 %g P21 %g P22 %.8f P32 %.8f P23 %g (near %.3f, far %.0f)\n", frame, P[0], P[5], P[8], P[9],
            P[10], P[14], P[11], -P[14] / P[10], P[10] != 1 ? -P[14] / (P[10] - 1) : INFINITY);
    fprintf(stderr, "rt: frame %u: View [%.5f %.5f %.5f %g] [%.5f %.5f %.5f %g] [%.5f %.5f %.5f %g] [%.3f %.3f %.3f %g]\n", frame, V[0], V[1], V[2], V[3],
            V[4], V[5], V[6], V[7], V[8], V[9], V[10], V[11], V[12], V[13], V[14], V[15]);
    fprintf(stderr, "rt: frame %u: VP of world-space draws vs View*P: %d of %d shader draws match (%d columns, %d rows), max abs diff %g; best relative diff %g\n",
            frame, g_rt_vp_col + g_rt_vp_row, g_rt_vp_draws, g_rt_vp_col, g_rt_vp_row, g_rt_vp_err, g_rt_vp_draws ? g_rt_vp_best : 0.0f);
    if (g_rt_vp_draws && !(g_rt_vp_col + g_rt_vp_row))
        fprintf(stderr, "rt: frame %u: WARNING no draw matches View*P - View/Proj are not the shader camera\n", frame);
    if (!g_rt_sun_valid) { fprintf(stderr, "rt: frame %u: no sun seen yet\n", frame); return; }
    float v[3], up[3], wup[3] = {0, 1, 0};
    rt_dir_view(g_rt_sun, v);
    rt_dir_view(wup, up);
    fprintf(stderr, "rt: frame %u: sun world (%.4f %.4f %.4f) [%d of %d votes; lights9[0].dir now (%.4f %.4f %.4f)] -> view (%.4f %.4f %.4f), "
                    "toward the sun in view (%.4f %.4f %.4f), world up in view (%.4f %.4f %.4f)\n",
            frame, g_rt_sun[0], g_rt_sun[1], g_rt_sun[2], best >= 0 ? g_rt_sunv[best].votes : 0, total, lights9[0].dir[0], lights9[0].dir[1],
            lights9[0].dir[2], v[0], v[1], v[2], -v[0], -v[1], -v[2], up[0], up[1], up[2]);
}

/* HTA_VK_RTDEBUG=1: copy the scene depth now, rt_debug_write() turns it into view space after the submit */
static void rt_debug_depth(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!di) return;
    end_pass();
    VkDeviceSize n = (VkDeviceSize)di->w * di->h * 4;
    if (g_rtdbg.size < n) { /* replay only: every frame is submitted and waited for, so nothing uses it */
        free_buffer(&g_rtdbg);
        g_rtdbg = make_buffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
    }
    to_layout(fcb, di, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {di->w, di->h, 1}};
    vkCmdCopyImageToBuffer(fcb, di->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_rtdbg.buf, 1, &c);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(fcb, &dep);
    g_rtdbg_info.w = di->w;
    g_rtdbg_info.h = di->h;
    g_rtdbg_info.p00 = g_cam_proj[0];
    g_rtdbg_info.p11 = g_cam_proj[5];
    g_rtdbg_info.p22 = g_cam_proj[10];
    g_rtdbg_info.p32 = g_cam_proj[14];
    g_rtdbg_pending = 1;
}

/* rtdbg_<frame>.ppm: view-space z, log scale from near (black) to far (white), no geometry = dark blue.
   rtdbg_<frame>.pfm: the same z_view as floats (0 = no geometry), for numeric checks. */
static void rt_debug_write(uint32_t frame)
{
    if (!g_rtdbg_pending) return;
    g_rtdbg_pending = 0;
    uint32_t w = g_rtdbg_info.w, h = g_rtdbg_info.h;
    float p22 = g_rtdbg_info.p22, p32 = g_rtdbg_info.p32;
    float znear = -p32 / p22, zfar = p22 > 1 ? -p32 / (p22 - 1) : 1e5f;
    const float *depth = g_rtdbg.map;
    uint8_t *px = malloc((size_t)w * h * 4);
    float *z = malloc((size_t)w * h * 4);
    float zmin = 1e30f, zmax = 0;
    size_t geo = 0;
    for (size_t k = 0; k < (size_t)w * h; k++) {
        float d = depth[k];
        /* D3D left-handed perspective: z_ndc = P22 + P32 / z_view */
        float zv = d < 1.0f ? p32 / (d - p22) : 0;
        z[k] = zv;
        uint8_t *o = px + k * 4;
        o[3] = 255;
        if (zv <= 0) { o[0] = 96; o[1] = o[2] = 0; continue; }
        geo++;
        if (zv < zmin) zmin = zv;
        if (zv > zmax) zmax = zv;
        float t = logf(zv / znear) / logf(zfar / znear);
        o[0] = o[1] = o[2] = (uint8_t)(255.0f * (t < 0 ? 0 : t > 1 ? 1 : t));
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/rtdbg_%06u.ppm", g_outdir, frame);
    write_ppm(path, px, w, h);
    snprintf(path, sizeof path, "%s/rtdbg_%06u.pfm", g_outdir, frame);
    FILE *f = fopen(path, "wb");
    if (f) { /* PFM stores rows bottom-up, negative scale = little endian */
        fprintf(f, "Pf\n%u %u\n-1.0\n", w, h);
        for (uint32_t y = 0; y < h; y++) fwrite(z + (size_t)(h - 1 - y) * w, 4, w, f);
        fclose(f);
    }
    /* view position of the centre-bottom pixel: x = ndc_x z / P00, y = ndc_y z / P11. The host draws
       half a pixel right/down of D3D, so pixel (i, j) corresponds to the D3D screen position (i, j). */
    uint32_t cx = w / 2, cy = h * 3 / 4;
    float cz = z[(size_t)cy * w + cx];
    float vx = (2.0f * cx / w - 1.0f) * cz / g_rtdbg_info.p00, vy = (1.0f - 2.0f * cy / h) * cz / g_rtdbg_info.p11;
    fprintf(stderr, "rt: frame %u: depth -> view space: %.1f%% geometry, z_view %.2f .. %.1f; pixel (%u,%u) at view (%.2f %.2f %.2f) -> %s\n", frame,
            100.0 * geo / ((double)w * h), geo ? zmin : 0, zmax, cx, cy, vx, vy, cz, path);
    free(px);
    free(z);
}

/* ---- acceleration structures (stage 3): view space of this frame, rebuilt every frame ----
   rt_xform.comp turns the captured positions into view space; one BLAS with one geometry per draw and a
   TLAS with an identity instance. Buffers grow geometrically and are only replaced between frames' work
   (one frame in flight: the previous one has completed when a new one is recorded). */
#define RT_MASK_SCENE 0x01
#define RT_MASK_CUTOUT 0x02 /* only built for HTA_VK_RTDEBUG=3, to classify pixels */
typedef struct {
    buffer_t buf;
    VkAccelerationStructureKHR as;
    VkDeviceAddress addr;
} rt_as;
static rt_as g_blas[RT_BLAS], g_tlas; /* scene, cut-outs, receivers */
static buffer_t g_rt_view, g_rt_scratch, g_rt_instances;
static buffer_t g_rt_wallbuf; /* the wall triangles' slots for the shaders */
static buffer_t g_cut_info;    /* per geometry of the cut-out BLAS: first_slot, first_index, texture, alpha test */
static VkDescriptorSetLayout g_cut_dsl; /* set 1 of the ray query passes */
static VkDescriptorSet g_cut_set;
static buffer_t g_rt_stats;    /* shadow pass: pixels whose ray hit the candidate limit */
static uint32_t g_rt_max_geoms, g_rt_max_prims; /* device limits */
static uint32_t g_rt_as_geoms, g_rt_as_tris, g_rt_as_dropped;
static PFN_vkCreateAccelerationStructureKHR pfn_as_create;
static PFN_vkGetAccelerationStructureBuildSizesKHR pfn_as_sizes;
static PFN_vkCmdBuildAccelerationStructuresKHR pfn_as_build;
static PFN_vkGetAccelerationStructureDeviceAddressKHR pfn_as_address;
static VkPipeline g_xform_pipe;
static VkPipelineLayout g_xform_layout;
static VkDescriptorSet g_xform_set;
/* GPU timing of the RT work: 0 start, 1 xform done, 2 BLAS done, 3 TLAS done, 4/5 around the visibility
   test, 6/7 around the shadow pass */
static VkQueryPool g_rt_queries;
static uint32_t g_rt_qmask; /* slots written in the command buffer being recorded / last submitted */
static float g_ts_period;

static VkDeviceAddress rt_address(VkBuffer b)
{
    VkBufferDeviceAddressInfo i = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b};
    return vkGetBufferDeviceAddress(dev, &i);
}

static void rt_timestamp(uint32_t slot)
{
    if (!g_rt_queries || slot >= 14) return;
    vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_rt_queries, slot);
    g_rt_qmask |= 1u << slot;
}

/* a compute pipeline with one set of `n` bindings of the given types */
static void rt_compute(const char *spv, const VkDescriptorType *types, uint32_t n, uint32_t push, VkPipeline *pipe, VkPipelineLayout *layout,
                       VkDescriptorSet *set, VkDescriptorSetLayout set1)
{
    VkDescriptorSetLayoutBinding b[8];
    VkDescriptorPoolSize ps[8];
    for (uint32_t i = 0; i < n; i++) {
        b[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT};
        ps[i] = (VkDescriptorPoolSize){types[i], 1};
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = b};
    VkDescriptorSetLayout l;
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &l));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkDescriptorSetLayout sets[2] = {l, set1};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = set1 ? 2 : 1, .pSetLayouts = sets,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, layout));
    VkShaderModule m = load_spv(spv);
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = *layout};
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, pipe));
    vkDestroyShaderModule(dev, m, NULL);
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = n, .pPoolSizes = ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &l};
    CHECK(vkAllocateDescriptorSets(dev, &ai, set));
}

static void rt_as_init(void)
{
    if (g_xform_pipe) return;
    pfn_as_create = (PFN_vkCreateAccelerationStructureKHR)vkGetDeviceProcAddr(dev, "vkCreateAccelerationStructureKHR");
    pfn_as_destroy = (PFN_vkDestroyAccelerationStructureKHR)vkGetDeviceProcAddr(dev, "vkDestroyAccelerationStructureKHR");
    pfn_as_sizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)vkGetDeviceProcAddr(dev, "vkGetAccelerationStructureBuildSizesKHR");
    pfn_as_build = (PFN_vkCmdBuildAccelerationStructuresKHR)vkGetDeviceProcAddr(dev, "vkCmdBuildAccelerationStructuresKHR");
    pfn_as_address = (PFN_vkGetAccelerationStructureDeviceAddressKHR)vkGetDeviceProcAddr(dev, "vkGetAccelerationStructureDeviceAddressKHR");
    if (!pfn_as_create || !pfn_as_destroy || !pfn_as_sizes || !pfn_as_build || !pfn_as_address) die("rt: acceleration structure functions missing");
    VkDescriptorType t[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    rt_compute("rt_xform.spv", t, 2, 20, &g_xform_pipe, &g_xform_layout, &g_xform_set, VK_NULL_HANDLE);
    g_rt_view = make_buffer((VkDeviceSize)RT_MAX_VERTS * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                                                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, 0);
    g_rt_instances = make_buffer(RT_BLAS * sizeof(VkAccelerationStructureInstanceKHR),
                                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, 1);
    g_rt_wallbuf = make_buffer(RT_MAX_WALL * 3 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
    g_cut_info = make_buffer((VkDeviceSize)RT_MAX_GEOMS * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
    g_rt_stats = make_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
    VkDescriptorSetLayoutBinding cb[4] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RT_MAX_TEXTURES, VK_SHADER_STAGE_COMPUTE_BIT},
                                          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                          {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                          {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo cl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = cb};
    CHECK(vkCreateDescriptorSetLayout(dev, &cl, NULL, &g_cut_dsl));
    VkDescriptorPoolSize cps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RT_MAX_TEXTURES}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}};
    VkDescriptorPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = cps};
    VkDescriptorPool cpool_rt;
    CHECK(vkCreateDescriptorPool(dev, &cpi, NULL, &cpool_rt));
    VkDescriptorSetAllocateInfo cai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = cpool_rt, .descriptorSetCount = 1, .pSetLayouts = &g_cut_dsl};
    CHECK(vkAllocateDescriptorSets(dev, &cai, &g_cut_set));
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(phys, &p);
    uint32_t nq = 16;
    VkQueueFamilyProperties qf[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    if (qfam < nq && qf[qfam].timestampValidBits) {
        VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 14};
        CHECK(vkCreateQueryPool(dev, &qi, NULL, &g_rt_queries));
        g_ts_period = p.limits.timestampPeriod;
    }
}

/* make room in an acceleration structure for `size` bytes (grows geometrically, never shrinks) */
static void rt_as_reserve(rt_as *a, VkAccelerationStructureTypeKHR type, VkDeviceSize size)
{
    if (a->as && a->buf.size >= size) return;
    VkDeviceSize cap = a->buf.size * 2 > size + size / 2 ? a->buf.size * 2 : size + size / 2;
    cap = (cap + 65535) & ~(VkDeviceSize)65535;
    buffer_retire(&a->buf, a->as);
    a->as = VK_NULL_HANDLE;
    a->buf = make_buffer(cap, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, 0);
    VkAccelerationStructureCreateInfoKHR ci = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .buffer = a->buf.buf, .size = cap, .type = type};
    CHECK(pfn_as_create(dev, &ci, NULL, &a->as));
    VkAccelerationStructureDeviceAddressInfoKHR ai = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, .accelerationStructure = a->as};
    a->addr = pfn_as_address(dev, &ai);
    fprintf(stderr, "rt: %s buffer %.1f MB\n", type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR ? "TLAS" : "BLAS", cap / 1048576.0);
}

static VkDeviceAddress rt_scratch(VkDeviceSize size)
{
    uint32_t al = g_rt_scratch_align ? g_rt_scratch_align : 1;
    if (g_rt_scratch.size < size + al) {
        VkDeviceSize cap = g_rt_scratch.size * 2 > (size + al) + (size + al) / 2 ? g_rt_scratch.size * 2 : (size + al) + (size + al) / 2;
        cap = (cap + 65535) & ~(VkDeviceSize)65535;
        buffer_retire(&g_rt_scratch, VK_NULL_HANDLE);
        g_rt_scratch = make_buffer(cap, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, 0);
        fprintf(stderr, "rt: scratch buffer %.1f MB\n", cap / 1048576.0);
    }
    return (rt_address(g_rt_scratch.buf) + al - 1) / al * al;
}

static void rt_barrier(VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da)
{
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa, .dstStageMask = ds, .dstAccessMask = da};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(fcb, &dep);
}

/* set 1 of a ray query pass: this frame's cut-out textures (every other element white: all descriptors
   must be valid) and the buffers the alpha test reads. Written once per frame: a set must not change
   after a pass of the same command buffer has bound it. */
static void rt_bind_cutouts(VkPipelineLayout layout)
{
    if (g_cut_written) {
        vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1, 1, &g_cut_set, 0, NULL);
        return;
    }
    g_cut_written = 1;
    static VkDescriptorImageInfo ii[RT_MAX_TEXTURES];
    for (uint32_t i = 0; i < RT_MAX_TEXTURES; i++)
        ii[i] = i < g_cut_ntex ? (VkDescriptorImageInfo){g_cut_samp[i], g_cut_view[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}
                               : (VkDescriptorImageInfo){rt_sampler(), g_white.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo bi[3] = {{g_cut_info.buf, 0, VK_WHOLE_SIZE}, {g_rt_uv.buf, 0, VK_WHOLE_SIZE}, {g_rt_idx.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[4] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_cut_set, .dstBinding = 0, .descriptorCount = RT_MAX_TEXTURES,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = ii}};
    for (int i = 0; i < 3; i++)
        w[1 + i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_cut_set, .dstBinding = (uint32_t)(1 + i), .descriptorCount = 1,
                                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[i]};
    vkUpdateDescriptorSets(dev, 4, w, 0, NULL);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1, 1, &g_cut_set, 0, NULL);
}

/* what the build of one BLAS needs: geometries of one kind, within the device limits */
static VkAccelerationStructureGeometryKHR g_as_geo[RT_BLAS][RT_MAX_GEOMS];
static VkAccelerationStructureBuildRangeInfoKHR g_as_range[RT_BLAS][RT_MAX_GEOMS];
static uint32_t g_as_prims[RT_BLAS][RT_MAX_GEOMS];

static uint32_t rt_collect(int b, int kind, uint32_t *tris)
{
    VkDeviceAddress va = rt_address(g_rt_view.buf), ia = rt_address(g_rt_idx.buf);
    uint32_t n = 0, total = 0;
    for (uint32_t i = 0; i < g_rt_ngeom; i++) {
        const rt_geom *g = &g_rt_geoms[i];
        if ((int)g->kind != kind) continue;
        uint32_t t = g->nindices / 3;
        if (n >= g_rt_max_geoms || t > g_rt_max_prims - total) { g_rt_as_dropped++; continue; }
        g_as_geo[b][n] = (VkAccelerationStructureGeometryKHR){
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
            /* cut-outs: the shaders multiply the light each card lets through, so each at most once */
            .flags = kind == RT_KIND_CUTOUT ? VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR : VK_GEOMETRY_OPAQUE_BIT_KHR,
            .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR, .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
                                   .vertexData.deviceAddress = va + (VkDeviceSize)g->first_slot * 16, .vertexStride = 16, .maxVertex = g->nverts - 1,
                                   .indexType = VK_INDEX_TYPE_UINT32, .indexData.deviceAddress = ia + (VkDeviceSize)g->first_index * 4}};
        g_as_range[b][n] = (VkAccelerationStructureBuildRangeInfoKHR){.primitiveCount = t};
        g_as_prims[b][n] = t;
        if (kind == RT_KIND_CUTOUT) { /* indexed by the geometry index in the shader */
            uint32_t *ci = (uint32_t *)g_cut_info.map + 4 * n;
            ci[0] = g->first_slot; ci[1] = g->first_index; ci[2] = g->tex; ci[3] = g->alpha;
        }
        total += t;
        n++;
    }
    *tris = total;
    return n;
}

/* transform the captured vertices and build BLAS + TLAS; sets g_rt_tlas_ready */
static void rt_build(void)
{
    if (!g_rt_ready || !g_rt_nverts || g_cam_proj[0] == 0 || g_cam_proj[5] == 0) return;
    rt_as_init();
    end_pass();
    g_rt_as_dropped = 0;
    uint32_t tris[RT_BLAS] = {0}, ngeo[RT_BLAS];
    static const int kinds[RT_BLAS] = {RT_KIND_SCENE, RT_KIND_CUTOUT, RT_KIND_RECV};
    static const uint32_t masks[RT_BLAS] = {0x01, 0x02, 0x04}; /* MASK_* in rt_common.glsl */
    for (int b = 0; b < RT_BLAS; b++) ngeo[b] = rt_collect(b, kinds[b], &tris[b]);
    g_rt_as_geoms = ngeo[0];
    g_rt_as_tris = tris[0];
    if (!ngeo[0]) return;
    if (g_rt_queries) vkCmdResetQueryPool(fcb, g_rt_queries, 0, 14);
    g_rt_qmask = 0;
    rt_timestamp(0);
    /* clip -> view */
    VkDescriptorBufferInfo bi[2] = {{g_rt_pos.buf, 0, VK_WHOLE_SIZE}, {g_rt_view.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2];
    for (int i = 0; i < 2; i++)
        w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_xform_set, .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[i]};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    struct { uint32_t count; float p00, p11, p20, p21; } pc = {g_rt_nverts, g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9]};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_xform_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_xform_layout, 0, 1, &g_xform_set, 0, NULL);
    vkCmdPushConstants(fcb, g_xform_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (g_rt_nverts + 127) / 128, 1, 1); /* at most 32768 groups */
    rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
               VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    rt_timestamp(1);
    ckpt(fcb, CK_AS_BUILD, g_rt_as_tris);
    /* BLAS(es) and TLAS: sizes first, so every buffer is in place before anything is recorded */
    VkAccelerationStructureBuildGeometryInfoKHR info[RT_BLAS + 1]; /* the last one: the TLAS */
    VkAccelerationStructureBuildSizesInfoKHR size[RT_BLAS + 1];
    VkDeviceSize scratch = 0;
    for (int b = 0; b < RT_BLAS; b++) {
        if (!ngeo[b]) continue;
        info[b] = (VkAccelerationStructureBuildGeometryInfoKHR){
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
            .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .geometryCount = ngeo[b], .pGeometries = g_as_geo[b]};
        size[b] = (VkAccelerationStructureBuildSizesInfoKHR){VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        pfn_as_sizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info[b], g_as_prims[b], &size[b]);
        rt_as_reserve(&g_blas[b], VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, size[b].accelerationStructureSize);
        if (size[b].buildScratchSize > scratch) scratch = size[b].buildScratchSize;
    }
    VkAccelerationStructureGeometryKHR tg = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, .data.deviceAddress = rt_address(g_rt_instances.buf)}};
    info[RT_BLAS] = (VkAccelerationStructureBuildGeometryInfoKHR){
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1, .pGeometries = &tg};
    uint32_t ninst = 0;
    for (int b = 0; b < RT_BLAS; b++) ninst += ngeo[b] != 0;
    size[RT_BLAS] = (VkAccelerationStructureBuildSizesInfoKHR){VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    pfn_as_sizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info[RT_BLAS], &ninst, &size[RT_BLAS]);
    rt_as_reserve(&g_tlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, size[RT_BLAS].accelerationStructureSize);
    if (size[RT_BLAS].buildScratchSize > scratch) scratch = size[RT_BLAS].buildScratchSize;
    VkDeviceAddress sa = rt_scratch(scratch);
    VkAccelerationStructureInstanceKHR *in = g_rt_instances.map; /* written by the host before the submit */
    for (int b = 0, k = 0; b < RT_BLAS; b++) {
        if (!ngeo[b]) continue;
        in[k++] = (VkAccelerationStructureInstanceKHR){.transform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}},
                                                       .mask = masks[b],
                                                       .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
                                                       .accelerationStructureReference = g_blas[b].addr};
        info[b].dstAccelerationStructure = g_blas[b].as;
        info[b].scratchData.deviceAddress = sa;
        const VkAccelerationStructureBuildRangeInfoKHR *pr = g_as_range[b];
        ckpt(fcb, CK_AS_BUILD, (uint32_t)b);
        pfn_as_build(fcb, 1, &info[b], &pr);
        /* the scratch buffer is shared by the builds, and the TLAS reads the BLASes */
        rt_barrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                   VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                   VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    }
    rt_timestamp(2);
    ckpt(fcb, CK_TLAS_BUILD, ninst);
    info[RT_BLAS].dstAccelerationStructure = g_tlas.as;
    info[RT_BLAS].scratchData.deviceAddress = sa;
    VkAccelerationStructureBuildRangeInfoKHR tr = {.primitiveCount = ninst};
    const VkAccelerationStructureBuildRangeInfoKHR *ptr = &tr;
    pfn_as_build(fcb, 1, &info[RT_BLAS], &ptr);
    rt_barrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    rt_timestamp(3);
    g_rt_tlas_ready = 1;
}

/* ---- HTA_VK_RTDEBUG=3 (replay): primary rays against the TLAS vs the depth buffer ---- */
static VkPipeline g_vis_pipe;
static VkPipelineLayout g_vis_layout;
static VkDescriptorSet g_vis_set;
static buffer_t g_vis_out, g_vis_color;
static uint32_t g_vis_w, g_vis_h;
static int g_vis_pending;

static void rt_debug_vis(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!g_rt_tlas_ready || !di || !color.img || di->w < bb_w || di->h < bb_h) return;
    if (!g_vis_pipe) {
        VkDescriptorType t[5] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        rt_compute("rt_vis.spv", t, 5, 36, &g_vis_pipe, &g_vis_layout, &g_vis_set, g_cut_dsl);
    }
    end_pass();
    VkDeviceSize n = ((VkDeviceSize)bb_w * bb_h + 8) * 4;
    if (g_vis_out.size < n) { /* replay only: nothing in flight uses them */
        free_buffer(&g_vis_out);
        free_buffer(&g_vis_color);
        g_vis_out = make_buffer(n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
        g_vis_color = make_buffer((VkDeviceSize)bb_w * bb_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
    }
    memset(g_vis_out.map, 0, 32);
    memcpy(g_rt_wallbuf.map, g_rt_wall, (size_t)g_rt_nwall * 12);
    VkImageView dview = rt_depth_view(di);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy cc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {bb_w, bb_h, 1}};
    vkCmdCopyImageToBuffer(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_vis_color.buf, 1, &cc);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkWriteDescriptorSetAccelerationStructureKHR wa = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                       .accelerationStructureCount = 1, .pAccelerationStructures = &g_tlas.as};
    VkDescriptorImageInfo ii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo bi[3] = {{g_rt_view.buf, 0, VK_WHOLE_SIZE}, {g_rt_wallbuf.buf, 0, VK_WHOLE_SIZE}, {g_vis_out.buf, 0, n}};
    VkWriteDescriptorSet w[5] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = g_vis_set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_vis_set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii}};
    for (int i = 0; i < 3; i++)
        w[2 + i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_vis_set, .dstBinding = (uint32_t)(2 + i), .descriptorCount = 1,
                                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[i]};
    vkUpdateDescriptorSets(dev, 5, w, 0, NULL);
    struct { uint32_t w, h; float p00, p11, p20, p21, p22, p32; uint32_t nwall; } pc = {
        bb_w, bb_h, g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14], g_rt_nwall};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_vis_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_vis_layout, 0, 1, &g_vis_set, 0, NULL);
    rt_bind_cutouts(g_vis_layout);
    vkCmdPushConstants(fcb, g_vis_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    rt_timestamp(4);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    rt_timestamp(5);
    rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    g_vis_w = bb_w;
    g_vis_h = bb_h;
    g_vis_pending = 1;
}

/* rtvis_<frame>.ppm: the scene, tinted by the verdict of every pixel's ray: green = same distance as the
   depth buffer, magenta = ray hits nearer, red = ray misses it or hits farther, yellow = same distance on
   an alpha-tested cut-out, blue = the depth-only wall, grey = no depth */
static void rt_vis_write(uint32_t frame)
{
    if (!g_vis_pending) return;
    g_vis_pending = 0;
    uint32_t w = g_vis_w, h = g_vis_h;
    const uint32_t *n = g_vis_out.map, *code = n + 8;
    static const uint8_t tint[7][3] = {{0, 255, 0}, {255, 0, 255}, {0, 0, 255}, {0, 255, 255}, {255, 96, 0}, {255, 160, 64}, {128, 128, 128}}; /* BGR */
    static const uint8_t strength[7] = {64, 220, 220, 140, 110, 110, 128};
    const uint8_t *src = g_vis_color.map;
    uint8_t *px = malloc((size_t)w * h * 4);
    for (size_t k = 0; k < (size_t)w * h; k++) {
        uint32_t c = code[k] < 7 ? code[k] : 6;
        for (int i = 0; i < 3; i++) px[k * 4 + i] = (uint8_t)((src[k * 4 + i] * (255 - strength[c]) + tint[c][i] * strength[c]) / 255);
        px[k * 4 + 3] = 255;
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/rtvis_%06u.ppm", g_outdir, frame);
    write_ppm(path, px, w, h);
    free(px);
    double geo = (double)n[0] + n[1] + n[2] + n[3];
    fprintf(stderr, "rt: frame %u: visibility: %.3f%% of geometry pixels agree (opaque %u, cut-out %u, ray nearer %u, missing %u); "
                    "depth wall %u (%u with geometry behind), no depth %u; candidate limit hit in %u pixels -> %s\n",
            frame, geo ? 100.0 * ((double)n[0] + n[3]) / geo : 0, n[0], n[3], n[1], n[2], n[4] + n[5], n[5], n[6], n[7], path);
}

/* Timestamps of the last submitted RT work (call after its fence). Returns the written slots, 0 when
   there is nothing or (without `wait`) a result is not ready: the CPU never stalls in live mode. */
static uint32_t rt_read_times(uint64_t t[14], VkQueryResultFlags wait)
{
    uint32_t mask = g_rt_qmask;
    g_rt_qmask = 0;
    if (!g_rt_queries || (mask & 15) != 15) return 0;
    for (uint32_t i = 0; i < 14; i++) /* only written slots: waiting for the others would never end */
        if ((mask & (1u << i)) &&
            vkGetQueryPoolResults(dev, g_rt_queries, i, 1, 8, &t[i], 8, VK_QUERY_RESULT_64_BIT | wait) != VK_SUCCESS)
            return 0;
    return mask;
}

/* live statistics: GPU milliseconds of AS build + shadows, summed over the frames that ran RT
   (g_rt_ms, g_rt_frames) */

static void rt_live_timing(void)
{
    uint64_t t[14] = {0};
    uint32_t mask = rt_read_times(t, 0);
    if (!mask) return;
    double ticks = (double)(t[3] - t[0]) + ((mask & 0xC0) == 0xC0 ? (double)(t[7] - t[6]) : 0.0) +
                   ((mask & 0x300) == 0x300 ? (double)(t[9] - t[8]) : 0.0) + ((mask & 0xC00) == 0xC00 ? (double)(t[11] - t[10]) : 0.0);
    g_rt_ms += ticks * g_ts_period * 1e-6;
    g_rt_frames++;
}

static void rt_timing(uint32_t frame) /* replay: one line per frame */
{
    uint64_t t[14] = {0};
    uint32_t mask = rt_read_times(t, VK_QUERY_RESULT_WAIT_BIT);
    if (!mask) return;
    double ms = g_ts_period * 1e-6;
    char vis[256] = "";
    if ((mask & 0x30) == 0x30) snprintf(vis, sizeof vis, ", visibility test %.3f ms", (t[5] - t[4]) * ms);
    if ((mask & 0xC0) == 0xC0)
        snprintf(vis + strlen(vis), sizeof vis - strlen(vis), ", shadows %.3f ms (candidate limit hit in %u pixels)", (t[7] - t[6]) * ms,
                 *(const uint32_t *)g_rt_stats.map);
    if ((mask & 0x300) == 0x300) snprintf(vis + strlen(vis), sizeof vis - strlen(vis), ", ambient occlusion %.3f ms", (t[9] - t[8]) * ms);
    if ((mask & 0xC00) == 0xC00) snprintf(vis + strlen(vis), sizeof vis - strlen(vis), ", fog %.3f ms", (t[11] - t[10]) * ms);
    if ((mask & 0x3000) == 0x3000) snprintf(vis + strlen(vis), sizeof vis - strlen(vis), ", grading %.3f ms", (t[13] - t[12]) * ms);
    fprintf(stderr, "rt: frame %u: AS %u geometries, %u triangles, %u over the device limits; GPU xform %.3f ms, BLAS %.3f ms, TLAS %.3f ms%s\n",
            frame, g_rt_as_geoms, g_rt_as_tris, g_rt_as_dropped, (t[1] - t[0]) * ms, (t[2] - t[1]) * ms, (t[3] - t[2]) * ms, vis);
}

/* ---- sun shadows (stage 4): darken, in the render-resolution colour buffer and before DLSS, the pixels
   whose ray toward the sun hits the scene. ---- */
static VkPipeline g_shadow_pipe;
static VkPipelineLayout g_shadow_layout;
static VkDescriptorSet g_shadow_set;
static image_t g_shadow_img; /* bit copy of the BGRA colour buffer that compute can write (BGRA has no GLSL format) */
static buffer_t g_shadow_mask, g_shadow_nomask;
static uint32_t g_mask_w, g_mask_h;
static int g_mask_pending;

/* shadow strength 0..1: the menu setting (rt_shadow, 0..10), overridden by HTA_VK_RT_SHADOW (tests) */
static float rt_shadow_strength(void)
{
    static float env = -2;
    if (env == -2) env = getenv("HTA_VK_RT_SHADOW") ? (float)atof(getenv("HTA_VK_RT_SHADOW")) : -1;
    float s = env >= 0 ? env : (float)g_set.rt_shadow;
    return (s > 10 ? 10 : s) * 0.1f;
}

/* strength of the shadows of cut-outs (leaves) relative to the others: 0.4, HTA_VK_RT_FOLIAGE=0..10
   (tests). The game's terrain already has baked shadows under trees. */
static float rt_foliage_strength(void)
{
    static float s = -1;
    if (s < 0) {
        s = getenv("HTA_VK_RT_FOLIAGE") ? (float)atof(getenv("HTA_VK_RT_FOLIAGE")) : 4.0f;
        s = (s < 0 ? 0 : s > 10 ? 10 : s) * 0.1f;
    }
    return s;
}

/* ambient occlusion strength 0..1: the setting rt_ao (0..10), overridden by HTA_VK_RT_AO (tests) */
static float rt_ao_strength(void)
{
    static float env = -2;
    if (env == -2) env = getenv("HTA_VK_RT_AO") ? (float)atof(getenv("HTA_VK_RT_AO")) : -1;
    float s = env >= 0 ? env : (float)g_set.rt_ao;
    return (s > 10 ? 10 : s) * 0.1f;
}

/* g_shadow_img: bit copy of the colour buffer that compute can write, at its size */
static void rt_shadow_image(void)
{
    if (g_shadow_img.img && g_shadow_img.w == bb_w && g_shadow_img.h == bb_h) return;
    VkComponentMapping id = SWZ_ID;
    image_retire(&g_shadow_img);
    g_shadow_img = make_image(VK_FORMAT_R8G8B8A8_UNORM, bb_w, bb_h, 1, 0,
                              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT, id);
}

static void rt_shadows(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    float strength = rt_shadow_strength() * rt_day();
    if (!g_rt_tlas_ready || !g_rt_sun_valid || !(strength > 0) || !di || !color.img || di->w < bb_w || di->h < bb_h) return;
    float sun[3];
    rt_dir_view(g_rt_sun, sun); /* the direction the light travels, in this frame's view space */
    if (!g_shadow_pipe) {
        VkDescriptorType t[7] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        rt_compute("rt_shadow.spv", t, 7, 96, &g_shadow_pipe, &g_shadow_layout, &g_shadow_set, g_cut_dsl);
        g_shadow_nomask = make_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
    }
    end_pass();
    rt_shadow_image();
    int dump = rt_debug() == 4 && !g_live;
    VkDeviceSize msize = (VkDeviceSize)bb_w * bb_h * 4;
    if (dump && g_shadow_mask.size < msize) { /* replay only: nothing in flight uses it */
        free_buffer(&g_shadow_mask);
        g_shadow_mask = make_buffer(msize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
    }
    memcpy(g_rt_wallbuf.map, g_rt_wall, (size_t)g_rt_nwall * 12);
    VkImageView dview = rt_depth_view(di);
    rt_timestamp(6);
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {bb_w, bb_h, 1}};
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkWriteDescriptorSetAccelerationStructureKHR wa = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                       .accelerationStructureCount = 1, .pAccelerationStructures = &g_tlas.as};
    VkDescriptorImageInfo dii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo cii = {VK_NULL_HANDLE, g_shadow_img.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi[3] = {{g_rt_view.buf, 0, VK_WHOLE_SIZE}, {g_rt_wallbuf.buf, 0, VK_WHOLE_SIZE},
                                    {dump ? g_shadow_mask.buf : g_shadow_nomask.buf, 0, VK_WHOLE_SIZE}};
    VkDescriptorBufferInfo stbi = {g_rt_stats.buf, 0, VK_WHOLE_SIZE};
    memset(g_rt_stats.map, 0, 16); /* the previous frame has completed */
    VkWriteDescriptorSet w6 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_shadow_set, .dstBinding = 6, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &stbi};
    vkUpdateDescriptorSets(dev, 1, &w6, 0, NULL);
    VkWriteDescriptorSet w[6] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = g_shadow_set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_shadow_set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_shadow_set, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0]},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_shadow_set, .dstBinding = 3, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_shadow_set, .dstBinding = 4, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &cii},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_shadow_set, .dstBinding = 5, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2]}};
    vkUpdateDescriptorSets(dev, 6, w, 0, NULL);
    struct { float sun[4]; float p00, p11, p20, p21, p22, p32, jx, jy; uint32_t w, h, nwall, flags; float foliage, pad[3], up[4]; } pc = {
        {-sun[0], -sun[1], -sun[2], strength}, g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14],
        g_dlss_on ? g_jx : 0.0f, g_dlss_on ? g_jy : 0.0f, bb_w, bb_h, g_rt_nwall, dump ? 1u : 0u, rt_foliage_strength()};
    static const float world_up[3] = {0, 1, 0};
    rt_dir_view(world_up, pc.up);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_shadow_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_shadow_layout, 0, 1, &g_shadow_set, 0, NULL);
    rt_bind_cutouts(g_shadow_layout);
    vkCmdPushConstants(fcb, g_shadow_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    rt_timestamp(7);
    if (dump) {
        rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        g_mask_w = bb_w;
        g_mask_h = bb_h;
        g_mask_pending = 1;
    }
}

/* rtmask_<frame>.ppm (HTA_VK_RTDEBUG=4): white lit, black in shadow, grey turned away from the sun,
   blue sky wall, dark blue no geometry, yellow ray hit but not darkened (surface not in the TLAS),
   green shadow of cut-outs (the darker, the stronger) */
static void rt_mask_write(uint32_t frame)
{
    if (!g_mask_pending) return;
    g_mask_pending = 0;
    uint32_t w = g_mask_w, h = g_mask_h;
    const uint32_t *code = g_shadow_mask.map;
    static const uint8_t col[6][3] = {{255, 255, 255}, {0, 0, 0}, {128, 128, 128}, {255, 160, 64}, {96, 0, 0}, {0, 220, 255}}; /* BGR */
    uint8_t *px = malloc((size_t)w * h * 4);
    size_t n[7] = {0};
    double foliage = 0;
    for (size_t k = 0; k < (size_t)w * h; k++) {
        uint32_t c = code[k] & 255;
        if (c == 6) { /* amount relative to a full shadow in bits 8..15 */
            uint32_t a = (code[k] >> 8) & 255;
            n[6]++;
            foliage += a / 255.0;
            px[k * 4] = (uint8_t)(255 - a); px[k * 4 + 1] = (uint8_t)(255 - a / 2); px[k * 4 + 2] = (uint8_t)(255 - a);
        } else {
            if (c > 5) c = 4;
            n[c]++;
            memcpy(px + k * 4, col[c], 3);
        }
        px[k * 4 + 3] = 255;
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/rtmask_%06u.ppm", g_outdir, frame);
    write_ppm(path, px, w, h);
    free(px);
    double all = (double)w * h;
    fprintf(stderr, "rt: frame %u: shadows: lit %.1f%%, in shadow %.1f%%, foliage shadow %.1f%% (mean amount %.2f of a full one), turned away %.1f%%, "
                    "sky wall %.1f%%, no geometry %.1f%%, not captured %.1f%% -> %s\n",
            frame, 100 * n[0] / all, 100 * n[1] / all, 100 * n[6] / all, n[6] ? foliage / n[6] : 0.0, 100 * n[2] / all, 100 * n[3] / all,
            100 * n[4] / all, 100 * n[5] / all, path);
}

/* ---- ambient occlusion (stage 7, rt mode 2): one ray per pixel, accumulated over frames along the motion
   vectors, lightly blurred, then multiplied into the render-resolution colour. ---- */
#define RT_AO_RADIUS 2.0f  /* ray length in game units; the truck is 2.2 wide, so about metres */
#define RT_AO_FRAMES 24.0f /* history length */
static VkPipeline g_ao_pipe[3]; /* rays, accumulate, blur + apply */
static VkPipelineLayout g_ao_layout[3];
static VkDescriptorSet g_ao_set[3];
static image_t g_ao_raw, g_ao_gbuf, g_ao_hist[2];
static uint32_t g_ao_seq;  /* frame that wrote the history (0: none) */
static int g_ao_cur;
static buffer_t g_ao_dump, g_ao_nodump;
static uint32_t g_ao_w, g_ao_h;
static int g_ao_pending;

static void rt_ao_compute_barrier(void)
{
    rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
}

static void rt_ao_write_set(VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkImageView view, VkBuffer buf)
{
    VkDescriptorImageInfo ii = {type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? rt_sampler() : VK_NULL_HANDLE, view,
                                VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi = {buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binding, .descriptorCount = 1,
                              .descriptorType = type, .pImageInfo = buf ? NULL : &ii, .pBufferInfo = buf ? &bi : NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
}

static void rt_ao(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    float strength = rt_ao_strength();
    if (!g_rt_tlas_ready || !g_mv_ready || !(strength > 0) || !di || !color.img || di->w < bb_w || di->h < bb_h) return;
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SI = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                           TX = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    if (!g_ao_pipe[0]) {
        VkDescriptorType t0[6] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, TX, SB, SB, SI, SI};
        VkDescriptorType t1[5] = {SI, SI, TX, TX, SI};
        VkDescriptorType t2[5] = {SI, SI, SI, TX, SB};
        rt_compute("rt_ao.spv", t0, 6, 56, &g_ao_pipe[0], &g_ao_layout[0], &g_ao_set[0], g_cut_dsl);
        rt_compute("rt_ao_accum.spv", t1, 5, 16, &g_ao_pipe[1], &g_ao_layout[1], &g_ao_set[1], VK_NULL_HANDLE);
        rt_compute("rt_ao_apply.spv", t2, 5, 16, &g_ao_pipe[2], &g_ao_layout[2], &g_ao_set[2], VK_NULL_HANDLE);
        g_ao_nodump = make_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
    }
    end_pass();
    if (!g_ao_raw.img || g_ao_raw.w != bb_w || g_ao_raw.h != bb_h) {
        VkComponentMapping id = SWZ_ID;
        image_t *all[4] = {&g_ao_raw, &g_ao_gbuf, &g_ao_hist[0], &g_ao_hist[1]};
        for (int i = 0; i < 4; i++) {
            image_retire(all[i]); /* may still be used by commands recorded earlier */
            *all[i] = make_image(VK_FORMAT_R16G16B16A16_SFLOAT, bb_w, bb_h, 1, 0, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT, id);
        }
        g_ao_seq = 0;
    }
    rt_shadow_image(); /* the writable bit copy of the colour buffer, shared with the shadow pass */
    int dump = rt_debug() == 5 && !g_live;
    VkDeviceSize dsize = (VkDeviceSize)bb_w * bb_h * 16;
    if (dump && g_ao_dump.size < dsize) { /* replay only: nothing in flight uses it */
        free_buffer(&g_ao_dump);
        g_ao_dump = make_buffer(dsize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
    }
    int reset = !g_ao_seq || g_ao_seq + 1 != g_frame_seq; /* no history of the previous frame */
    g_ao_seq = g_frame_seq;
    g_ao_cur ^= 1;
    image_t *hist_out = &g_ao_hist[g_ao_cur], *hist_in = &g_ao_hist[g_ao_cur ^ 1];
    memcpy(g_rt_wallbuf.map, g_rt_wall, (size_t)g_rt_nwall * 12);
    VkImageView dview = rt_depth_view(di);
    rt_timestamp(8);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(fcb, &g_mv, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &g_ao_raw, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, &g_ao_gbuf, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, hist_out, VK_IMAGE_LAYOUT_GENERAL);
    to_layout(fcb, hist_in, VK_IMAGE_LAYOUT_GENERAL);
    /* the previous frame's writes of the history, and this frame's camera motion vectors */
    rt_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    /* pass 1: rays */
    VkWriteDescriptorSetAccelerationStructureKHR wa = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                       .accelerationStructureCount = 1, .pAccelerationStructures = &g_tlas.as};
    VkWriteDescriptorSet w0 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = g_ao_set[0], .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
    vkUpdateDescriptorSets(dev, 1, &w0, 0, NULL);
    VkDescriptorImageInfo dii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w1 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_ao_set[0], .dstBinding = 1, .descriptorCount = 1,
                               .descriptorType = TX, .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &w1, 0, NULL);
    rt_ao_write_set(g_ao_set[0], 2, SB, VK_NULL_HANDLE, g_rt_view.buf);
    rt_ao_write_set(g_ao_set[0], 3, SB, VK_NULL_HANDLE, g_rt_wallbuf.buf);
    rt_ao_write_set(g_ao_set[0], 4, SI, g_ao_raw.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[0], 5, SI, g_ao_gbuf.view, VK_NULL_HANDLE);
    struct { float p00, p11, p20, p21, p22, p32, jx, jy; uint32_t w, h, nwall, frame; float radius, foliage; } pc = {
        g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14],
        g_dlss_on ? g_jx : 0.0f, g_dlss_on ? g_jy : 0.0f, bb_w, bb_h, g_rt_nwall, g_frame_seq, RT_AO_RADIUS, rt_foliage_strength()};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ao_pipe[0]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ao_layout[0], 0, 1, &g_ao_set[0], 0, NULL);
    rt_bind_cutouts(g_ao_layout[0]);
    vkCmdPushConstants(fcb, g_ao_layout[0], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    rt_ao_compute_barrier();
    /* pass 2: accumulate */
    rt_ao_write_set(g_ao_set[1], 0, SI, g_ao_raw.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[1], 1, SI, g_ao_gbuf.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[1], 2, TX, g_mv.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[1], 3, TX, hist_in->view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[1], 4, SI, hist_out->view, VK_NULL_HANDLE);
    struct { uint32_t w, h, reset; float max_frames; } ac = {bb_w, bb_h, (uint32_t)reset, RT_AO_FRAMES};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ao_pipe[1]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ao_layout[1], 0, 1, &g_ao_set[1], 0, NULL);
    vkCmdPushConstants(fcb, g_ao_layout[1], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ac, &ac);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    /* pass 3: blur and darken the colour (through the bit copy) */
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {bb_w, bb_h, 1}};
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_GENERAL);
    rt_ao_compute_barrier();
    rt_ao_write_set(g_ao_set[2], 0, SI, hist_out->view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[2], 1, SI, g_ao_gbuf.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[2], 2, SI, g_shadow_img.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[2], 3, TX, g_mv.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_ao_set[2], 4, SB, VK_NULL_HANDLE, dump ? g_ao_dump.buf : g_ao_nodump.buf);
    struct { uint32_t w, h, flags; float strength; } fc = {bb_w, bb_h, dump ? 1u : 0u, strength};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ao_pipe[2]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ao_layout[2], 0, 1, &g_ao_set[2], 0, NULL);
    vkCmdPushConstants(fcb, g_ao_layout[2], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof fc, &fc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    rt_timestamp(9);
    if (dump) {
        rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        g_ao_w = bb_w;
        g_ao_h = bb_h;
        g_ao_pending = 1;
    }
}

/* HTA_VK_RTDEBUG=5: rtao_<frame>.ppm = the blurred occlusion (white open, dark occluded; without the
   strength), rtao_<frame>.pfm = (visibility, motion x, motion y) for temporal checks */
static void rt_ao_write(uint32_t frame)
{
    if (!g_ao_pending) return;
    g_ao_pending = 0;
    uint32_t w = g_ao_w, h = g_ao_h;
    const float *v = g_ao_dump.map;
    uint8_t *px = malloc((size_t)w * h * 4);
    float *row = malloc((size_t)w * 12);
    double sum = 0;
    size_t geo = 0;
    char path[1024];
    snprintf(path, sizeof path, "%s/rtao_%06u.pfm", g_outdir, frame);
    FILE *f = fopen(path, "wb");
    if (f) fprintf(f, "PF\n%u %u\n-1.0\n", w, h);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const float *a = v + 4 * ((size_t)(h - 1 - y) * w + x); /* PFM rows are bottom-up */
            row[3 * x] = a[3] > 0 ? a[0] : -1.0f;
            row[3 * x + 1] = a[1];
            row[3 * x + 2] = a[2];
            const float *t = v + 4 * ((size_t)y * w + x);
            uint8_t g = (uint8_t)(255.0f * (t[0] < 0 ? 0 : t[0] > 1 ? 1 : t[0]));
            uint8_t *o = px + ((size_t)y * w + x) * 4;
            o[0] = o[1] = o[2] = g;
            o[3] = 255;
            if (t[3] > 0) { sum += t[0]; geo++; }
        }
        if (f) fwrite(row, 12, w, f);
    }
    if (f) fclose(f);
    snprintf(path, sizeof path, "%s/rtao_%06u.ppm", g_outdir, frame);
    write_ppm(path, px, w, h);
    free(px);
    free(row);
    fprintf(stderr, "rt: frame %u: ambient occlusion: mean visibility %.3f over geometry -> %s\n", frame, geo ? sum / geo : 0, path);
}

/* ================= volumetric fog and sun shafts (docs/FX_PLAN.md FX1) =================
   After shadows and AO, before DLSS, on the render-resolution colour: a half-resolution march through a
   height fog with one sun ray per step, accumulated along the motion vectors, upsampled by depth. Without
   ray query the same fog without shafts. The game's own distance fog (from 256 units) stays; ours works
   up to where it starts. */
static VkPipeline g_fog_pipe[3];
static VkPipelineLayout g_fog_layout[3];
static VkDescriptorSet g_fog_set[3];
static image_t g_fog_scat, g_fog_aux, g_fog_hist[2], g_fog_haux[2];
static buffer_t g_fx_nobuf; /* stands in for the wall and view buffers without ray tracing */
static uint32_t g_fog_seq;
static int g_fog_cur;
static buffer_t g_fog_stats; /* {mean sunlit share, haze brightness, sums} - see fx_fog_apply.comp */
static float g_fog_mean = 1.0f, g_fog_haze = 0.8f;

static buffer_t g_look_ubo;
static void fx_fog(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    float strength = fog_strength();
    int rt = g_rt_supported;
    if (!(strength > 0) || !g_mv_ready || !g_rt_sun_valid || !di || !color.img || di->w < bb_w || di->h < bb_h) return;
    if (rt && !g_rt_tlas_ready) return;
    if (!look_update()) return;
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SI = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                           TX = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    if (!g_fog_pipe[0]) {
        VkDescriptorType t0[7] = {TX, SB, SB, SI, SI, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
        if (!rt) t0[5] = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        VkDescriptorType t1[7] = {SI, SI, TX, TX, TX, SI, SI};
        VkDescriptorType t2[7] = {TX, SB, SB, SI, SI, SI, SB};
        rt_compute(rt ? "fx_fog.spv" : "fx_fog_nort.spv", t0, rt ? 7 : 6, 128, &g_fog_pipe[0], &g_fog_layout[0], &g_fog_set[0],
                   rt ? g_cut_dsl : VK_NULL_HANDLE);
        rt_compute("fx_fog_accum.spv", t1, 7, 16, &g_fog_pipe[1], &g_fog_layout[1], &g_fog_set[1], VK_NULL_HANDLE);
        rt_compute("fx_fog_apply.spv", t2, 7, 128, &g_fog_pipe[2], &g_fog_layout[2], &g_fog_set[2], VK_NULL_HANDLE);
        g_fog_stats = make_buffer(32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1);
        if (!rt) g_fx_nobuf = make_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
    }
    end_pass();
    uint32_t hw = (bb_w + 1) / 2, hh = (bb_h + 1) / 2;
    if (!g_fog_scat.img || g_fog_scat.w != hw || g_fog_scat.h != hh) {
        VkComponentMapping id = SWZ_ID;
        image_t *all[6] = {&g_fog_scat, &g_fog_aux, &g_fog_hist[0], &g_fog_hist[1], &g_fog_haux[0], &g_fog_haux[1]};
        for (int i = 0; i < 6; i++) {
            image_retire(all[i]);
            *all[i] = make_image(VK_FORMAT_R16G16B16A16_SFLOAT, hw, hh, 1, 0, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT, id);
        }
        g_fog_seq = 0;
    }
    rt_shadow_image();
    int reset = !g_fog_seq || g_fog_seq + 1 != g_frame_seq;
    g_fog_seq = g_frame_seq;
    g_fog_cur ^= 1;
    image_t *ho = &g_fog_hist[g_fog_cur], *hi = &g_fog_hist[g_fog_cur ^ 1], *ao = &g_fog_haux[g_fog_cur], *ai = &g_fog_haux[g_fog_cur ^ 1];
    { /* the previous frame (completed) measured how much of the shaft air was sunlit */
        uint32_t *st = g_fog_stats.map;
        float k = reset ? 1.0f : 0.1f; /* smooth over about ten frames */
        if (st[3]) g_fog_mean += k * ((float)st[2] / (float)st[3] - g_fog_mean);
        else if (reset) g_fog_mean = 1.0f;
        if (st[5] > 64) { /* a little brighter than what it covers: a pale haze, not a bright one */
            float h = 1.08f * (float)st[4] / (float)st[5];
            h = h < 0.25f ? 0.25f : h > 1.0f ? 1.0f : h;
            g_fog_haze += k * (h - g_fog_haze);
        } else if (reset)
            g_fog_haze = 0.8f;
        struct { float mean, haze; uint32_t sums[6]; } init = {g_fog_mean, g_fog_haze, {0}};
        memcpy(st, &init, sizeof init);
    }

    /* parameters. s = 1 at strength 4 (the default) */
    float s = strength / 0.4f;
    float up[3], sun[3], wup[3] = {0, 1, 0};
    rt_dir_view(wup, up);
    rt_dir_view(g_rt_sun, sun);
    /* tuned on the recordings (docs/FX_PLAN.md): base and ground density per unit, scale height of the
       ground layer and its floor below the camera, ambient and sun light of the haze (x the game's fog and
       sun colours), phase anisotropy, sky glow. The sun shafts' own constants are in fx_fog.glsl. */
    const float fp[8] = {0.0006f, 0.0040f, 5.0f, 6.0f, 0.45f, 0.60f, 0.55f, 0.12f};
    float fogc[3] = {0.76f, 0.75f, 0.65f}; /* the game's usual fog colour */
    float range = 200.0f;
    if (g_game_fog.valid) {
        memcpy(fogc, g_game_fog.color, sizeof fogc);
        if (g_game_fog.start >= 32.0f && g_game_fog.start <= 600.0f) range = g_game_fog.start;
    }
    /* shafts also fade in after a break (load, menu, scene change): the statistics they are measured
       against have to settle first, and nothing may appear from one frame to the next */
    static float ramp;
    ramp = reset ? 0.0f : ramp + 1.0f / SUN_FADE > 1.0f ? 1.0f : ramp + 1.0f / SUN_FADE;
    const float day = rt_day();
    struct { float p00, p11, p20, p21, p22, p32, jx, jy; uint32_t w, h, nwall, frame; float sun[4], up[4], ambient[4], suncol[4];
             float range, g, glow, shafts; } pc = {
        g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14],
        g_dlss_on ? g_jx : 0.0f, g_dlss_on ? g_jy : 0.0f, bb_w, bb_h, rt ? g_rt_nwall : 0, g_frame_seq,
        {-sun[0], -sun[1], -sun[2], fp[3]}, {up[0], up[1], up[2], fp[2]},
        {fogc[0] * fp[4], fogc[1] * fp[4], fogc[2] * fp[4], fp[0] * s},
        {g_rt_sun_color[0] * fp[5] * day, g_rt_sun_color[1] * fp[5] * day, g_rt_sun_color[2] * fp[5] * day, fp[1] * s},
        range, fp[6], fp[7] * s * day, s * day * ramp}; /* at dusk: haze only, no sun light, glow or shafts */

    if (rt) memcpy(g_rt_wallbuf.map, g_rt_wall, (size_t)g_rt_nwall * 12);
    VkBuffer viewb = rt ? g_rt_view.buf : g_fx_nobuf.buf, wallb = rt ? g_rt_wallbuf.buf : g_fx_nobuf.buf;
    VkImageView dview = rt_depth_view(di);
    rt_timestamp(10);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(fcb, &g_mv, VK_IMAGE_LAYOUT_GENERAL);
    image_t *gen[6] = {&g_fog_scat, &g_fog_aux, ho, hi, ao, ai};
    for (int i = 0; i < 6; i++) to_layout(fcb, gen[i], VK_IMAGE_LAYOUT_GENERAL);
    rt_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    VkDescriptorImageInfo dii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wd = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fog_set[0], .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = TX, .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &wd, 0, NULL);
    rt_ao_write_set(g_fog_set[0], 1, SB, VK_NULL_HANDLE, viewb);
    rt_ao_write_set(g_fog_set[0], 2, SB, VK_NULL_HANDLE, wallb);
    rt_ao_write_set(g_fog_set[0], 3, SI, g_fog_scat.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[0], 4, SI, g_fog_aux.view, VK_NULL_HANDLE);
    {   /* the look parameters (headlights in the air); zero lamps when the effect is off */
        VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
        VkWriteDescriptorSet wu = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_fog_set[0], .dstBinding = rt ? 6u : 5u, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &lbi};
        vkUpdateDescriptorSets(dev, 1, &wu, 0, NULL);
    }
    if (rt) {
        VkWriteDescriptorSetAccelerationStructureKHR wa = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                           .accelerationStructureCount = 1, .pAccelerationStructures = &g_tlas.as};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = g_fog_set[0], .dstBinding = 5, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fog_pipe[0]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fog_layout[0], 0, 1, &g_fog_set[0], 0, NULL);
    if (rt) rt_bind_cutouts(g_fog_layout[0]);
    vkCmdPushConstants(fcb, g_fog_layout[0], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (hw + 7) / 8, (hh + 7) / 8, 1);
    rt_ao_compute_barrier();
    rt_ao_write_set(g_fog_set[1], 0, SI, g_fog_scat.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[1], 1, SI, g_fog_aux.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[1], 2, TX, g_mv.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[1], 3, TX, hi->view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[1], 4, TX, ai->view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[1], 5, SI, ho->view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[1], 6, SI, ao->view, VK_NULL_HANDLE);
    struct { uint32_t w, h, reset; float max_frames; } ac = {hw, hh, (uint32_t)reset, 16.0f};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fog_pipe[1]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fog_layout[1], 0, 1, &g_fog_set[1], 0, NULL);
    vkCmdPushConstants(fcb, g_fog_layout[1], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ac, &ac);
    vkCmdDispatch(fcb, (hw + 7) / 8, (hh + 7) / 8, 1);
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {bb_w, bb_h, 1}};
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_GENERAL);
    rt_ao_compute_barrier();
    wd.dstSet = g_fog_set[2];
    vkUpdateDescriptorSets(dev, 1, &wd, 0, NULL);
    rt_ao_write_set(g_fog_set[2], 1, SB, VK_NULL_HANDLE, viewb);
    rt_ao_write_set(g_fog_set[2], 2, SB, VK_NULL_HANDLE, wallb);
    rt_ao_write_set(g_fog_set[2], 3, SI, ho->view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[2], 4, SI, ao->view, VK_NULL_HANDLE); /* accumulated depth and shafts */
    rt_ao_write_set(g_fog_set[2], 5, SI, g_shadow_img.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_fog_set[2], 6, SB, VK_NULL_HANDLE, g_fog_stats.buf);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fog_pipe[2]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_fog_layout[2], 0, 1, &g_fog_set[2], 0, NULL);
    vkCmdPushConstants(fcb, g_fog_layout[2], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    rt_timestamp(11);
}

/* ================= colour grading (docs/FX_PLAN.md FX2) =================
   A 32^3 table in display (sRGB) values made on the CPU and applied to the finished 3D scene
   (fx_grade.comp), before DLSS and the HUD. The strength mixes the table with the identity. */
#define LUT_N 32
static VkPipeline g_grade_pipe;
static VkPipelineLayout g_grade_layout;
static VkDescriptorSet g_grade_set;
static VkSampler g_grade_sampler;
static image_t g_grade_lut;
static buffer_t g_grade_stage;
static int g_lut_style = -1;
static float g_lut_str = -1;
static float *g_cube; /* the user's .cube table, r fastest */
static int g_cube_n;
static float g_cube_min[3], g_cube_max[3];

static int grade_load_cube(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    int n = 0, got = 0, bad = 0;
    float *t = NULL, lo[3] = {0, 0, 0}, hi[3] = {1, 1, 1};
    while (!bad && fgets(line, sizeof line, f)) {
        float r, g, b;
        char *s = line + strspn(line, " \t");
        if (!*s || *s == '#' || *s == '\r' || *s == '\n' || !strncmp(s, "TITLE", 5)) continue;
        if (sscanf(s, "LUT_3D_SIZE %d", &n) == 1) {
            if (n < 2 || n > 65 || t) bad = 1;
            else t = malloc((size_t)n * n * n * 3 * sizeof *t);
        } else if (sscanf(s, "DOMAIN_MIN %f %f %f", &lo[0], &lo[1], &lo[2]) == 3) continue;
        else if (sscanf(s, "DOMAIN_MAX %f %f %f", &hi[0], &hi[1], &hi[2]) == 3) continue;
        else if (sscanf(s, "%f %f %f", &r, &g, &b) == 3) {
            if (!t || got >= n * n * n || !isfinite(r) || !isfinite(g) || !isfinite(b)) bad = 1;
            else { t[got * 3] = r; t[got * 3 + 1] = g; t[got * 3 + 2] = b; got++; }
        } else bad = 1;
    }
    fclose(f);
    if (bad || !t || got != n * n * n || !(hi[0] > lo[0]) || !(hi[1] > lo[1]) || !(hi[2] > lo[2])) {
        fprintf(stderr, "grade: %s is not a usable 3D .cube table - ignored\n", path);
        free(t);
        return 0;
    }
    g_cube = t;
    g_cube_n = n;
    memcpy(g_cube_min, lo, sizeof lo);
    memcpy(g_cube_max, hi, sizeof hi);
    fprintf(stderr, "grade: loaded %s (%d^3)\n", path, n);
    return 1;
}

/* the style "wlasny": game/mods/<mod>/lut.cube of the first mod that has one (the load order of the
   mod loader: mods/modlist.txt, else by name), else out/lut.cube. Looked up once. */
static int grade_file_available(void)
{
    static int found = -1;
    if (found >= 0) return found;
    found = 0;
    char path[1400], dir[1100];
    snprintf(dir, sizeof dir, "%s/game/mods", g_root);
    snprintf(path, sizeof path, "%s/modlist.txt", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        char line[256];
        while (!found && fgets(line, sizeof line, f)) {
            char *s = line + strspn(line, " \t");
            s[strcspn(s, "\r\n")] = 0;
            if (!*s || *s == '#' || *s == '-') continue;
            snprintf(path, sizeof path, "%s/%s/lut.cube", dir, s);
            found = grade_load_cube(path);
        }
        fclose(f);
    } else {
        struct dirent **names;
        int n = scandir(dir, &names, NULL, alphasort);
        for (int i = 0; i < n; i++) {
            if (!found && names[i]->d_name[0] != '.') {
                snprintf(path, sizeof path, "%s/%s/lut.cube", dir, names[i]->d_name);
                found = grade_load_cube(path);
            }
            free(names[i]);
        }
        if (n >= 0) free(names);
    }
    if (!found) {
        snprintf(path, sizeof path, "%s/out/lut.cube", g_root);
        found = grade_load_cube(path);
    }
    return found;
}

/* the style of this frame: the setting grade, overridden by HTA_VK_GRADE (number or name; tests) */
static int grade_style(void)
{
    static int env = -2;
    if (env == -2) {
        static const char *const names[GRADE_COUNT] = {"oryginal", "naturalny", "cieply", "chlodny", "wlasny"};
        const char *e = getenv("HTA_VK_GRADE");
        env = -1;
        if (e) {
            env = atoi(e);
            for (int i = 0; i < GRADE_COUNT; i++)
                if (!strcmp(e, names[i])) env = i;
        }
    }
    int s = env >= 0 ? env : g_set.grade;
    if (s <= GRADE_OFF || s >= GRADE_COUNT) return GRADE_OFF;
    return s == GRADE_FILE && !grade_file_available() ? GRADE_OFF : s;
}

static float grade_strength(void)
{
    static float env = -2;
    if (env == -2) env = getenv("HTA_VK_GRADE_STR") ? (float)atof(getenv("HTA_VK_GRADE_STR")) : -1;
    float s = env >= 0 ? env : (float)g_set.grade_str;
    return (s > 10 ? 10 : s) * 0.1f;
}

static float to_linear(float v) { return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f); }
static float to_srgb(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f; }
static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

/* The built-in styles at full strength (10). All work in linear light:
   contrast: an S curve through `pivot` that keeps black and white (nothing clips);
   vibrance: more saturation where there is little; saturation: of everything;
   warmth / green: white balance, brightness kept; lift: raises the shadows. */
typedef struct { float contrast, pivot, vibrance, saturation, warmth, green, lift; } grade_t;
static const grade_t k_grades[GRADE_FILE] = {
    [GRADE_NATURAL] = {1.34f, 0.22f, 0.48f, 1.05f, 0.012f, 0.0f, 0.000f},
    [GRADE_WARM] = {1.24f, 0.22f, 0.20f, 1.04f, 0.140f, -0.020f, 0.004f},
    [GRADE_COOL] = {1.34f, 0.23f, 0.00f, 0.76f, -0.110f, 0.0f, 0.000f},
};

static void grade_apply(const grade_t *g, const float in[3], float out[3])
{
    const float W[3] = {0.2126f, 0.7152f, 0.0722f};
    float c[3] = {to_linear(in[0]), to_linear(in[1]), to_linear(in[2])};
    float wb[3] = {1 + g->warmth, 1 + g->green, 1 - g->warmth};
    float norm = W[0] * wb[0] + W[1] * wb[1] + W[2] * wb[2];
    for (int i = 0; i < 3; i++) c[i] *= wb[i] / norm;
    float y = W[0] * c[0] + W[1] * c[1] + W[2] * c[2];
    if (y > 1e-6f && y < 1) { /* contrast on the luminance, the colour keeps its ratios */
        float a = powf(y, g->contrast), k = powf(g->pivot / (1 - g->pivot), g->contrast - 1);
        float t = a / (a + k * powf(1 - y, g->contrast));
        t += g->lift * powf(1 - t, 4);
        for (int i = 0; i < 3; i++) c[i] *= t / y;
        y = t;
    } else if (y <= 1e-6f) {
        y = g->lift;
        for (int i = 0; i < 3; i++) c[i] = y;
    }
    float mx = fmaxf(c[0], fmaxf(c[1], c[2])), mn = fminf(c[0], fminf(c[1], c[2]));
    float sat = mx > 1e-6f ? (mx - mn) / mx : 0;
    float s = g->saturation * (1 + g->vibrance * (1 - sat) * (1 - sat));
    for (int i = 0; i < 3; i++) c[i] = y + (c[i] - y) * s;
    mx = fmaxf(c[0], fmaxf(c[1], c[2]));
    if (mx > 1 && mx > y) { /* a channel left the range: desaturate rather than clip */
        float k = (1 - y) / (mx - y);
        if (k < 0) k = 0;
        for (int i = 0; i < 3; i++) c[i] = y + (c[i] - y) * k;
    }
    for (int i = 0; i < 3; i++) out[i] = to_srgb(clamp01(c[i]));
}

static void grade_cube(const float in[3], float out[3])
{
    float p[3], f[3];
    int i0[3], i1[3], n = g_cube_n;
    for (int i = 0; i < 3; i++) {
        p[i] = clamp01((in[i] - g_cube_min[i]) / (g_cube_max[i] - g_cube_min[i])) * (n - 1);
        i0[i] = (int)p[i];
        i1[i] = i0[i] + 1 < n ? i0[i] + 1 : i0[i];
        f[i] = p[i] - i0[i];
    }
    out[0] = out[1] = out[2] = 0;
    for (int k = 0; k < 8; k++) {
        float w = (k & 1 ? f[0] : 1 - f[0]) * (k & 2 ? f[1] : 1 - f[1]) * (k & 4 ? f[2] : 1 - f[2]);
        const float *t = g_cube + 3 * ((k & 1 ? i1[0] : i0[0]) + n * ((k & 2 ? i1[1] : i0[1]) + n * (size_t)(k & 4 ? i1[2] : i0[2])));
        for (int i = 0; i < 3; i++) out[i] += w * clamp01(t[i]);
    }
}

/* fills the staging buffer: A2B10G10R10 texels, red fastest */
static void grade_lut(int style, float strength, uint32_t *texel)
{
    for (int b = 0; b < LUT_N; b++)
        for (int g = 0; g < LUT_N; g++)
            for (int r = 0; r < LUT_N; r++) {
                const float in[3] = {r / (LUT_N - 1.0f), g / (LUT_N - 1.0f), b / (LUT_N - 1.0f)};
                float out[3];
                if (style == GRADE_FILE) grade_cube(in, out);
                else grade_apply(&k_grades[style], in, out);
                uint32_t v = 3u << 30;
                for (int i = 0; i < 3; i++) v |= (uint32_t)(clamp01(in[i] + (out[i] - in[i]) * strength) * 1023.0f + 0.5f) << (10 * i);
                *texel++ = v;
            }
}

static void grade_make_lut_image(void)
{
    image_t im = {0};
    im.fmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    im.w = im.h = LUT_N;
    im.levels = im.layers = 1;
    im.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D, .format = im.fmt, .extent = {LUT_N, LUT_N, LUT_N},
                            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    CHECK(vkCreateImage(dev, &ci, NULL, &im.img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, im.img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                               .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHECK(vkAllocateMemory(dev, &ai, NULL, &im.mem));
    CHECK(vkBindImageMemory(dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im.img, .viewType = VK_IMAGE_VIEW_TYPE_3D, .format = im.fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CHECK(vkCreateImageView(dev, &vi, NULL, &im.view));
    g_grade_lut = im;
}

static void fx_grade(void)
{
    int style = grade_style();
    float strength = grade_strength();
    /* The styles are made for daylight: their contrast curve darkens an evening scene well beyond a few
       percent, so they fade to 30 % with the sun (in steps: each strength is a new table). No sun seen
       yet (menus): as by day. */
    if (g_day >= 0) strength *= roundf((0.3f + 0.7f * g_day) * 20.0f) / 20.0f;
    if (style == GRADE_OFF || !(strength > 0) || !color.img) return;
    if (!g_grade_pipe) {
        VkDescriptorType t[2] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
        rt_compute("fx_grade.spv", t, 2, 8, &g_grade_pipe, &g_grade_layout, &g_grade_set, VK_NULL_HANDLE);
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        CHECK(vkCreateSampler(dev, &si, NULL, &g_grade_sampler));
        g_grade_stage = make_buffer((VkDeviceSize)LUT_N * LUT_N * LUT_N * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
    }
    end_pass();
    if (style != g_lut_style || strength != g_lut_str) { /* new table: a new image, the old one is retired */
        g_lut_style = style;
        g_lut_str = strength;
        grade_lut(style, strength, g_grade_stage.map); /* the previous frame has completed */
        image_retire(&g_grade_lut);
        grade_make_lut_image();
        to_layout(fcb, &g_grade_lut, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {LUT_N, LUT_N, LUT_N}};
        vkCmdCopyBufferToImage(fcb, g_grade_stage.buf, g_grade_lut.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
        to_layout(fcb, &g_grade_lut, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    rt_shadow_image();
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {bb_w, bb_h, 1}};
    int timed = g_rt_tlas_ready; /* the queries are reset with the acceleration structure build */
    if (timed) rt_timestamp(12);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_GENERAL);
    rt_ao_compute_barrier();
    VkDescriptorImageInfo li = {g_grade_sampler, g_grade_lut.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ii = {VK_NULL_HANDLE, g_shadow_img.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_grade_set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &li},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_grade_set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    const uint32_t pc[2] = {bb_w, bb_h};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_grade_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_grade_layout, 0, 1, &g_grade_set, 0, NULL);
    vkCmdPushConstants(fcb, g_grade_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    if (timed) rt_timestamp(13);
}

static buffer_t g_look_ubo;
static float g_look_head_on;
static look_params g_look;
/* L3: the sky, one compute pass over the sky pixels of the colour buffer (fx_sky.comp), before the fog */
static VkPipeline g_sky_pipe[2]; /* [1] with the captured wall (finds the game's sky wall exactly) */
static VkPipelineLayout g_sky_layout[2];
static VkDescriptorSet g_sky_set[2];
static void fx_sky(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!look_sky_level() || !color.img || !di || di->w < bb_w || di->h < bb_h || !(g_day >= 0) || !look_update()) return;
    int rt = g_rt_supported && g_rt_tlas_ready && g_rt_nwall > 0;
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SI = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, TX = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                           UB = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    if (!g_sky_pipe[rt]) {
        VkDescriptorType t0[3] = {TX, SI, UB};
        VkDescriptorType t1[5] = {TX, SB, SB, SI, UB};
        if (rt) rt_compute("fx_sky.spv", t1, 5, 48, &g_sky_pipe[1], &g_sky_layout[1], &g_sky_set[1], VK_NULL_HANDLE);
        else rt_compute("fx_sky_nort.spv", t0, 3, 48, &g_sky_pipe[0], &g_sky_layout[0], &g_sky_set[0], VK_NULL_HANDLE);
    }
    end_pass();
    rt_shadow_image();
    if (g_lt_on > 0 && g_lt_q && !look_head_level()) { vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 2); g_lt_head = 1; } /* timed as the headlight pass when that is off */
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {bb_w, bb_h, 1}};
    VkImageView dview = rt_depth_view(di);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_GENERAL);
    rt_ao_compute_barrier();
    VkDescriptorSet set = g_sky_set[rt];
    VkDescriptorImageInfo dii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wd = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = TX, .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &wd, 0, NULL);
    VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
    VkWriteDescriptorSet wu = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = rt ? 4u : 2u, .descriptorCount = 1,
                               .descriptorType = UB, .pBufferInfo = &lbi};
    vkUpdateDescriptorSets(dev, 1, &wu, 0, NULL);
    rt_ao_write_set(set, rt ? 3 : 1, SI, g_shadow_img.view, VK_NULL_HANDLE);
    if (rt) {
        memcpy(g_rt_wallbuf.map, g_rt_wall, (size_t)g_rt_nwall * 12);
        rt_ao_write_set(set, 1, SB, VK_NULL_HANDLE, g_rt_view.buf);
        rt_ao_write_set(set, 2, SB, VK_NULL_HANDLE, g_rt_wallbuf.buf);
    }
    struct { float p00, p11, p20, p21, p22, p32, jx, jy; uint32_t w, h, nwall, pad; } pc = {
        g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14],
        g_dlss_on ? g_jx : 0.0f, g_dlss_on ? g_jy : 0.0f, bb_w, bb_h, rt ? g_rt_nwall : 0, 0};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_sky_pipe[rt]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_sky_layout[rt], 0, 1, &set, 0, NULL);
    vkCmdPushConstants(fcb, g_sky_layout[rt], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    if (g_lt_head && !look_head_level()) vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 3);
}

/* L2: headlights, one compute pass over the colour buffer (fx_headlight.comp), before the fog */
static VkPipeline g_head_pipe[2]; /* [1] with ray query */
static VkPipelineLayout g_head_layout[2];
static VkDescriptorSet g_head_set[2];
static void fx_headlight(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!look_head_level() || !color.img || !di || di->w < bb_w || di->h < bb_h || !look_update() || !(g_look_head_on > 0.001f) || !(g_look.hcos[1] > 0.0f || g_look.onum[0] > 0.0f)) return;
    int rt = g_rt_supported && g_rt_tlas_ready;
    if (getenv("HTA_VK_HEADLOG")) fprintf(stderr, "headlight pass: frame %u rt %d\n", g_last_frame, rt);
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SI = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, TX = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                           UB = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    if (!g_head_pipe[rt]) {
        VkDescriptorType t0[3] = {TX, SI, UB};
        VkDescriptorType t1[6] = {TX, SB, SB, SI, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, UB};
        if (rt) rt_compute("fx_headlight.spv", t1, 6, 48, &g_head_pipe[1], &g_head_layout[1], &g_head_set[1], g_cut_dsl);
        else rt_compute("fx_headlight_nort.spv", t0, 3, 48, &g_head_pipe[0], &g_head_layout[0], &g_head_set[0], VK_NULL_HANDLE);
    }
    end_pass();
    rt_shadow_image();
    if (g_lt_on > 0 && g_lt_q) { vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 2); g_lt_head = 1; }
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {bb_w, bb_h, 1}};
    VkImageView dview = rt_depth_view(di);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_GENERAL);
    rt_ao_compute_barrier();
    VkDescriptorSet set = g_head_set[rt];
    VkDescriptorImageInfo dii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wd = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = TX, .pImageInfo = &dii};
    vkUpdateDescriptorSets(dev, 1, &wd, 0, NULL);
    VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
    VkWriteDescriptorSet wu = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = rt ? 5u : 2u, .descriptorCount = 1,
                               .descriptorType = UB, .pBufferInfo = &lbi};
    vkUpdateDescriptorSets(dev, 1, &wu, 0, NULL);
    rt_ao_write_set(set, rt ? 3 : 1, SI, g_shadow_img.view, VK_NULL_HANDLE);
    if (rt) {
        memcpy(g_rt_wallbuf.map, g_rt_wall, (size_t)g_rt_nwall * 12);
        rt_ao_write_set(set, 1, SB, VK_NULL_HANDLE, g_rt_view.buf);
        rt_ao_write_set(set, 2, SB, VK_NULL_HANDLE, g_rt_wallbuf.buf);
        VkWriteDescriptorSetAccelerationStructureKHR wa = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                           .accelerationStructureCount = 1, .pAccelerationStructures = &g_tlas.as};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = set, .dstBinding = 4, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    struct { float p00, p11, p20, p21, p22, p32, jx, jy; uint32_t w, h, nwall, pad; } pc = {
        g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14],
        g_dlss_on ? g_jx : 0.0f, g_dlss_on ? g_jy : 0.0f, bb_w, bb_h, rt ? g_rt_nwall : 0, 0};
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_head_pipe[rt]);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_head_layout[rt], 0, 1, &set, 0, NULL);
    if (rt) rt_bind_cutouts(g_head_layout[1]);
    vkCmdPushConstants(fcb, g_head_layout[rt], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(fcb, (bb_w + 7) / 8, (bb_h + 7) / 8, 1);
    to_layout(fcb, &g_shadow_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(fcb, g_shadow_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    if (g_lt_head) vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 3);
}

/* ---- L4: dense grass on the terrain (docs/LOOK_PLAN.md, fx_grass_gen.comp, grass.vert / .frag) ----
   1. road strips (captured draws whose texture is a road) go into a mask holding their view depth,
   2. a compute pass seeds blade cards on the captured terrain triangles of grass tiles and writes the instances,
   3. one indirect draw puts them into the scene colour and depth (before the motion vectors are made, so DLSS gets
      the camera motion of the grass from its depth like the rest of the static scene). */
#define GR_MAXI 524288u
#define GR_MAP 1024u      /* the map from above: texels, metres per texel */
#define GR_TEXEL 0.15625f
static VkPipeline g_gr_gen_pipe, g_gr_mask_pipe, g_gr_gmask_pipe, g_gr_blade_pipe;
static VkPipelineLayout g_gr_gen_layout, g_gr_mask_layout, g_gr_blade_layout;
static VkDescriptorSet g_gr_gen_set, g_gr_mask_set, g_gr_blade_set;
static buffer_t g_gr_inst, g_gr_args;
static image_t g_gr_mask, g_gr_mdepth;

static void gr_graphics(const char *vs_spv, const char *fs_spv, const VkDescriptorType *types, uint32_t n, uint32_t push, VkFormat cfmt, VkColorComponentFlags wmask,
                        int depth_stencil, VkCompareOp cmp, VkPipeline *pipe, VkPipelineLayout *layout, VkDescriptorSet *set)
{
    VkDescriptorSetLayoutBinding b[4];
    VkDescriptorPoolSize ps[4];
    for (uint32_t i = 0; i < n; i++) {
        b[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, VK_SHADER_STAGE_VERTEX_BIT};
        ps[i] = (VkDescriptorPoolSize){types[i], 1};
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = b};
    VkDescriptorSetLayout l;
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &l));
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT, 0, push};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &l,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, layout));
    VkShaderModule vm = load_spv(vs_spv), fm = load_spv(fs_spv);
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fm, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rsci = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                   .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE,
                                                .depthWriteEnable = VK_TRUE, .depthCompareOp = cmp};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = wmask};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat dfmt = depth_stencil ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cfmt,
                                         .depthAttachmentFormat = dfmt, .stencilAttachmentFormat = depth_stencil ? dfmt : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &pri, .stageCount = 2, .pStages = st,
                                        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rsci,
                                        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = *layout};
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, pipe));
    vkDestroyShaderModule(dev, vm, NULL);
    vkDestroyShaderModule(dev, fm, NULL);
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = n, .pPoolSizes = ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &l};
    CHECK(vkAllocateDescriptorSets(dev, &ai, set));
}

static void gr_begin(VkImageView cv, VkImageView dv, int clear, uint32_t w, uint32_t h, int stencil) /* clear: 1 colour, 2 depth */
{
    VkClearValue cc = {.color = {{-1e9f, 0, 0, 0}}} /* the map: no ground */, dc = {.depthStencil = {1.0f, 0}};
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = cv, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = (clear & 1) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = cc};
    VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv, .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                    .loadOp = (clear & 2) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = dc};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
                          .pDepthAttachment = &da, .pStencilAttachment = stencil ? &da : NULL};
    vkCmdBeginRendering(fcb, &ri);
    VkViewport v = {0, (float)h, (float)w, -(float)h, 0.0f, 1.0f};
    vkCmdSetViewport(fcb, 0, 1, &v);
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetScissor(fcb, 0, 1, &sc);
}

static void field_load(const char *level);
static void ecb_chunk(const uint8_t *d, size_t n, uint32_t want, const uint8_t **p, size_t *len);
static buffer_t g_gr_field;
#define GR_FCELL 2
#include "fx_flora.h"

/* How much grass belongs where, from the player's own game files: the tile grid (level.tile; a tile is centred on a grid point), the
   place of every wild plant and of every crop plant (grass.xml). 16 bits per GR_FCELL metres, smooth: bits 0-6 grass (kind of ground or
   wild plants, whichever says more), 7-13 wild plants alone, 14 ploughed field. word 0: cells per side (0: unknown level) */
#define GR_FMAX 4096u
static uint32_t g_gr_field_side;
static void ecb_chunk(const uint8_t *d, size_t n, uint32_t want, const uint8_t **p, size_t *len) /* want 0: the largest */
{
    *p = NULL; *len = 0;
    if (!d || n < 12 || memcmp(d, "ecbnt,t", 7)) return;
    uint32_t cnt; memcpy(&cnt, d + 8, 4);
    for (uint32_t i = 0; i < cnt && 12 + 16 * (size_t)(i + 1) <= n; i++) {
        uint32_t h[4]; memcpy(h, d + 12 + 16 * i, 16);
        if ((uint64_t)h[2] + h[1] > n) continue;
        if (want ? h[0] == want : h[1] > *len) { *p = d + h[2]; *len = h[1]; if (want) return; }
    }
}
static void field_set(uint16_t *c, uint32_t side, int x, int z)
{
    if (x >= 0 && z >= 0 && x < (int)side && z < (int)side) c[(size_t)z * side + (size_t)x] |= 1u << 14;
}
/* how grassy a kind of ground is, by its file name */
static float tile_grass(const char *n)
{
    static const struct { const char *k; float w; } t[] = {
        {"rocks_ground", 0.12f}, {"rocks_grass", 0.35f}, {"water", 0}, {"rock", 0}, {"crag", 0}, {"tech", 0}, {"concrete", 0}, {"pebble", 0.15f}, {"snow", 0.3f},
        {"ston", 0.05f}, {"leaf_brown", 0.8f}, {"sandgrass", 0.5f}, {"grass", 1}, {"swamp", 0.6f}, {"ground_dried", 0.55f}, {"ground_waste", 0.3f}, {"ground", 0.4f}};
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (strcasestr(n, t[i].k)) return t[i].w;
    return 0;
}
/* three box blurs, about a Gaussian */
static void blur(float *a, float *tmp, uint32_t n, int r)
{
    for (int pass = 0; pass < 6; pass++) { /* rows into the transposed copy and back: both directions, three times */
        for (uint32_t y = 0; y < n; y++) {
            float sum = 0;
            const float *in = a + (size_t)y * n;
            for (int x = -r; x <= r; x++) sum += in[x < 0 ? 0 : x];
            for (uint32_t x = 0; x < n; x++) {
                tmp[(size_t)x * n + y] = sum / (2 * r + 1);
                int o = (int)x - r, p = (int)x + r + 1;
                sum += in[p >= (int)n ? n - 1 : (uint32_t)p] - in[o < 0 ? 0 : o];
            }
        }
        float *t = a; a = tmp; tmp = t;
    }
}
static void field_load(const char *level)
{
    static char cur[64] = "?";
    if (getenv("HTA_VK_LEVEL")) level = getenv("HTA_VK_LEVEL"); /* test aid: read the files of another level */
    if (!strcmp(cur, level)) return;
    snprintf(cur, sizeof cur, "%s", level);
    size_t bytes = 4 + (size_t)GR_FMAX * GR_FMAX * 2;
    vkDeviceWaitIdle(dev); /* once per level */
    if (!g_gr_field.buf) g_gr_field = make_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
    uint32_t *b = calloc(1, bytes);
    uint16_t *cell = (uint16_t *)(b + 1);
    float *wild = NULL, *ground = NULL;
    const char *gd = getenv("HTA_GAME_DIR");
    char path[1400];
    size_t n = 0, len = 0;
    const uint8_t *p;
    uint32_t cells = 0, plants = 0;
    if (level[0]) {
        if (gd) snprintf(path, sizeof path, "%s/data/maps/%s/level.tile", gd, level); else snprintf(path, sizeof path, "%s/game/data/maps/%s/level.tile", g_root, level);
        uint8_t *d = read_file(path, &n);
        ecb_chunk(d, d ? n : 0, 0, &p, &len);
        uint32_t w = 0;
        if (p && len > 8) memcpy(&w, p, 4);
        if (w >= 16 && w * 32 / GR_FCELL <= GR_FMAX && (size_t)w * w * 4 + 8 < len) {
            uint32_t side = w * 32 / GR_FCELL, q = 32 / GR_FCELL;
            const uint8_t *g = p + len - (size_t)w * w * 4;
            uint8_t isf[256] = {0};
            float gw[256] = {0};
            uint32_t k = 0; /* names in the order of the tile numbers */
            for (const uint8_t *c = p + 4; c + 4 < g && k < 256; c++)
                if (!strncasecmp((const char *)c, ".dds", 4)) {
                    const uint8_t *a = c;
                    while (a > p && a[-1] >= 32 && a[-1] < 127) a--;
                    char nm[128];
                    snprintf(nm, sizeof nm, "%.*s", (int)(c - a), a);
                    isf[k] = strcasestr(nm, "ground_fall") || strcasestr(nm, "region2\\grass_3") ? 1 : 0;
                    const char *bs = strrchr(nm, '\\');
                    gw[k++] = tile_grass(bs ? bs + 1 : nm);
                }
            b[0] = side;
            ground = malloc((size_t)side * side * 4); wild = calloc((size_t)side * side, 4);
            for (uint32_t z = 0; z < side; z++)
                for (uint32_t x = 0; x < side; x++) {
                    uint32_t tx = (x + q / 2) / q, tz = (z + q / 2) / q;
                    if (tx < w && tz < w && isf[g[((size_t)tz * w + tx) * 4]]) { field_set(cell, side, (int)x, (int)z); cells++; }
                    /* between the four grid points around, as the game blends the tiles */
                    float fx = (x + 0.5f) / q, fz = (z + 0.5f) / q;
                    uint32_t x0 = (uint32_t)fx, z0 = (uint32_t)fz, x1 = x0 + 1 < w ? x0 + 1 : x0, z1 = z0 + 1 < w ? z0 + 1 : z0;
                    fx -= x0; fz -= z0;
#define GW(a, c) gw[g[((size_t)(c) * w + (a)) * 4]]
                    ground[(size_t)z * side + x] = (GW(x0, z0) * (1 - fx) + GW(x1, z0) * fx) * (1 - fz) + (GW(x0, z1) * (1 - fx) + GW(x1, z1) * fx) * fz;
#undef GW
                }
        }
        free(d);
        if (gd) snprintf(path, sizeof path, "%s/data/maps/%s/grass.xml", gd, level); else snprintf(path, sizeof path, "%s/game/data/maps/%s/grass.xml", g_root, level);
        d = b[0] ? read_file(path, &n) : NULL;
        const uint8_t *h1, *h2, *h3; size_t l1, l2, l3;
        ecb_chunk(d, d ? n : 0, 1, &h1, &l1); ecb_chunk(d, d ? n : 0, 2, &h2, &l2); ecb_chunk(d, d ? n : 0, 3, &h3, &l3);
        if (h1 && h2 && h3 && l1 >= 8) {
            uint32_t nm, nc; memcpy(&nm, h1, 4); memcpy(&nc, h1 + 4, 4);
            uint8_t crop[256] = {0};
            size_t o = 0;
            for (uint32_t i = 0; i < nm && i < 256 && o < l2; i++) {
                size_t sl = strnlen((const char *)h2 + o, l2 - o);
                char t[256]; snprintf(t, sizeof t, "%.*s", (int)sl, h2 + o);
                crop[i] = strcasestr(t, "spud") || strcasestr(t, "tomato") ? 1 : 0;
                o += sl + 1;
            }
            o = 0;
            for (uint32_t c = 0; c < nc && o + 12 <= l3; c++) { /* cell, kinds, 0; then per kind: model, count, count x (x y z scale cos sin) */
                uint32_t nt; memcpy(&nt, h3 + o + 4, 4); o += 12;
                for (uint32_t t = 0; t < nt && o + 8 <= l3; t++) {
                    uint32_t m, cnt; memcpy(&m, h3 + o, 4); memcpy(&cnt, h3 + o + 4, 4); o += 8;
                    if (cnt > (l3 - o) / 24) { c = nc; break; }
                        for (uint32_t i = 0; i < cnt; i++) {
                            float f[3]; memcpy(f, h3 + o + 24 * (size_t)i, 12);
                            int x = (int)floorf(f[0] / GR_FCELL), z = (int)floorf(f[2] / GR_FCELL);
                            if (m >= 256 || !crop[m]) {
                                if (x >= 0 && z >= 0 && x < (int)b[0] && z < (int)b[0]) wild[(size_t)z * b[0] + (size_t)x] += 1.0f;
                                continue;
                            }
                            for (int dz = -1; dz <= 1; dz++) for (int dx = -1; dx <= 1; dx++) field_set(cell, b[0], x + dx, z + dz);
                            plants++;
                        }
                    o += 24 * (size_t)cnt;
                }
            }
        }
        free(d);
    }
    if (b[0]) {
        uint32_t side = b[0];
        float *tmp = malloc((size_t)side * side * 4);
        blur(wild, tmp, side, 3);
        for (size_t i = 0; i < (size_t)side * side; i++) {
            float p1 = 1 - expf(-wild[i] / (GR_FCELL * GR_FCELL) / 0.012f), a = ground[i] > 0.9f * p1 ? ground[i] : 0.9f * p1;
            cell[i] = (uint16_t)((cell[i] & 0x4000) | (uint32_t)(a * 127 + 0.5f) | (uint32_t)(p1 * 127 + 0.5f) << 7);
        }
        free(tmp);
    }
    free(wild); free(ground);
    /* in the card's own memory: it is read for every patch */
    buffer_t st = make_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
    memcpy(st.map, b, bytes);
    g_gr_field_side = b[0];
    flora_load(level, cell, b[0]);
    free(b);
    VkCommandBuffer cb = begin_once();
    VkBufferCopy cp = {0, 0, bytes};
    vkCmdCopyBuffer(cb, st.buf, g_gr_field.buf, 1, &cp);
    end_once(cb);
    free_buffer(&st);
    fprintf(stderr, "grass: level '%s': fields %u x %d m cells, %u crop plants\n", level, cells, GR_FCELL, plants);
}

static void fx_grass(void)
{
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!look_grass_level() || !color.img || !di || di->w < bb_w || di->h < bb_h || !g_rt_geo || !g_rt_ngeom || !look_update()) return;
    uint32_t nt = 0, nroad = 0;
    for (uint32_t i = 0; i < g_rt_ngeom; i++) {
        if (g_rt_geoms[i].gcls & 29) nt++;
        if (g_rt_geoms[i].gcls & 2) nroad++;
    }
    static int log = -1;
    if (log < 0) log = getenv("HTA_VK_GRASSLOG") != NULL;
    obj_t *lt = g_gr_land_seq == g_frame_seq ? get_obj(g_gr_land_id, 3, 0) : NULL;
    float gr = lt ? hd_tex_greenred(g_gr_land_id) : 0;
    /* a meadow is clearly greener than the mean of the map (which follows the time of day), or simply green */
    float thr = gr > 0 ? (gr * 1.04f < 0.96f ? gr * 1.04f : 0.96f) : -1.0f;
    if (log && g_gr_args.map && g_last_frame % 20 == 0) {
        const uint32_t *c_ = (const uint32_t *)g_gr_args.map;
        fprintf(stderr, "grass: frame %u terrain draws %u road draws %u colour map %d ratio %.3f | last frame: blades %u, patches in view %u, cliff %u, not a meadow %u, road %u\n",
                g_last_frame, nt, nroad, lt != NULL, gr, c_[1], c_[4], c_[5], c_[6], c_[7]);
    }
    if (!nt || !lt || !lt->img.img) return;
    const VkDescriptorType SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SI = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, UB = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                           TX = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    if (!g_gr_gen_pipe) {
        VkDescriptorType tg[8] = {SB, SB, TX, SI, TX, TX, UB, SB};
        rt_compute("fx_grass_gen.spv", tg, 8, 80, &g_gr_gen_pipe, &g_gr_gen_layout, &g_gr_gen_set, VK_NULL_HANDLE);
        VkDescriptorType tm[3] = {SB, SB, UB};
        gr_graphics("grass_mask.vert.spv", "grass_mask.frag.spv", tm, 3, 24, VK_FORMAT_R32G32B32A32_SFLOAT,
                    VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_A_BIT, 0, VK_COMPARE_OP_LESS, &g_gr_mask_pipe, &g_gr_mask_layout, &g_gr_mask_set);
        VkPipelineLayout l2; VkDescriptorSet s2; /* same shaders, only the road channel, no depth test against the terrain it lies on */
        gr_graphics("grass_mask.vert.spv", "grass_mask.frag.spv", tm, 3, 24, VK_FORMAT_R32G32B32A32_SFLOAT, VK_COLOR_COMPONENT_B_BIT, 0, VK_COMPARE_OP_ALWAYS, &g_gr_gmask_pipe, &l2, &s2);
        VkDescriptorType tb[2] = {SB, UB};
        gr_graphics("grass.vert.spv", "grass.frag.spv", tb, 2, 36, VK_FORMAT_B8G8R8A8_UNORM, 0xF, 1, VK_COMPARE_OP_LESS_OR_EQUAL, &g_gr_blade_pipe, &g_gr_blade_layout, &g_gr_blade_set);
        g_gr_inst = make_buffer((VkDeviceSize)GR_MAXI * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
        g_gr_args = make_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
        memset(g_gr_args.map, 0, 64);
        VkComponentMapping id = SWZ_ID;
        g_gr_mask = make_image(VK_FORMAT_R32G32B32A32_SFLOAT, GR_MAP, GR_MAP, 1, 0, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, id);
        g_gr_mdepth = make_image(VK_FORMAT_D32_SFLOAT, GR_MAP, GR_MAP, 1, 0, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, id);
    }
    { /* a colour map that is not in the list (a blend of two times of day): keep the level */
        const char *lv = hd_tex_class(g_gr_land_id) == 9 ? hd_tex_name(g_gr_land_id) : NULL;
        if (lv) field_load(lv);
        else if (!g_gr_field.buf) field_load("");
    }
    end_pass();
    int timed = g_lt_on > 0 && g_lt_q && !look_head_level() && !look_sky_level(); /* timed as the headlight pass when that is off */
    if (timed) { vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 2); g_lt_head = 1; }
    if (!g_rt_ready) rt_capture_finish(); /* normally done by scene_end already (it copies the indices) */
    int stage = getenv("HTA_VK_GRASSSTAGE") ? atoi(getenv("HTA_VK_GRASSSTAGE")) : 9; /* profiling: stop after 1 map, 3 blades made */
    float hx = 1.0f / bb_w, hy = -1.0f / bb_h;
    if (g_dlss_on) { hx += 2.0f * g_jx / bb_w; hy -= 2.0f * g_jy / bb_h; }
    /* where the camera is in the world, and the map's corner on whole texels of the world */
    double cw[3];
    for (int j = 0; j < 3; j++) { cw[j] = 0; for (int c = 0; c < 3; c++) cw[j] -= (double)g_cam_view[12 + c] * g_cam_view[j * 4 + c]; }
    VkImageView dview = rt_depth_view(di);
    VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
    /* what the vertex shaders wrote, and the indices, are read by vertex shaders */
    rt_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_READ_BIT);
    /* two rounds: blades up to LOOK_GRASS_NEAR from a fine map, then sparser and larger tufts up to LOOK_GRASS_FAR from a coarse one */
    for (int cas = 0; cas < 2; cas++) {
    const float texel = cas ? 4.0f * GR_TEXEL : GR_TEXEL, patch = cas ? 2.0f : 0.5f, reach = cas ? g_look.grass[3] : LOOK_GRASS_NEAR;
    double half = 0.5 * GR_MAP * texel;
    float ox = (float)(floor((cw[0] - half) / texel) * texel - cw[0]), oz = (float)(floor((cw[2] - half) / texel) * texel - cw[2]);
    if (cas) rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                        VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    /* 1. terrain and roads from above */
    to_layout(fcb, &g_gr_mask, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    to_layout(fcb, &g_gr_mdepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if (!cas) {
    rt_ao_write_set(g_gr_mask_set, 0, SB, VK_NULL_HANDLE, g_rt_pos.buf);
    rt_ao_write_set(g_gr_mask_set, 1, SB, VK_NULL_HANDLE, g_rt_idx.buf);
    VkWriteDescriptorSet wm = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_gr_mask_set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = UB, .pBufferInfo = &lbi};
    vkUpdateDescriptorSets(dev, 1, &wm, 0, NULL);
    }
    gr_begin(g_gr_mask.view, g_gr_mdepth.view, 3, GR_MAP, GR_MAP, 0);
    for (int pass = 0; pass < 2; pass++) { /* 0: terrain, 1: road strips */
        if (pass && !nroad) continue;
        vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, pass ? g_gr_gmask_pipe : g_gr_mask_pipe);
        vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_gr_mask_layout, 0, 1, &g_gr_mask_set, 0, NULL);
        for (uint32_t i = 0; i < g_rt_ngeom; i++) {
            const rt_geom *g = &g_rt_geoms[i];
            if (!(g->gcls & (pass ? 2 : 29))) continue;
            struct { uint32_t slot; float ox, oz, size, grass, block; } pm = {g->first_slot, ox, oz, GR_MAP * texel, g->gcls & 1 ? 1.0f : 0.0f, (g->gcls & 16) && !g_gr_field_side ? 2.0f : g->gcls & 8 ? 1.0f : 0.0f};
            vkCmdPushConstants(fcb, g_gr_mask_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pm, &pm);
            vkCmdDraw(fcb, g->nindices, 1, g->first_index, 0);
        }
    }
    vkCmdEndRendering(fcb);
    to_layout(fcb, &g_gr_mask, VK_IMAGE_LAYOUT_GENERAL);
    if (stage == 1) goto fin;
    /* 2. the blades */
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_GENERAL); /* the generator reads the scene colour in place */
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (lt->img.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) to_layout(fcb, &lt->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    uint32_t args0[12] = {15, 0, 0, 0};
    if (!cas) vkCmdUpdateBuffer(fcb, g_gr_args.buf, 0, sizeof args0, args0);
    rt_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    if (!cas) {
    rt_ao_write_set(g_gr_gen_set, 7, SB, VK_NULL_HANDLE, g_gr_field.buf);
    rt_ao_write_set(g_gr_gen_set, 0, SB, VK_NULL_HANDLE, g_gr_inst.buf);
    rt_ao_write_set(g_gr_gen_set, 1, SB, VK_NULL_HANDLE, g_gr_args.buf);
    rt_ao_write_set(g_gr_gen_set, 2, TX, color.view, VK_NULL_HANDLE);
    rt_ao_write_set(g_gr_gen_set, 3, SI, g_gr_mask.view, VK_NULL_HANDLE);
    VkDescriptorImageInfo tii[2] = {{rt_sampler(), lt->img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    for (uint32_t k = 0; k < 2; k++) {
        VkWriteDescriptorSet wt = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_gr_gen_set, .dstBinding = 4 + k, .descriptorCount = 1, .descriptorType = TX, .pImageInfo = &tii[k]};
        vkUpdateDescriptorSets(dev, 1, &wt, 0, NULL);
    }
    VkWriteDescriptorSet wu = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_gr_gen_set, .dstBinding = 6, .descriptorCount = 1, .descriptorType = UB, .pBufferInfo = &lbi};
    vkUpdateDescriptorSets(dev, 1, &wu, 0, NULL);
    }
    uint32_t n = 2 * (uint32_t)ceilf(reach / patch) + 2;
    double lu = cw[0] * g_gr_land_uv[0], lv = cw[2] * g_gr_land_uv[1];
    struct { int32_t cx, cz; float offx, offz, mx, mz, mscale; uint32_t n, maxi; float thr, lsx, lsz, lcx, lcz, jx, jy; uint32_t dbg, w, h, pad; } pg = {
        (int32_t)floor(cw[0] / patch) - (int32_t)(n / 2), (int32_t)floor(cw[2] / patch) - (int32_t)(n / 2), 0, 0, ox, oz, 1.0f / texel, n, GR_MAXI, thr,
        g_gr_land_uv[0], g_gr_land_uv[1], (float)(lu - floor(lu)), (float)(lv - floor(lv)), 0, 0, (uint32_t)log, bb_w, bb_h, (uint32_t)cas};
    pg.offx = (float)(pg.cx * (double)patch - cw[0]);
    pg.offz = (float)(pg.cz * (double)patch - cw[2]);
    _Static_assert(sizeof pg == 80, "push constants of fx_grass_gen.comp");
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_gr_gen_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_COMPUTE, g_gr_gen_layout, 0, 1, &g_gr_gen_set, 0, NULL);
    vkCmdPushConstants(fcb, g_gr_gen_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pg, &pg);
    vkCmdDispatch(fcb, (n + 7) / 8, (n + 7) / 8, 1);
    } /* rounds */
    rt_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    if (stage == 3) goto fin;
    /* 3. into the scene colour and depth */
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    rt_ao_write_set(g_gr_blade_set, 0, SB, VK_NULL_HANDLE, g_gr_inst.buf);
    VkWriteDescriptorSet wb = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_gr_blade_set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = UB, .pBufferInfo = &lbi};
    vkUpdateDescriptorSets(dev, 1, &wb, 0, NULL);
    gr_begin(color.view, di->view, 0, bb_w, bb_h, 1);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_gr_blade_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_gr_blade_layout, 0, 1, &g_gr_blade_set, 0, NULL);
    struct { float p00, p11, p20, p21, p22, p32, hx, hy; uint32_t maxi; } pb = {g_cam_proj[0], g_cam_proj[5], g_cam_proj[8], g_cam_proj[9], g_cam_proj[10], g_cam_proj[14], hx, hy, GR_MAXI};
    vkCmdPushConstants(fcb, g_gr_blade_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pb, &pb);
    vkCmdDrawIndirect(fcb, g_gr_args.buf, 0, 1, 16);
    vkCmdEndRendering(fcb);
fin:
    if (timed) vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 3);
}

#include "fx_air.h"

/* The 3D scene is complete: the HUD is about to be drawn or post-processing is about to read the back
   buffer. RT first (render resolution), then DLSS. Also called at the end of a frame without either. */
static void scene_end(void)
{
    if (g_scene_done || g_post || (!g_mv_on && !g_rt_geo && !g_fog_on && !g_grade_on && !look_any())) return;
    g_scene_done = 1;
    look_time_end();
    g_ck_post = 0;
    ckpt(fcb, CK_SCENE_END, (uint32_t)frame_draws);
    /* L4: the grass goes in after the sun shadows (the blades take the colour of the shadowed ground) and before the motion vectors */
    int grass_run = look_grass_level() && g_rt_geo && g_scene_depth_draws > 0 && g_cam_proj[11] == 1.0f && g_cam_proj[0] != 0 && g_cam_proj[5] != 0;
    int flora_run = look_flora_level() && g_scene_depth_draws > 0 && g_cam_proj[11] == 1.0f && g_cam_proj[0] != 0 && g_cam_proj[5] != 0, flora_done = 0;
    if ((g_rt_on >= 2 || g_fog_on) && !grass_run && !flora_run) mv_finish(); /* AO and fog need the motion vectors before DLSS */
    int head_done = 0, sky_done = 0;
    if ((g_rt_geo || g_fog_on) && g_scene_depth_draws > 0) {
        if (g_cam_proj[11] == 1.0f && g_cam_proj[0] != 0 && g_cam_proj[5] != 0) { /* perspective camera */
            rt_log(g_last_frame);
            rt_log_geometry(g_last_frame);
            if (g_rt_geo) {
                ckpt(fcb, CK_CAPTURE, 0);
                rt_capture_finish();
                if (g_rt_build) rt_build();
                ckpt(fcb, CK_AS_DONE, 0);
            }
            if (rt_debug() == 1 && !g_live) rt_debug_depth();
            if (rt_debug() == 2 && !g_live) rt_debug_points();
            if (rt_debug() == 3 && !g_live) rt_debug_vis();
            if (g_rt_on) {
                ckpt(fcb, CK_SHADOWS, 0);
                rt_shadows(); /* RT mode 1 and 2 */
                ckpt(fcb, CK_SHADOWS_DONE, 0);
            }
            if (flora_run) { fx_flora(); flora_done = 1; } /* the grass then grows around the plants */
            if (grass_run) fx_grass();
            if ((grass_run || flora_run) && (g_rt_on >= 2 || g_fog_on)) mv_finish();
            if (g_rt_on >= 2) {
                ckpt(fcb, CK_AO, 0);
                rt_ao();
                ckpt(fcb, CK_AO_DONE, 0);
            }
            if (look_sky_level()) { fx_sky(); sky_done = 1; }
            if (look_head_level()) { fx_headlight(); head_done = 1; } /* after the shadows, before the fog */
            if (g_fog_on) {
                ckpt(fcb, CK_FOG, 0);
                fx_fog();
                ckpt(fcb, CK_FOG_DONE, 0);
            }
        }
    }
    if (flora_run && !flora_done) fx_flora();
    if (!sky_done && look_sky_level() && g_scene_depth_draws > 0 && g_cam_proj[11] == 1.0f && g_cam_proj[0] != 0 && g_cam_proj[5] != 0) fx_sky();
    if (!head_done && look_head_level() && g_scene_depth_draws > 0 && g_cam_proj[11] == 1.0f && g_cam_proj[0] != 0 && g_cam_proj[5] != 0) fx_headlight();
    if (look_any() && !g_rt_geo && !g_fog_on && !g_grade_on && g_scene_depth_draws > 0) { int votes; rt_pick_sun(&votes); } /* the look effects follow the sun too */
    if (look_air_level() && g_scene_depth_draws > 0 && g_cam_proj[11] == 1.0f && g_cam_proj[0] != 0 && g_cam_proj[5] != 0) fx_air();
    if (g_grade_on && g_scene_depth_draws > 0) { /* after the fog, before DLSS and the HUD */
        int votes;
        if (!g_rt_geo && !g_fog_on) rt_pick_sun(&votes); /* otherwise picked above: the grading follows the sun */
        ckpt(fcb, CK_GRADE, 0);
        fx_grade();
        ckpt(fcb, CK_GRADE_DONE, 0);
    }
    dlss_point();
    ckpt(fcb, CK_SCENE_DONE, 0);
}

static int dlss_trace(void) { static int on = -1; if (on < 0) on = getenv("HTA_DLSS_TRACE") != NULL; return on && g_post && (!g_live || (g_dlss_index % 4000) == 0); }
static float post_sx(void) { return (g_post && cur_rt == backbuffer_id && bb_w) ? (float)g_final.w / bb_w : 1.0f; }
static float post_sy(void) { return (g_post && cur_rt == backbuffer_id && bb_h) ? (float)g_final.h / bb_h : 1.0f; }

/* ======================= F1 menu overlay ======================= */
static int g_menu_sel, g_menu_dirty = 1;
static SDL_Surface *g_menu_surf;
static SDL_Renderer *g_menu_ren;
static image_t g_menu_img;
static buffer_t g_menu_stage;
#define MENU_W 560
#define MENU_H 640
#define MENU_ITEMS 21
enum { MI_UPSCALER, MI_QUALITY, MI_SHARPNESS, MI_VSYNC, MI_FULLSCREEN, MI_FPS, MI_PAD, MI_RT, MI_RT_SHADOW, MI_RT_AO, MI_FOG, MI_GRADE, MI_GRADE_STR, MI_HDTEX, MI_NRM, MI_HEAD, MI_SKY, MI_GRASS, MI_FLORA, MI_AIR, MI_CLOSE };
static char g_menu_line[MENU_ITEMS][96];

static void menu_render(void)
{
    if (!g_menu_surf) {
        g_menu_surf = SDL_CreateSurface(MENU_W, MENU_H, SDL_PIXELFORMAT_ARGB8888);
        g_menu_ren = SDL_CreateSoftwareRenderer(g_menu_surf);
        SDL_SetRenderScale(g_menu_ren, 2.0f, 2.0f);
    }
    SDL_SetRenderDrawColor(g_menu_ren, 18, 18, 22, 255);
    SDL_RenderClear(g_menu_ren);
    SDL_SetRenderDrawColor(g_menu_ren, 230, 170, 40, 255);
    SDL_RenderDebugText(g_menu_ren, 8, 6, "HTA Vulkan - ustawienia (F1)");
    const char *ups[3] = {"wylaczony", "FSR 1", "DLSS (jakosc Native = DLAA)"};
    char (*line)[96] = g_menu_line;
    snprintf(line[0], 96, "Upscaler:    %s", ups[g_set.upscaler]);
    snprintf(line[1], 96, "Jakosc:      %s *", k_quality[g_set.quality]);
    snprintf(line[2], 96, "Ostrosc:     %d / 10", 10 - g_set.sharpness);
    snprintf(line[3], 96, "VSync:       %s", g_set.vsync ? "wl." : "wyl.");
    snprintf(line[4], 96, "Pelny ekran: %s", g_set.fullscreen ? "tak" : "nie");
    if (g_set.fps_limit) snprintf(line[5], 96, "Limit kl/s:  %d", g_set.fps_limit);
    else snprintf(line[5], 96, "Limit kl/s:  brak");
    snprintf(line[6], 96, "Pad czulosc: %d / 10", g_set.pad_sens);
    snprintf(line[MI_RT], 96, "Ray tracing: %s", g_rt_supported ? k_rt[g_set.rt] : "niedostepny");
    snprintf(line[MI_RT_SHADOW], 96, "Sila cieni:  %d / 10", g_set.rt_shadow);
    snprintf(line[MI_RT_AO], 96, "Sila AO:     %d / 10", g_set.rt_ao);
    /* the shafts need rays even with ray tracing off; without ray query only the height fog is drawn */
    if (!g_set.fog) snprintf(line[MI_FOG], 96, "Mgla/promienie: wyl.");
    else snprintf(line[MI_FOG], 96, "Mgla/promienie: %d / 10 (%s)", g_set.fog, g_rt_supported ? "uzywa RT" : "bez snopow");
    static const char *const k_grade[GRADE_COUNT] = {"oryginal", "naturalny", "cieply", "chlodny", "wlasny (.cube)"};
    snprintf(line[MI_GRADE], 96, "Kolory:      %s", k_grade[g_set.grade]);
    snprintf(line[MI_GRADE_STR], 96, "Sila kolorow: %d / 10", g_set.grade_str);
    snprintf(line[MI_HDTEX], 96, "Tekstury HD: %s *", g_set.hdtex ? "wl." : "wyl.");
    if (g_set.nrm) snprintf(line[MI_NRM], 96, "Relief (normalne): %d / 10 *", g_set.nrm);
    else snprintf(line[MI_NRM], 96, "Relief (normalne): wyl. *");
    if (g_set.head) snprintf(line[MI_HEAD], 96, "Reflektory: %d / 10", g_set.head);
    else snprintf(line[MI_HEAD], 96, "Reflektory: wyl.");
    if (g_set.sky) snprintf(line[MI_SKY], 96, "Niebo: %d / 10", g_set.sky);
    else snprintf(line[MI_SKY], 96, "Niebo: wyl.");
    if (g_set.grass) snprintf(line[MI_GRASS], 96, "Trawa: %d / 10", g_set.grass);
    else snprintf(line[MI_GRASS], 96, "Trawa: wyl.");
    if (g_set.flora) snprintf(line[MI_FLORA], 96, "Krzaki i drzewa: %d / 10", g_set.flora);
    else snprintf(line[MI_FLORA], 96, "Krzaki i drzewa: wyl.");
    if (g_set.air) snprintf(line[MI_AIR], 96, "Kurz, liscie, ptaki: %d / 10", g_set.air);
    else snprintf(line[MI_AIR], 96, "Kurz, liscie, ptaki: wyl.");
    snprintf(line[MI_CLOSE], 96, "Zamknij menu");
    for (int i = 0; i < MENU_ITEMS; i++) {
        if (i == g_menu_sel) SDL_SetRenderDrawColor(g_menu_ren, 255, 255, 255, 255);
        else SDL_SetRenderDrawColor(g_menu_ren, 170, 170, 170, 255);
        SDL_RenderDebugText(g_menu_ren, 8, 24 + i * 13, line[i]);
        if (i == g_menu_sel) SDL_RenderDebugText(g_menu_ren, 0, 24 + i * 13, ">");
    }
    SDL_SetRenderDrawColor(g_menu_ren, 120, 120, 120, 255);
    SDL_RenderDebugTextFormat(g_menu_ren, 8, 24 + MENU_ITEMS * 13 + 4, "gra: %ux%u  okno: %ux%u", bb_w, bb_h, g_swap_w, g_swap_h);
    SDL_RenderDebugText(g_menu_ren, 8, 24 + MENU_ITEMS * 13 + 15, "* po restarcie gry. Strzalki, Enter, F1");
    SDL_RenderPresent(g_menu_ren);
    g_menu_dirty = 0;
}

/* blit the opaque menu panel into the top-left of the swapchain image (TRANSFER_DST) */
static void menu_draw(VkImage swap_img)
{
    if (!g_menu_open) return;
    if (!g_menu_img.img) {
        VkComponentMapping id = SWZ_ID;
        g_menu_img = make_image(VK_FORMAT_B8G8R8A8_UNORM, MENU_W, MENU_H, 1, 0, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT, id);
        g_menu_stage = make_buffer(MENU_W * MENU_H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1);
        g_menu_dirty = 1;
    }
    if (g_menu_dirty) {
        menu_render();
        SDL_LockSurface(g_menu_surf);
        for (int y = 0; y < MENU_H; y++)
            memcpy((uint8_t *)g_menu_stage.map + y * MENU_W * 4, (uint8_t *)g_menu_surf->pixels + y * g_menu_surf->pitch, MENU_W * 4);
        SDL_UnlockSurface(g_menu_surf);
        to_layout(fcb, &g_menu_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {MENU_W, MENU_H, 1}};
        vkCmdCopyBufferToImage(fcb, g_menu_stage.buf, g_menu_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    }
    to_layout(fcb, &g_menu_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    uint32_t mw = MENU_W < g_swap_w ? MENU_W : g_swap_w, mh = MENU_H < g_swap_h ? MENU_H : g_swap_h;
    VkImageCopy ic = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .dstOffset = {24, 24, 0}, .extent = {mw > 48 ? mw - 24 : mw, mh > 48 ? mh - 24 : mh, 1}};
    if (g_swap_fmt == VK_FORMAT_B8G8R8A8_UNORM) vkCmdCopyImage(fcb, g_menu_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swap_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    else {
        VkImageBlit bl = {.srcSubresource = ic.srcSubresource, .dstSubresource = ic.dstSubresource};
        bl.srcOffsets[1] = (VkOffset3D){(int32_t)ic.extent.width, (int32_t)ic.extent.height, 1};
        bl.dstOffsets[0] = (VkOffset3D){24, 24, 0};
        bl.dstOffsets[1] = (VkOffset3D){24 + (int32_t)ic.extent.width, 24 + (int32_t)ic.extent.height, 1};
        vkCmdBlitImage(fcb, g_menu_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swap_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
    }
}

static void menu_change(int dir) /* dir -1/+1 changes the selected value */
{
    switch (g_menu_sel) {
    case 0: { int n = hta_dlss_available() ? 3 : 2; g_set.upscaler = (g_set.upscaler + n + dir) % n; } break;
    case 1: g_set.quality = (g_set.quality + 5 + dir) % 5; break;
    case 2: g_set.sharpness = g_set.sharpness - dir; if (g_set.sharpness < 0) g_set.sharpness = 0; if (g_set.sharpness > 10) g_set.sharpness = 10; break;
    case 3: g_set.vsync = !g_set.vsync; g_present_dirty = 1; break;
    case 4: g_set.fullscreen = !g_set.fullscreen; SDL_SetWindowFullscreen(g_window, g_set.fullscreen); break;
    case 5: { int i = 0; while (i < 5 && k_fps[i] != g_set.fps_limit) i++; i = (i + 5 + dir) % 5; g_set.fps_limit = k_fps[i]; } break;
    case 6: g_set.pad_sens += dir; if (g_set.pad_sens < 1) g_set.pad_sens = 1; if (g_set.pad_sens > 10) g_set.pad_sens = 10; break;
    case MI_RT: if (g_rt_supported) g_set.rt = (g_set.rt + RT_MODES + dir) % RT_MODES; break; /* from the next frame */
    case MI_RT_SHADOW: g_set.rt_shadow += dir; if (g_set.rt_shadow < 0) g_set.rt_shadow = 0; if (g_set.rt_shadow > 10) g_set.rt_shadow = 10; break;
    case MI_RT_AO: g_set.rt_ao += dir; if (g_set.rt_ao < 0) g_set.rt_ao = 0; if (g_set.rt_ao > 10) g_set.rt_ao = 10; break;
    case MI_FOG: g_set.fog += dir; if (g_set.fog < 0) g_set.fog = 0; if (g_set.fog > 10) g_set.fog = 10; break;
    case MI_GRADE: { int n = grade_file_available() ? GRADE_COUNT : GRADE_FILE; g_set.grade = (g_set.grade % n + n + dir) % n; } break;
    case MI_GRADE_STR: g_set.grade_str += dir; if (g_set.grade_str < 0) g_set.grade_str = 0; if (g_set.grade_str > 10) g_set.grade_str = 10; break;
    case MI_HDTEX: g_set.hdtex = !g_set.hdtex; break; /* from the next start */
    case MI_NRM: g_set.nrm += dir; if (g_set.nrm < 0) g_set.nrm = 0; if (g_set.nrm > 10) g_set.nrm = 10; break; /* 0 -> on needs the maps: next start */
    case MI_AIR: g_set.air += dir; if (g_set.air < 0) g_set.air = 0; if (g_set.air > 10) g_set.air = 10; break;
    case MI_FLORA: g_set.flora += dir; if (g_set.flora < 0) g_set.flora = 0; if (g_set.flora > 10) g_set.flora = 10; break;
    case MI_GRASS: g_set.grass += dir; if (g_set.grass < 0) g_set.grass = 0; if (g_set.grass > 10) g_set.grass = 10; break;
    case MI_SKY: g_set.sky += dir; if (g_set.sky < 0) g_set.sky = 0; if (g_set.sky > 10) g_set.sky = 10; break;
    case MI_HEAD: g_set.head += dir; if (g_set.head < 0) g_set.head = 0; if (g_set.head > 10) g_set.head = 10; break;
    case MI_CLOSE: g_menu_open = 0; break;
    }
    g_menu_dirty = 1;
    settings_save();
}

/* one key of the open menu, from the keyboard, the pad or the test hook */
enum { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT, MK_CLOSE };
static void menu_key(int k)
{
    switch (k) {
    case MK_UP: g_menu_sel = (g_menu_sel + MENU_ITEMS - 1) % MENU_ITEMS; g_menu_dirty = 1; break;
    case MK_DOWN: g_menu_sel = (g_menu_sel + 1) % MENU_ITEMS; g_menu_dirty = 1; break;
    case MK_LEFT: menu_change(-1); break;
    case MK_RIGHT: menu_change(+1); break;
    case MK_CLOSE: g_menu_open = 0; break;
    }
}

/* Test hook for a replay (only with HTA_VK_CFG=1, which also loads <repo_root>/game/hta_vk.cfg: point
   repo_root at a copy, menu changes are saved there). HTA_VK_MENUTEST="<frame>:<keys>,...": after the
   frame has started press the menu keys U D L R (C closes); the menu is printed and saved as
   menu_<frame>.ppm. */
static void menu_test(uint32_t frame)
{
    const char *p = getenv("HTA_VK_CFG") ? getenv("HTA_VK_MENUTEST") : NULL;
    while (p && *p) {
        char *keys;
        uint32_t f = (uint32_t)strtoul(p, &keys, 10);
        if (*keys == ':') keys++;
        const char *end = strchr(keys, ',');
        if (!end) end = keys + strlen(keys);
        if (f == frame) {
            g_menu_open = 1;
            for (const char *k = keys; k < end; k++)
                menu_key(*k == 'U' ? MK_UP : *k == 'D' ? MK_DOWN : *k == 'L' ? MK_LEFT : *k == 'R' ? MK_RIGHT : MK_CLOSE);
            menu_render();
            char path[1100];
            snprintf(path, sizeof path, "%s/menu_%06u.ppm", g_outdir, frame);
            SDL_LockSurface(g_menu_surf);
            uint8_t *px = malloc((size_t)MENU_W * MENU_H * 4);
            for (int y = 0; y < MENU_H; y++) memcpy(px + (size_t)y * MENU_W * 4, (uint8_t *)g_menu_surf->pixels + y * g_menu_surf->pitch, MENU_W * 4);
            SDL_UnlockSurface(g_menu_surf);
            write_ppm(path, px, MENU_W, MENU_H);
            free(px);
            fprintf(stderr, "menutest: frame %u, keys %.*s, selected %d:", frame, (int)(end - keys), keys, g_menu_sel);
            for (int i = 0; i < MENU_ITEMS; i++) fprintf(stderr, " [%s]", g_menu_line[i]);
            fprintf(stderr, " -> rt=%d rt_shadow=%d\n", g_set.rt, g_set.rt_shadow);
            g_menu_open = 0;
        }
        p = *end ? end + 1 : NULL;
    }
}

static void present_frame(void)
{
    if (!g_swap || g_present_dirty) { g_present_dirty = 0; create_swapchain(); }
    uint32_t idx = 0;
    VkResult r = g_swap ? vkAcquireNextImageKHR(dev, g_swap, 2000000000ull, g_acquire_sem, VK_NULL_HANDLE, &idx) : VK_ERROR_OUT_OF_DATE_KHR;
    int have = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    ckpt(fcb, CK_PRESENT, (uint32_t)have);
    if (r == VK_TIMEOUT || r == VK_ERROR_DEVICE_LOST) {
        gpu_report("vkAcquireNextImageKHR", r);
        die("swapchain acquire failed: %s - aborting to protect the system", vk_failure(r));
    }
    if (have) {
        VkImage si = g_swap_img[idx];
        VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = si,
                                   .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
        vkCmdPipelineBarrier2(fcb, &di);
        VkClearColorValue black = {{0, 0, 0, 1}};
        VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(fcb, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
        /* the blit and the menu write the same pixels: after the clear, not alongside it */
        rt_barrier(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        float sx = (float)g_swap_w / bb_w, sy = (float)g_swap_h / bb_h, sc = sx < sy ? sx : sy;
        int32_t dw = (int32_t)(bb_w * sc), dh = (int32_t)(bb_h * sc), ox = ((int32_t)g_swap_w - dw) / 2, oy = ((int32_t)g_swap_h - dh) / 2;
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
        bl.dstOffsets[0] = (VkOffset3D){ox, oy, 0};
        bl.dstOffsets[1] = (VkOffset3D){ox + dw, oy + dh, 1};
        if (g_post) { /* DLSS output (plus post-processing and UI at output resolution) */
            bl.srcOffsets[1] = (VkOffset3D){(int32_t)g_final.w, (int32_t)g_final.h, 1};
            vkCmdBlitImage(fcb, g_final.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        } else if (g_set.upscaler == 1 && dw > (int32_t)bb_w && dh > 0) { /* FSR only when upscaling */
            /* FSR 1: EASU + RCAS straight to the output size, then a 1:1 copy into the window */
            ckpt(fcb, CK_FSR, 0);
            fsr_run((uint32_t)dw, (uint32_t)dh);
            bl.srcOffsets[1] = (VkOffset3D){dw, dh, 1};
            vkCmdBlitImage(fcb, g_fsr_out.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        } else {
            to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            bl.srcOffsets[1] = (VkOffset3D){(int32_t)bb_w, (int32_t)bb_h, 1};
            vkCmdBlitImage(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        }
        menu_draw(si);
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier2(fcb, &di);
    }
    ckpt(fcb, CK_FRAME_END, 0);
    CHECK(vkEndCommandBuffer(fcb));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    CHECK(vkCreateFence(dev, &fi, NULL, &f));
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = have ? 1 : 0, .pWaitSemaphores = &g_acquire_sem,
                        .pWaitDstStageMask = &ws, .commandBufferCount = 1, .pCommandBuffers = &fcb,
                        .signalSemaphoreCount = have ? 1 : 0, .pSignalSemaphores = &g_render_sem[idx]};
    CHECK(vkQueueSubmit(queue, 1, &sub, f));
    double tw = now_s();
    wait_frame_fence(f, "present_frame");
    g_t_gpu += now_s() - tw;
    g_f_gpu += now_s() - tw;
    vkDestroyFence(dev, f, NULL);
    if (have) {
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &g_render_sem[idx],
                               .swapchainCount = 1, .pSwapchains = &g_swap, .pImageIndices = &idx};
        VkResult pr = vkQueuePresentKHR(queue, &pi);
        if (pr == VK_ERROR_DEVICE_LOST) {
            gpu_report("vkQueuePresentKHR", pr);
            die("present failed: %s", vk_failure(pr));
        }
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) create_swapchain();
    } else {
        create_swapchain();
    }
    vkFreeCommandBuffers(dev, cpool, 1, &fcb);
    fcb = VK_NULL_HANDLE;
}

static void end_frame(uint32_t frame)
{
    if (!fcb) return;
    if (g_live) {
        end_pass();
        ensure_color();
        scene_end(); /* frame without post-processing (menus) */
        end_pass();
        to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (g_post) to_layout(fcb, &g_final, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        /* HTA_VK_SNAP=<n>: also save every n-th live frame to out/live_<frame>.ppm (no desktop capture needed) */
        buffer_t snap = {0};
        static int snap_every = -1;
        if (snap_every < 0) snap_every = getenv("HTA_VK_SNAP") ? atoi(getenv("HTA_VK_SNAP")) : 0;
        if (snap_every > 0 && frame % snap_every == 0) {
            snap = make_buffer((VkDeviceSize)bb_w * bb_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
            VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {bb_w, bb_h, 1}};
            vkCmdCopyImageToBuffer(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snap.buf, 1, &c);
        }
        present_frame(); /* waits for the frame's fence */
        rt_live_timing();
        if (g_set.fps_limit > 0) { /* simple frame limiter */
            static double next;
            double t = now_s(), period = 1.0 / g_set.fps_limit;
            if (next > t) { struct timespec ts = {0, (long)((next - t) * 1e9)}; nanosleep(&ts, NULL); }
            next = (next > t ? next : t) + period;
        }
        if (g_ring_hdr) __atomic_store_n(&g_ring_hdr->host_frame, frame, __ATOMIC_RELEASE);
        mouse_update(); /* menu closed by a menu item / pad, focus changes */
        /* test hook: HTA_VK_INPUT_SCRIPT="frame:type:a:b,..." injects input like the window would */
        static char *script;
        static int script_init;
        if (!script_init) { script_init = 1; if (getenv("HTA_VK_INPUT_SCRIPT")) script = strdup(getenv("HTA_VK_INPUT_SCRIPT")); }
        if (script) {
            char *q = script;
            while (*q) {
                unsigned f, t, a, b;
                if (sscanf(q, "%u:%u:%u:%u", &f, &t, &a, &b) == 4 && f == frame) in_push(t, a, b);
                char *c = strchr(q, ',');
                if (!c) break;
                q = c + 1;
            }
        }
        if (snap.buf) {
            char path[1024];
            const char *sd_ = getenv("HTA_VK_SNAPDIR"); /* another folder for the snapshots (tests on a full disk) */
            snprintf(path, sizeof path, "%s%s/live_%06u.ppm", sd_ ? sd_ : g_root, sd_ ? "" : "/out", frame);
            write_ppm(path, snap.map, bb_w, bb_h);
            free_buffer(&snap);
            if (g_post && g_final.img) { /* DLSS output (TRANSFER_SRC already) */
                VkCommandBuffer cb = begin_once();
                buffer_t o = make_buffer((VkDeviceSize)g_final.w * g_final.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
                VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {g_final.w, g_final.h, 1}};
                vkCmdCopyImageToBuffer(cb, g_final.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, o.buf, 1, &c);
                end_once(cb);
                uint8_t *px = o.map;
                for (size_t k = 0; k < (size_t)g_final.w * g_final.h; k++) { uint8_t t = px[k * 4]; px[k * 4] = px[k * 4 + 2]; px[k * 4 + 2] = t; }
                snprintf(path, sizeof path, "%s%s/live_%06u_dlss.ppm", sd_ ? sd_ : g_root, sd_ ? "" : "/out", frame);
                write_ppm(path, o.map, g_final.w, g_final.h);
                free_buffer(&o);
            }
            if (g_set.upscaler == 1 && g_fsr_out.img && g_fsr_out.w > bb_w) { /* also the upscaled output */
                VkCommandBuffer cb = begin_once();
                buffer_t o = make_buffer((VkDeviceSize)g_fsr_out.w * g_fsr_out.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
                VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {g_fsr_out.w, g_fsr_out.h, 1}};
                vkCmdCopyImageToBuffer(cb, g_fsr_out.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, o.buf, 1, &c);
                end_once(cb);
                uint8_t *px = o.map; /* RGBA -> BGRA for write_ppm */
                for (size_t k = 0; k < (size_t)g_fsr_out.w * g_fsr_out.h; k++) { uint8_t t = px[k * 4]; px[k * 4] = px[k * 4 + 2]; px[k * 4 + 2] = t; }
                snprintf(path, sizeof path, "%s%s/live_%06u_fsr.ppm", sd_ ? sd_ : g_root, sd_ ? "" : "/out", frame);
                write_ppm(path, o.map, g_fsr_out.w, g_fsr_out.h);
                free_buffer(&o);
            }
        }
        /* stats over the last 60 frames: real fps, worst frame, and where the time went */
        static uint32_t nframes;
        static double t_win, t_last, worst, cpu0;
        double t = now_s();
        if (t_last > 0) { double dt = t - t_last; if (dt > worst) worst = dt; hitch_report(frame, dt); }
        if (!t_win) { t_win = t; cpu0 = 0; }
        t_last = t;
        if (++nframes % 60 == 0) {
            double span = t - t_win;
            double cpu = span - g_t_gpu - g_t_idle;
            char rt[64] = "";
            if (g_rt_frames) snprintf(rt, sizeof rt, " | ray tracing %.2f ms/frame (GPU)", g_rt_ms / g_rt_frames);
            g_rt_ms = 0;
            g_rt_frames = 0;
            fprintf(stderr, "live: frame %u, %d draws | %.0f fps, worst %.1f ms | host cpu %.1f, gpu wait %.1f, waiting for game %.1f ms/frame%s\n",
                    frame, frame_draws, 60.0 / span, worst * 1000, cpu * 1000 / 60, g_t_gpu * 1000 / 60, g_t_idle * 1000 / 60, rt);
            fprintf(stderr, "      stream %.2f MB/frame; per frame: DEF_VB %.1f (%.2f MB), VB_UPDATE %.1f (%.2f MB), DEF_TEX %.1f, TEX_LEVEL %.1f (%.2f MB), DEF_IB %.1f\n",
                    g_win_bytes / 60 / 1e6, g_win_ops[ST_DEF_VB] / 60.0, g_win_opbytes[ST_DEF_VB] / 60 / 1e6, g_win_ops[ST_VB_UPDATE] / 60.0,
                    g_win_opbytes[ST_VB_UPDATE] / 60 / 1e6, g_win_ops[ST_DEF_TEX] / 60.0, g_win_ops[ST_TEX_LEVEL] / 60.0,
                    g_win_opbytes[ST_TEX_LEVEL] / 60 / 1e6, g_win_ops[ST_DEF_IB] / 60.0);
            g_win_bytes = 0; memset(g_win_ops, 0, sizeof g_win_ops); memset(g_win_opbytes, 0, sizeof g_win_opbytes);
            t_win = t; worst = 0; g_t_gpu = g_t_idle = 0; (void)cpu0;
        }
        return;
    }
    end_pass();
    ensure_color();
    scene_end(); /* HTA_VK_MVTEST / HTA_VK_RT on a frame without a HUD */
    int mvdump = g_mvdump.buf && g_mv_cleared;
    end_pass();
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    buffer_t fin = {0};
    if (g_post) { /* HTA_VK_DLSSTEST: the upscaled frame */
        to_layout(fcb, &g_final, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        fin = make_buffer((VkDeviceSize)g_final.w * g_final.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
        VkBufferImageCopy cf = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {g_final.w, g_final.h, 1}};
        vkCmdCopyImageToBuffer(fcb, g_final.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fin.buf, 1, &cf);
    }
    buffer_t rb = make_buffer((VkDeviceSize)bb_w * bb_h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {bb_w, bb_h, 1}};
    vkCmdCopyImageToBuffer(fcb, color.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buf, 1, &c);
    ckpt(fcb, CK_FRAME_END, 0);
    CHECK(vkEndCommandBuffer(fcb));
    submit_wait(fcb);
    vkFreeCommandBuffers(dev, cpool, 1, &fcb);
    rt_timing(frame);
    rt_debug_write(frame);
    rt_points_write(frame);
    rt_vis_write(frame);
    rt_mask_write(frame);
    rt_ao_write(frame);
    if (getenv("HTA_VK_DUMPRT")) {
        for (int i = 0; i < nobjs; i++) {
            obj_t *o = &objs[i];
            image_t *im = NULL;
            if (o->kind == 3 && o->is_rt && o->has_img) im = &o->img;
            if (o->kind == 7 && o->own.img && o->own.aspect == VK_IMAGE_ASPECT_COLOR_BIT) im = &o->own;
            if (!im || (im->fmt != VK_FORMAT_B8G8R8A8_UNORM && im->fmt != VK_FORMAT_R5G6B5_UNORM_PACK16)) continue;
            int px16 = im->fmt == VK_FORMAT_R5G6B5_UNORM_PACK16;
            VkCommandBuffer cb = begin_once();
            to_layout(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            buffer_t b2 = make_buffer((VkDeviceSize)im->w * im->h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);
            VkBufferImageCopy c2 = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {im->w, im->h, 1}};
            vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b2.buf, 1, &c2);
            to_layout(cb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            end_once(cb);
            char rp[1024];
            snprintf(rp, sizeof rp, "%s/rt_%06u_%s_%08x_%ux%u.ppm", g_outdir, frame, o->kind == 3 ? "tex" : "surf", o->id, im->w, im->h);
            if (px16) { /* expand R5G6B5 in place (buffer is 4 bytes/pixel, data uses the first half) */
                uint16_t *src = b2.map;
                uint8_t *dst = b2.map;
                for (int64_t k = (int64_t)im->w * im->h - 1; k >= 0; k--) {
                    uint16_t v = src[k];
                    dst[k * 4 + 2] = (v >> 11) << 3; dst[k * 4 + 1] = ((v >> 5) & 63) << 2; dst[k * 4 + 0] = (v & 31) << 3; dst[k * 4 + 3] = 255;
                }
            }
            write_ppm(rp, b2.map, im->w, im->h);
            free_buffer(&b2);
        }
    }
    char path[1024];
    if (mvdump) { /* motion vectors as colour: 128 = still, 8 levels per pixel of motion; red x, green y */
        uint8_t *px = malloc((size_t)bb_w * bb_h * 4);
        const uint16_t *h = g_mvdump.map;
        for (size_t k = 0; k < (size_t)bb_w * bb_h; k++) {
            for (int c = 0; c < 2; c++) {
                uint16_t v = h[k * 2 + c];
                int e = (v >> 10) & 31, m = v & 1023;
                float f = e == 0 ? m / 16777216.0f : ldexpf(1.0f + m / 1024.0f, e - 15);
                if (v & 0x8000) f = -f;
                float q = 128.0f + f * 8.0f;
                px[k * 4 + 2 - c] = q < 0 ? 0 : q > 255 ? 255 : (uint8_t)q; /* BGRA: R at 2, G at 1 */
            }
            px[k * 4] = 128; px[k * 4 + 3] = 255;
        }
        snprintf(path, sizeof path, "%s/mv_%06u.ppm", g_outdir, frame);
        write_ppm(path, px, bb_w, bb_h);
        free(px);
    }
    if (fin.buf) {
        uint8_t *px = fin.map; /* RGBA -> BGRA */
        for (size_t k = 0; k < (size_t)g_final.w * g_final.h; k++) { uint8_t t = px[k * 4]; px[k * 4] = px[k * 4 + 2]; px[k * 4 + 2] = t; }
        snprintf(path, sizeof path, "%s/dlss_%06u.ppm", g_outdir, frame);
        write_ppm(path, fin.map, g_final.w, g_final.h);
        free_buffer(&fin);
    }
    snprintf(path, sizeof path, "%s/vk_frame_%06u.ppm", g_outdir, frame);
    static uint32_t out_from = ~0u;
    if (out_from == ~0u) out_from = getenv("HTA_VK_OUTFROM") ? (uint32_t)atoi(getenv("HTA_VK_OUTFROM")) : 0; /* write only frames from this number on */
    if (frame >= out_from) write_ppm(path, rb.map, bb_w, bb_h);
    free_buffer(&rb);
    fcb = VK_NULL_HANDLE;
    fprintf(stderr, "frame %u: drawn %d, skipped: fixed-function %d, render-target %d, other %d -> %s\n", frame, frame_draws,
            frame_skipped_ffp, frame_skipped_rt, frame_skipped_other, path);
}

/* ---------- look effects (docs/LOOK_PLAN.md): L1 relief from normal maps ---------- */
/* relief 0..10: the setting, overridden by HTA_VK_NRM (tests); 0 = off (the original shaders and pipelines are used) */
static int look_nrm_level(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_NRM") ? atoi(getenv("HTA_VK_NRM")) : -1;
    int v = env >= 0 ? env : g_set.nrm;
    return v < 0 ? 0 : v > 10 ? 10 : v;
}

/* headlights 0..10: the setting, overridden by HTA_VK_HEAD (tests) */
static int look_head_level(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_HEAD") ? atoi(getenv("HTA_VK_HEAD")) : -1;
    int v = env >= 0 ? env : g_set.head;
    return v < 0 ? 0 : v > 10 ? 10 : v;
}
/* sky 0..10: the setting, overridden by HTA_VK_SKY (tests) */
static int look_sky_level(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_SKY") ? atoi(getenv("HTA_VK_SKY")) : -1;
    int v = env >= 0 ? env : g_set.sky;
    return v < 0 ? 0 : v > 10 ? 10 : v;
}
/* grass 0..10: the setting, overridden by HTA_VK_GRASS (tests) */
static int look_grass_level(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_GRASS") ? atoi(getenv("HTA_VK_GRASS")) : -1;
    int v = env >= 0 ? env : g_set.grass;
    return v < 0 ? 0 : v > 10 ? 10 : v;
}
/* added bushes and trees 0..10: the setting, overridden by HTA_VK_FLORA (tests) */
static int look_flora_level(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_FLORA") ? atoi(getenv("HTA_VK_FLORA")) : -1;
    int v = env >= 0 ? env : g_set.flora;
    return v < 0 ? 0 : v > 10 ? 10 : v;
}
/* dust, leaves, motes, birds 0..10: the setting, overridden by HTA_VK_AIR (tests) */
static int look_air_level(void)
{
    static int env = -2;
    if (env == -2) env = getenv("HTA_VK_AIR") ? atoi(getenv("HTA_VK_AIR")) : -1;
    int v = env >= 0 ? env : g_set.air;
    return v < 0 ? 0 : v > 10 ? 10 : v;
}
static int look_any(void) { return look_air_level() || look_flora_level() || look_nrm_level() || look_head_level() || look_sky_level() || look_grass_level(); }

static float g_look_head_on; /* 0..1: how much the headlights are lit (fades with the sun) */
static float smoothstep_f(float a, float b, float x) { float t = (x - a) / (b - a); t = t < 0 ? 0 : t > 1 ? 1 : t; return t * t * (3 - 2 * t); }
static buffer_t g_look_ubo;
static uint32_t g_look_seq;
static unsigned g_look_draws, g_look_variants, g_look_built;

/* the relief variant of a cached pixel shader for texcoord set tc: patched translated GLSL, compiled once and kept next to
   the others (out/shadercache/<ps>_n<tc>.spv); remade when look_relief.glsl or look_variant.py is newer. 1 = file is there */
static int relief_spv(const char *sbase, int tc, char *spv, size_t spvn)
{
    char dir[1024], frag[1300], cmd[4096], dep[1100];
    snprintf(dir, sizeof dir, "%s/out/shadercache", g_root);
    snprintf(spv, spvn, "%s/%s_n%d.spv", dir, sbase, tc);
    snprintf(frag, sizeof frag, "%s/%s_n%d.frag", dir, sbase, tc);
    struct stat a, b;
    int fresh = stat(spv, &a) == 0;
    const char *deps[2] = {"vk/host/look_relief.glsl", "tools/look_variant.py"};
    for (int i = 0; i < 2 && fresh; i++) {
        snprintf(dep, sizeof dep, "%s/%s", g_root, deps[i]);
        if (stat(dep, &b) == 0 && b.st_mtime > a.st_mtime) fresh = 0;
    }
    if (fresh) return 1;
    double t0 = now_s();
    snprintf(cmd, sizeof cmd, "python3 %s/tools/look_variant.py %s/%s.frag %d %s && glslc --target-env=vulkan1.3 -O -I %s/vk/host -o %s %s",
             g_root, dir, sbase, tc, frag, g_root, spv, frag);
    int ok = system(cmd) == 0;
    g_look_built++;
    if (!ok) fprintf(stderr, "relief variant %s/%d failed\n", sbase, tc);
    g_t_shader += now_s() - t0;
    return ok;
}

/* all texcoord sets a translated pixel shader reads its samplers with (the .meta lines "atc <stage> <set>") */
static unsigned relief_sets(const char *sbase)
{
    char path[1300];
    snprintf(path, sizeof path, "%s/out/shadercache/%s.meta", g_root, sbase);
    size_t n;
    char *meta = read_file(path, &n);
    unsigned m = 0;
    if (!meta) return 0;
    for (char *line = strtok(meta, "\n"); line; line = strtok(NULL, "\n")) {
        int st, tc;
        if (sscanf(line, "atc %d %d", &st, &tc) == 2 && tc >= 0 && tc < 8) m |= 1u << tc;
    }
    free(meta);
    return m;
}

/* Make the variant files of every cached pixel shader up front (startup, or when a shader is first defined), so that
   no draw has to wait for glslc. */
static void relief_prebuild(const char *sbase)
{
    unsigned m = relief_sets(sbase);
    char spv[1300];
    for (int tc = 0; tc < 8; tc++)
        if (m & (1u << tc)) relief_spv(sbase, tc, spv, sizeof spv);
}

static void relief_prebuild_all(void)
{
    if (!look_nrm_level()) return;
    char dir[1024];
    snprintf(dir, sizeof dir, "%s/out/shadercache", g_root);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    double t0 = now_s();
    unsigned before = g_look_built;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (strncmp(e->d_name, "ps_", 3) || l < 12 || strcmp(e->d_name + l - 8, "_r2.meta")) continue;
        char base[64];
        snprintf(base, sizeof base, "%.*s", (int)(l - 5), e->d_name);
        relief_prebuild(base);
    }
    closedir(d);
    fprintf(stderr, "look: relief shader variants checked at startup in %.0f ms (%u built)\n", (now_s() - t0) * 1000, g_look_built - before);
}

static VkShaderModule ps_relief_variant(obj_t *ps, int tc)
{
    if (ps->mod_n[tc]) return ps->mod_n[tc];
    if (ps->mod_n_fail[tc] || !ps->sbase[0]) return VK_NULL_HANDLE;
    char spv[1300];
    if (!relief_spv(ps->sbase, tc, spv, sizeof spv)) { ps->mod_n_fail[tc] = 1; return VK_NULL_HANDLE; }
    size_t sn;
    uint32_t *code = read_file(spv, &sn);
    if (!code) { ps->mod_n_fail[tc] = 1; return VK_NULL_HANDLE; }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sn, .pCode = code};
    CHECK(vkCreateShaderModule(dev, &ci, NULL, &ps->mod_n[tc]));
    free(code);
    g_look_variants++;
    return ps->mod_n[tc];
}

/* L2: the player's vehicle. Draws with a vehicle texture (hdtex.c knows the class from the file name) have their
   world-view matrix in the WVP constants: Mv = WVP * inverse(projection), rows = local axes and origin in view space.
   Every such part is remembered with the bounding box of its vertices (local space); look_update picks the vehicle the
   camera follows (the part whose origin is nearest the lower middle of the screen), joins the parts around it and
   measures the whole in the frame of its biggest part. */
#define VEH_NS 48
typedef struct { float mv[16], bmin[3], bmax[3]; uint32_t count; int has_bb; int ns; float smp[VEH_NS][3]; } veh_part;
#define VEH_MAX 384
static veh_part g_vp[VEH_MAX];
static int g_nvp;
static uint32_t g_veh_seq;
static struct { uint32_t vb, off, base, minv, nv; float bmin[3], bmax[3]; int ok; int ns; float smp[VEH_NS][3]; } g_bbc[1024];

/* bounding box of the draw's positions (float3 / float4 element, usage POSITION): cached */
static int veh_bbox(const obj_t *decl, int indexed, int32_t base, uint32_t start, uint32_t count, uint32_t min_index, uint32_t num_vertices, float *bmin, float *bmax, int *ns, float (*smp)[3])
{
    int e;
    for (e = 0; e < decl->ndecl; e++)
        if (decl->decl[e][6] == 0 && decl->decl[e][7] == 0) break;
    if (e == decl->ndecl) return 0;
    const uint8_t *el = decl->decl[e];
    uint32_t stream = el[0] | el[1] << 8, off = el[2] | el[3] << 8;
    if (stream >= 16 || (el[4] != 2 && el[4] != 3)) return 0;
    obj_t *vb = get_obj(stream_vb[stream], 1, 0);
    uint32_t stride = stream_stride[stream];
    if (!vb || !vb->cpu || stride < 12) return 0;
    uint32_t v0 = indexed ? (uint32_t)base + min_index : start, nv = indexed ? num_vertices : count;
    if (!nv) return 0;
    uint32_t key = (stream_vb[stream] * 31u + v0 * 7u + nv + stream_off[stream]) & 1023;
    if (g_bbc[key].ok && g_bbc[key].vb == stream_vb[stream] && g_bbc[key].off == stream_off[stream] && g_bbc[key].base == v0 && g_bbc[key].nv == nv) {
        memcpy(bmin, g_bbc[key].bmin, 12);
        memcpy(bmax, g_bbc[key].bmax, 12);
        *ns = g_bbc[key].ns;
        memcpy(smp, g_bbc[key].smp, sizeof g_bbc[key].smp);
        return 1;
    }
    for (int i = 0; i < 3; i++) { bmin[i] = 1e30f; bmax[i] = -1e30f; }
    *ns = 0;
    uint32_t sstep = nv / VEH_NS + 1;
    for (uint32_t i = 0; i < nv; i++) {
        uint64_t at = (uint64_t)stream_off[stream] + (uint64_t)(v0 + i) * stride + off;
        if (at + 12 > vb->cpu_cap || at + 12 > vb->size) break;
        float f[3];
        memcpy(f, vb->cpu + at, 12);
        for (int k = 0; k < 3; k++) {
            if (!(fabsf(f[k]) < 1e5f)) goto bad;
            if (f[k] < bmin[k]) bmin[k] = f[k];
            if (f[k] > bmax[k]) bmax[k] = f[k];
        }
        if (i % sstep == 0 && *ns < VEH_NS) { memcpy(smp[*ns], f, 12); (*ns)++; }
    }
    if (!(bmin[0] <= bmax[0])) return 0;
    g_bbc[key].vb = stream_vb[stream]; g_bbc[key].off = stream_off[stream]; g_bbc[key].base = v0; g_bbc[key].nv = nv; g_bbc[key].ok = 1;
    memcpy(g_bbc[key].bmin, bmin, 12);
    memcpy(g_bbc[key].bmax, bmax, 12);
    g_bbc[key].ns = *ns;
    memcpy(g_bbc[key].smp, smp, sizeof g_bbc[key].smp);
    return 1;
bad:
    return 0;
}

static void veh_observe(uint32_t count, const obj_t *vs, const obj_t *decl, int indexed, int32_t base, uint32_t start, uint32_t min_index, uint32_t num_vertices)
{
    if (g_veh_seq != g_frame_seq) { g_veh_seq = g_frame_seq; g_nvp = 0; }
    if (g_nvp >= VEH_MAX || count < 60 || vs->ncon < 4 || g_cam_proj[0] == 0 || g_cam_proj[5] == 0) return;
    float proj_inv[16], wvp[16], mv[16];
    if (!mat4_inv(g_cam_proj, proj_inv)) return;
    /* the layout of the constants (columns or rows) differs between shaders: the right one gives an affine matrix */
    int ok = 0;
    for (int col = 1; col >= 0 && !ok; col--) {
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) wvp[r * 4 + c] = col ? vsc[c][r] : vsc[r][c];
        mat4_mul(wvp, proj_inv, mv);
        ok = fabsf(mv[15] - 1.0f) < 0.02f && fabsf(mv[3]) < 0.02f && fabsf(mv[7]) < 0.02f && fabsf(mv[11]) < 0.02f;
    }
    if (!ok) return;
    float d = sqrtf(mv[12] * mv[12] + mv[13] * mv[13] + mv[14] * mv[14]);
    if (mv[14] < 0.5f || d > LOOK_OTHER_SEEN) return;
    if (getenv("HTA_VK_VEHPROBE") && g_last_frame % 40 == 0) fprintf(stderr, "vehprobe: frame %u tex %08x cls %d %s count %u dist %.1f z %.1f\n", g_last_frame, cur_tex[0], hd_tex_class(cur_tex[0]), hd_tex_name(cur_tex[0]) ? hd_tex_name(cur_tex[0]) : "-", count, d, mv[14]);
    veh_part *vp_ = &g_vp[g_nvp++];
    memcpy(vp_->mv, mv, sizeof mv);
    vp_->count = count;
    vp_->has_bb = veh_bbox(decl, indexed, base, start, count, min_index, num_vertices, vp_->bmin, vp_->bmax, &vp_->ns, vp_->smp);
}

/* The player's vehicle this frame: origin, unit axes (view space) of the body, extents along them (from the origin).
   The models are built with local x = side, y = up, z = forward, so the heading needs no guessing (checked live: standing with
   the camera going round, driving, and turning). */
typedef struct { int valid; float org[3], ax[3][3], lo[3], hi[3]; } veh_t;
static veh_t g_veh;
static float veh_dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void veh_axis(const float *m, int k, float *o) /* row vectors: row k of the matrix is where local axis k points */
{
    float l = sqrtf(veh_dot(m + 4 * k, m + 4 * k));
    for (int c = 0; c < 3; c++) o[c] = m[4 * k + c] / (l > 1e-6f ? l : 1.0f);
}
static void veh_grow(veh_t *v, const veh_part *p)
{
    for (int corner = 0; corner < 8; corner++) { /* corners of the part's local box -> view space -> the body's frame */
        float lc[3] = {corner & 1 ? p->bmax[0] : p->bmin[0], corner & 2 ? p->bmax[1] : p->bmin[1], corner & 4 ? p->bmax[2] : p->bmin[2]}, pv[3];
        for (int c = 0; c < 3; c++) pv[c] = lc[0] * p->mv[c] + lc[1] * p->mv[4 + c] + lc[2] * p->mv[8 + c] + p->mv[12 + c] - v->org[c];
        for (int k = 0; k < 3; k++) {
            float t = veh_dot(pv, v->ax[k]);
            if (t < v->lo[k]) v->lo[k] = t;
            if (t > v->hi[k]) v->hi[k] = t;
        }
    }
}
static void veh_pick(const float *up)
{
    static float zlast; /* how far away the camera keeps the player's vehicle */
    memset(&g_veh, 0, sizeof g_veh);
    int best = -1, body = -1;
    float bs = 1e30f;
    uint32_t bc = 0;
    /* The camera goes round the player's vehicle: the origin of its body stays on the middle line of the view, whatever else drives
       past. Only upright parts (turrets, wheels and effects are turned about). */
    for (int i = 0; i < g_nvp; i++) {
        const float *m = g_vp[i].mv;
        float y[3];
        veh_axis(m, 1, y);
        if (!g_vp[i].has_bb || g_vp[i].count < 100 || veh_dot(y, up) < 0.6f || fabsf(m[12]) > 2.0f || m[14] > 40.0f) continue;
        float sc = fabsf(m[12]) + 0.03f * m[14] + (zlast > 0 ? 0.15f * fabsf(m[14] - zlast) : 0);
        if (sc < bs) { bs = sc; best = i; }
    }
    if (best < 0) { zlast = 0; return; }
    if (getenv("HTA_VK_HEAD_OTHER")) { /* test aid: the nearest other vehicle instead of the player's */
        const float *po = g_vp[best].mv + 12;
        float bs2 = 1e30f;
        int b2 = -1;
        for (int i = 0; i < g_nvp; i++) {
            const float *m = g_vp[i].mv;
            float dx = m[12] - po[0], dy = m[13] - po[1], dz = m[14] - po[2];
            if (dx * dx + dy * dy + dz * dz < 15.0f * 15.0f || g_vp[i].count < 100 || !g_vp[i].has_bb) continue;
            if (m[14] < bs2) { bs2 = m[14]; b2 = i; }
        }
        if (b2 < 0) return;
        best = b2;
    }
    zlast = zlast > 0 ? zlast + 0.2f * (g_vp[best].mv[14] - zlast) : g_vp[best].mv[14];
    float fz[3], fy[3];
    veh_axis(g_vp[best].mv, 2, fz);
    veh_axis(g_vp[best].mv, 1, fy);
    const float *o = g_vp[best].mv + 12;
#define VEH_NEAR(m, r) ((m[12] - o[0]) * (m[12] - o[0]) + (m[13] - o[1]) * (m[13] - o[1]) + (m[14] - o[2]) * (m[14] - o[2]) < (r) * (r))
    int same[VEH_MAX];
    for (int i = 0; i < g_nvp; i++) { /* the parts that sit on the same frame: cab, bed, load */
        const float *m = g_vp[i].mv;
        float z[3], y[3];
        veh_axis(m, 2, z);
        veh_axis(m, 1, y);
        same[i] = g_vp[i].has_bb && VEH_NEAR(m, 8.0f) && veh_dot(z, fz) > 0.995f && veh_dot(y, fy) > 0.995f;
        if (same[i] && VEH_NEAR(m, 0.6f) && g_vp[i].count > bc) { bc = g_vp[i].count; body = i; }
    }
    if (body < 0) return;
    g_veh.valid = 1;
    for (int k = 0; k < 3; k++) {
        veh_axis(g_vp[body].mv, k, g_veh.ax[k]);
        g_veh.lo[k] = 1e30f; g_veh.hi[k] = -1e30f;
    }
    memcpy(g_veh.org, g_vp[body].mv + 12, 12);
    for (int i = 0; i < g_nvp; i++) if (same[i]) veh_grow(&g_veh, &g_vp[i]);
    float lo[3], hi[3];
    memcpy(lo, g_veh.lo, 12); memcpy(hi, g_veh.hi, 12);
    for (int i = 0; i < g_nvp; i++) { /* wheels, turret: turned about, but their origin is on the vehicle */
        if (same[i] || !g_vp[i].has_bb) continue;
        float r[3] = {g_vp[i].mv[12] - g_veh.org[0], g_vp[i].mv[13] - g_veh.org[1], g_vp[i].mv[14] - g_veh.org[2]};
        int in = 1;
        for (int k = 0; k < 3; k++) { float t = veh_dot(r, g_veh.ax[k]); if (t < lo[k] - 0.7f || t > hi[k] + 0.7f) in = 0; }
        if (in) veh_grow(&g_veh, &g_vp[i]);
    }
}

/* The other vehicles: parts that sit on the same frame, followed from frame to frame in the world. The game draws the shine of their
   lamps but no light; whoever has been driving lately gets a cone. */
typedef struct { int used; uint32_t seen, moved; int drove; float pos[3], anchor[3], lamp[3], fw[3], half, ramp; } track_t;
static track_t g_track[48];
static void to_world(const float *v, int point, float *w)
{
    for (int j = 0; j < 3; j++) { w[j] = 0; for (int c = 0; c < 3; c++) w[j] += (v[c] - (point ? g_cam_view[12 + c] : 0)) * g_cam_view[j * 4 + c]; }
}
static float dist2(const float *a, const float *b) { float d[3] = {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; return veh_dot(d, d); }
static void veh_others(look_params *p, const float *up, const veh_t *own, float on)
{
    static int force = -1;
    if (force < 0) force = getenv("HTA_VK_OTHERS_FORCE") != NULL; /* test aid: standing vehicles too */
    char taken[VEH_MAX] = {0};
    for (;;) {
        int body = -1;
        for (int i = 0; i < g_nvp; i++) {
            float y[3];
            if (taken[i] || !g_vp[i].has_bb || g_vp[i].count < 100) continue;
            veh_axis(g_vp[i].mv, 1, y);
            if (veh_dot(y, up) > 0.5f && (body < 0 || g_vp[i].count > g_vp[body].count)) body = i;
        }
        if (body < 0) break;
        veh_t v;
        memset(&v, 0, sizeof v);
        for (int k = 0; k < 3; k++) { veh_axis(g_vp[body].mv, k, v.ax[k]); v.lo[k] = 1e30f; v.hi[k] = -1e30f; }
        memcpy(v.org, g_vp[body].mv + 12, 12);
        for (int i = 0; i < g_nvp; i++) {
            if (taken[i] || dist2(g_vp[i].mv + 12, v.org) > 25.0f) continue;
            float y[3], z[3];
            veh_axis(g_vp[i].mv, 1, y); veh_axis(g_vp[i].mv, 2, z);
            if (i != body && (!g_vp[i].has_bb || veh_dot(y, v.ax[1]) < 0.995f || veh_dot(z, v.ax[2]) < 0.995f)) continue;
            taken[i] = 1;
            veh_grow(&v, &g_vp[i]);
        }
        float len = v.hi[2] - v.lo[2], wid = v.hi[0] - v.lo[0];
        if (len < 1.8f || len > 16.0f || wid < 1.0f || wid > 7.0f) continue; /* a wheel, a gun, a piece */
        if (own) { /* the player's own parts */
            float rel[3] = {v.org[0] - own->org[0], v.org[1] - own->org[1], v.org[2] - own->org[2]};
            int in = 1;
            for (int k = 0; k < 3; k++) { float t = veh_dot(rel, own->ax[k]); if (t < own->lo[k] - 0.7f || t > own->hi[k] + 0.7f) in = 0; }
            if (in) continue;
        }
        float w[3], lamp[3];
        to_world(v.org, 1, w);
        track_t *t = NULL, *spare = NULL;
        float best = 16.0f;
        for (int i = 0; i < 48; i++) {
            track_t *q = &g_track[i];
            if (q->used && g_frame_seq - q->seen > 600) q->used = 0; /* long gone */
            if (!q->used) { if (!spare) spare = q; continue; }
            if (q->seen == g_frame_seq) continue;
            float d2 = dist2(q->pos, w);
            if (d2 < best) { best = d2; t = q; }
        }
        if (!t) {
            if (!spare) continue;
            t = spare;
            memset(t, 0, sizeof *t);
            t->used = 1;
            memcpy(t->anchor, w, 12);
        }
        t->seen = g_frame_seq;
        memcpy(t->pos, w, 12);
        if (dist2(w, t->anchor) > 1.5f * 1.5f) { memcpy(t->anchor, w, 12); t->moved = g_frame_seq; t->drove = 1; }
        float high = v.hi[1] - v.lo[1], lift = high * 0.4f < LOOK_HEAD_HEIGHT ? high * 0.4f : LOOK_HEAD_HEIGHT;
        for (int c = 0; c < 3; c++)
            lamp[c] = v.org[c] + v.ax[2][c] * (v.hi[2] - 0.1f) + v.ax[1][c] * (v.lo[1] + lift) + v.ax[0][c] * 0.5f * (v.lo[0] + v.hi[0]);
        to_world(lamp, 1, t->lamp);
        to_world(v.ax[2], 0, t->fw);
        t->half = LOOK_HEAD_SIDE * wid;
    }
    /* the nearest ones that are lit */
    int n = 0;
    float far_[LOOK_OTHERS];
    for (int i = 0; i < 48; i++) {
        track_t *t = &g_track[i];
        if (!t->used) continue;
        int lit = t->seen == g_frame_seq && (force || (t->drove && g_frame_seq - t->moved < LOOK_OTHER_IDLE));
        t->ramp += lit ? 1.0f / LOOK_HEAD_FADE_FRAMES : -1.0f / LOOK_HEAD_FADE_FRAMES;
        t->ramp = t->ramp < 0 ? 0 : t->ramp > 1 ? 1 : t->ramp;
        if (t->ramp <= 0) continue;
        float pv[3], dv[3], d2 = 0;
        for (int c = 0; c < 3; c++) {
            pv[c] = g_cam_view[12 + c]; dv[c] = 0;
            for (int j = 0; j < 3; j++) { pv[c] += t->lamp[j] * g_cam_view[j * 4 + c]; dv[c] += t->fw[j] * g_cam_view[j * 4 + c]; }
            d2 += pv[c] * pv[c];
        }
        int at = n < LOOK_OTHERS ? n : -1;
        if (at < 0) { int w = 0; for (int k = 1; k < LOOK_OTHERS; k++) if (far_[k] > far_[w]) w = k; if (d2 < far_[w]) at = w; }
        else n++;
        if (at < 0) continue;
        far_[at] = d2;
        float fade = 1.0f - smoothstep_f(0.7f * LOOK_OTHER_SEEN, LOOK_OTHER_SEEN, sqrtf(d2));
        for (int c = 0; c < 3; c++) { p->opos[at][c] = pv[c]; p->odir[at][c] = dv[c] * cosf(LOOK_HEAD_PITCH) - up[c] * sinf(LOOK_HEAD_PITCH); }
        p->opos[at][3] = LOOK_HEAD_GAIN * look_head_level() / 5.0f * on * t->ramp * fade;
        p->odir[at][3] = t->half;
    }
    p->onum[0] = (float)n;
    if (getenv("HTA_VK_HEADLOG") && (!g_live || g_last_frame % 90 == 0)) {
        int tr = 0, dr = 0;
        for (int i = 0; i < 48; i++) if (g_track[i].used) { tr++; dr += g_track[i].drove; }
        fprintf(stderr, "others: frame %u parts %d followed %d drove %d lit %d", g_last_frame, g_nvp, tr, dr, n);
        for (int i = 0; i < n; i++) fprintf(stderr, " [%.1f %.1f %.1f dir %.2f %.2f %.2f i %.2f]", p->opos[i][0], p->opos[i][1], p->opos[i][2], p->odir[i][0], p->odir[i][1], p->odir[i][2], p->opos[i][3]);
        fprintf(stderr, "\n");
    }
}

/* fill the parameter block for this frame, once; the camera is the game's own */
static int look_update(void)
{
    if (g_look_seq == g_frame_seq + 1) return 1;
    if (g_cam_proj[0] == 0 || g_cam_proj[5] == 0 || !bb_w || !bb_h) return 0;
    if (!g_look_ubo.buf) g_look_ubo = make_buffer(sizeof(look_params), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1);
    look_params *p = &g_look;
    memset(p, 0, sizeof *p);
    p->proj0[0] = g_cam_proj[0]; p->proj0[1] = g_cam_proj[5]; p->proj0[2] = g_cam_proj[8]; p->proj0[3] = g_cam_proj[9];
    p->proj1[0] = g_cam_proj[10]; p->proj1[1] = g_cam_proj[14]; p->proj1[2] = (float)bb_w; p->proj1[3] = (float)bb_h;
    float to_sun[3] = {0, 1, 0}, v[3];
    if (g_rt_sun_valid) { for (int i = 0; i < 3; i++) to_sun[i] = -g_rt_sun[i]; }
    rt_dir_view(to_sun, v);
    memcpy(p->sun, v, sizeof v);
    p->sun[3] = rt_day();
    if (getenv("HTA_VK_SKY_SUN")) { /* test aid: the sun ahead and high, full day */
        float sv_[3] = {0.12f, 0.22f, 0.97f}, l_ = sqrtf(sv_[0] * sv_[0] + sv_[1] * sv_[1] + sv_[2] * sv_[2]);
        for (int c = 0; c < 3; c++) p->sun[c] = sv_[c] / l_;
        p->sun[3] = 1.0f;
    }
    p->grass[0] = look_grass_level() / 5.0f;
    p->grass[1] = LOOK_GRASS_SIZE;
    p->grass[2] = (float)(g_frame_seq % 400000) / 60.0f;
    p->grass[3] = getenv("HTA_VK_GRASSFAR") ? (float)atof(getenv("HTA_VK_GRASSFAR")) : LOOK_GRASS_FAR;
    for (int c = 0; c < 3; c++) p->cam[c] = g_cam_view[12 + c];
    p->sky[0] = look_sky_level() / 5.0f;
    p->sky[1] = LOOK_SKY_COVER;
    p->sky[2] = (float)(g_frame_seq % 400000) / 60.0f;
    p->sky[3] = LOOK_SKY_CLOUD;
    for (int j = 0; j < 3; j++) for (int c = 0; c < 3; c++) p->wrot[j][c] = g_cam_view[j * 4 + c];
    float up[3] = {0, 1, 0};
    rt_dir_view(up, v);
    memcpy(p->up, v, sizeof v);
    p->up[3] = LOOK_FADE_RANGE;
    static float hand = 2;
    if (hand == 2) hand = getenv("HTA_VK_NRM_FLIP") ? -1.0f : 1.0f;
    p->nrm[0] = look_nrm_level() / 5.0f * LOOK_NRM_GAIN;
    p->nrm[1] = LOOK_NRM_AMBIENT; p->nrm[2] = LOOK_NRM_SUN; p->nrm[3] = LOOK_NRM_SKY;
    p->nrm2[0] = LOOK_NRM_MIN; p->nrm2[1] = LOOK_NRM_MAX; p->nrm2[2] = hand;
    /* L2: two cones from the camera's horizontal heading; the light fades in and out with the sun (no game data, see LOOK_PLAN) */
    {
        static float ramp;
        static uint32_t ramp_seq;
        float want = (g_day >= 0 && look_head_level()) ? 1.0f - smoothstep_f(0.15f, 0.85f, g_day) : 0.0f;
        if (look_head_level() && getenv("HTA_VK_HEAD_FORCE")) want = 1.0f; /* test aid: lamps on in daylight */
        if (ramp_seq + 1 != g_frame_seq) ramp = want; /* after a break: no fade from an old state */
        ramp_seq = g_frame_seq;
        float step_ = 1.0f / LOOK_HEAD_FADE_FRAMES;
        ramp += ramp < want ? (want - ramp < step_ ? want - ramp : step_) : -(ramp - want < step_ ? ramp - want : step_);
        g_look_head_on = ramp;
        p->head[0] = LOOK_HEAD_GAIN * look_head_level() / 5.0f * ramp;
        p->head[1] = ramp * (0.4f + 0.12f * look_head_level());
        p->head[2] = LOOK_HEAD_RANGE;
        p->head[3] = LOOK_HEAD_VEIL * ramp * look_head_level() / 5.0f;
        p->head_col[0] = 1.0f; p->head_col[1] = 0.93f; p->head_col[2] = 0.78f;
        veh_pick(v);
        if (getenv("HTA_VK_HEADLOG") && g_veh.valid)
            fprintf(stderr, "head: frame %u parts %d org (%.1f %.1f %.1f) ax0 (%.2f %.2f %.2f) ax1 (%.2f %.2f %.2f) ax2 (%.2f %.2f %.2f) ext x %.1f..%.1f y %.1f..%.1f z %.1f..%.1f\n", g_last_frame, g_nvp,
                    g_veh.org[0], g_veh.org[1], g_veh.org[2], g_veh.ax[0][0], g_veh.ax[0][1], g_veh.ax[0][2], g_veh.ax[1][0], g_veh.ax[1][1], g_veh.ax[1][2],
                    g_veh.ax[2][0], g_veh.ax[2][1], g_veh.ax[2][2], g_veh.lo[0], g_veh.hi[0], g_veh.lo[1], g_veh.hi[1], g_veh.lo[2], g_veh.hi[2]);
        static veh_t keep;
        static uint32_t keep_seq;
        static float wprev[3], along; /* log: how well the way the vehicle moves agrees with its heading */
        if (g_veh.valid) {
            keep = g_veh;
            float wpos[3], dw[3], f = 0;
            for (int j = 0; j < 3; j++) {
                wpos[j] = 0;
                for (int c = 0; c < 3; c++) wpos[j] += (g_veh.org[c] - g_cam_view[12 + c]) * g_cam_view[j * 4 + c];
                dw[j] = keep_seq + 1 == g_frame_seq ? wpos[j] - wprev[j] : 0;
                for (int c = 0; c < 3; c++) f += dw[j] * g_veh.ax[2][c] * g_cam_view[j * 4 + c];
            }
            float l = sqrtf(veh_dot(dw, dw));
            if (l > 0.03f && l < 8.0f) along += 0.1f * (f / l - along);
            memcpy(wprev, wpos, sizeof wprev);
            keep_seq = g_frame_seq;
        }
        float conf = 0.0f, fw[3] = {0, 0, 1}, upv[3] = {0, 1, 0}, side[3] = {1, 0, 0};
        float org[3] = {0, 0, 0}, len_hi = 0, up_lo = 0, sd_lo = 0, sd_hi = 0;
        if (keep_seq && g_frame_seq - keep_seq < 8) {
            const veh_t *vh = &keep;
            conf = 1.0f;
            memcpy(side, vh->ax[0], 12); memcpy(upv, vh->ax[1], 12); memcpy(fw, vh->ax[2], 12); memcpy(org, vh->org, 12);
            len_hi = vh->hi[2]; up_lo = vh->lo[1]; sd_lo = vh->lo[0]; sd_hi = vh->hi[0];
            /* the box the lamps never light */
            for (int c = 0; c < 3; c++) p->vcen[c] = vh->org[c];
            for (int k = 0; k < 3; k++) {
                float mid = 0.5f * (vh->lo[k] + vh->hi[k]);
                for (int c = 0; c < 3; c++) p->vcen[c] += vh->ax[k][c] * mid;
                for (int c = 0; c < 3; c++) p->vax[k][c] = vh->ax[k][c];
                p->vax[k][3] = 0.5f * (vh->hi[k] - vh->lo[k]) + LOOK_HEAD_MARGIN;
            }
        }
        if (ramp > 0) veh_others(p, v, conf > 0 ? &keep : NULL, ramp);
        if (conf <= 0.0f) { p->head[0] = p->head[1] = p->head[3] = 0; }
        p->hcos[1] = conf;
        float wid = sd_hi - sd_lo, cs = 0.5f * (sd_hi + sd_lo);
        for (int i = 0; i < 2; i++) {
            float sd = cs + (i ? 1.0f : -1.0f) * LOOK_HEAD_SIDE * wid, d3[3];
            for (int c = 0; c < 3; c++) {
                p->hpos[i][c] = org[c] + fw[c] * (len_hi - LOOK_HEAD_BACK) + upv[c] * (up_lo + LOOK_HEAD_HEIGHT) + side[c] * sd;
                d3[c] = fw[c] * cosf(LOOK_HEAD_PITCH) - upv[c] * sinf(LOOK_HEAD_PITCH);
            }
            memcpy(p->hdir[i], d3, sizeof d3);
            p->hdir[i][3] = LOOK_HEAD_OUTER;
        }
        p->hcos[0] = LOOK_HEAD_INNER;
            p->hcos[2] = g_dlss_on ? (float)(g_frame_seq % 64) : 0.0f; /* the grain of the soft shadows moves only when DLSS averages it */
        if (getenv("HTA_VK_HEADLOG") && (!g_live || g_last_frame % 90 == 0)) {
            float wf[3], wo[3];
            for (int j = 0; j < 3; j++) { wf[j] = wo[j] = 0; for (int c = 0; c < 3; c++) { wf[j] += fw[c] * g_cam_view[j * 4 + c]; wo[j] += (org[c] - g_cam_view[12 + c]) * g_cam_view[j * 4 + c]; } }
            fprintf(stderr, "world: frame %u fw (%.2f %.2f) pos (%.2f %.2f) cam fwd (%.2f %.2f)\n", g_last_frame, wf[0], wf[2], wo[0], wo[2], g_cam_view[2], g_cam_view[10]);
        }
        if (getenv("HTA_VK_HEADLOG") && (!g_live || g_last_frame % 90 == 0))
            fprintf(stderr, "lamps: moves along the heading %.2f day %.2f valid %d nvp %d frame %u conf %.2f head %.2f fw (%.2f %.2f %.2f) lamp0 (%.1f %.1f %.1f) lamp1 (%.1f %.1f %.1f) box c (%.1f %.1f %.1f) half %.1f %.1f %.1f ramp %.2f\n", along, g_day, g_veh.valid, g_nvp, g_last_frame, conf,
                    p->head[0], fw[0], fw[1], fw[2], p->hpos[0][0], p->hpos[0][1], p->hpos[0][2], p->hpos[1][0], p->hpos[1][1], p->hpos[1][2],
                    p->vcen[0], p->vcen[1], p->vcen[2], p->vax[0][3], p->vax[1][3], p->vax[2][3], g_look_head_on);
    }
    memcpy(g_look_ubo.map, p, sizeof *p);
    g_look_seq = g_frame_seq + 1;
    return 1;
}

static VkDeviceSize push_ubo(const void *data, VkDeviceSize n)
{
    VkDeviceSize off = (ubo_off + ubo_align - 1) & ~(ubo_align - 1);
    if (off + n > ubo_ring.size) die("ubo ring overflow");
    memcpy((char *)ubo_ring.map + off, data, n);
    ubo_off = off + n;
    return off;
}

static int prim_vertices(uint32_t pt, uint32_t n)
{
    switch (pt) {
    case 1: return n;
    case 2: return n * 2;
    case 3: return n + 1;
    case 4: return n * 3;
    case 5: case 6: return n + 2;
    }
    return 0;
}

/* min_index / num_vertices: the indexed draw's vertex range (ST_DRAW_INDEXED), 0 for non-indexed */
static void draw(uint32_t pt, int indexed, int32_t base, uint32_t start, uint32_t count, uint32_t min_index, uint32_t num_vertices)
{
    if (!fcb) return;
    static int maxdraw = -2;
    if (maxdraw == -2) maxdraw = getenv("HTA_VK_MAXDRAW") ? atoi(getenv("HTA_VK_MAXDRAW")) : -1;
    if (maxdraw >= 0 && frame_draws + frame_skipped_other + frame_skipped_rt + frame_skipped_ffp >= maxdraw) { frame_skipped_other++; return; }
    static int skipdraw = -2;
    if (skipdraw == -2) skipdraw = getenv("HTA_VK_SKIP") ? atoi(getenv("HTA_VK_SKIP")) : -1;
    if (skipdraw >= 0 && frame_draws + frame_skipped_other + frame_skipped_rt + frame_skipped_ffp == skipdraw) { frame_skipped_other++; return; }
    if (getenv("HTA_VK_TRACE")) {
        int k = frame_draws + frame_skipped_other + frame_skipped_rt + frame_skipped_ffp;
        if (k >= atoi(getenv("HTA_VK_TRACE")))
            fprintf(stderr, "draw %d: rt %08x ds %08x vp %.0f,%.0f %.0fx%.0f vs %08x ps %08x tex0 %08x\n", k, cur_rt, cur_ds, vp[0], vp[1], vp[2], vp[3], cur_vs, cur_ps, cur_tex[0]);
    }
    static int btr = -1;
    if (btr < 0) btr = getenv("HTA_VK_BLENDTRACE") ? atoi(getenv("HTA_VK_BLENDTRACE")) : 0;
    if (btr && g_last_frame >= (uint32_t)btr && rs[27]) {
        obj_t *t0 = get_obj(cur_tex[0], 3, 0);
        fprintf(stderr, "BT f%u rt %08x vs %08x ps %08x blend %u->%u zw %u zt %u tex0 %08x %ux%u cnt %u mat_dif %.2f %.2f %.2f\n", g_last_frame, cur_rt, cur_vs, cur_ps, rs[19], rs[20], rs[14], rs[7],
                cur_tex[0], t0 ? t0->img.w : 0, t0 ? t0->img.h : 0, count, mat9[0], mat9[1], mat9[2]);
    }
    obj_t *vs = get_obj(cur_vs, 4, 0), *ps = get_obj(cur_ps, 5, 0), *decl = get_obj(cur_decl, 6, 0);
    int ffp_v = 0, has_color = 0;
    if (!cur_vs && decl) {
        int rhw = 0;
        for (int e = 0; e < decl->ndecl; e++) {
            if (decl->decl[e][6] == 9) rhw = 1;
            if (decl->decl[e][6] == 10 && decl->decl[e][7] == 0) has_color = 1;
        }
        vs = rhw ? &ffp_vs_rhw : &ffp_vs_xyz;
        ffp_v = 1 + rhw;
    }
    if (!cur_ps) ps = &ffp_ps;
    if (!vs || !ps) { frame_skipped_ffp++; return; }
    if ((g_mv_on || g_rt_geo || g_fog_on || g_grade_on || look_any()) && !g_scene_done && !g_post && cur_rt == backbuffer_id) {
        if (ffp_v == 2 && g_scene_depth_draws > 0) scene_end(); /* HUD/UI starts: the 3D scene is complete */
        else if (rs[7]) {
            g_scene_depth_draws++;
            if ((g_rt_geo || g_fog_on || g_grade_on || look_any()) && !ffp_v) rt_observe_draw(); /* camera check, sun, game fog */
        }
    }
    if (!vs->mod || !ps->mod || !decl) { frame_skipped_other++; return; }
    /* sampled render targets must leave attachment layout before the pass starts */
    for (int s = 0; s < 8; s++) {
        obj_t *t = get_obj(cur_tex[s], 3, 0);
        if (t && t->has_img && t->img.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            end_pass();
            to_layout(fcb, &t->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    if (!ensure_pass()) { frame_skipped_rt++; return; }
    if ((look_head_level() || look_grass_level()) && !ffp_v && cur_ps && !g_post && !g_scene_done && cur_rt == backbuffer_id && g_pass_depth && rs[7] && rs[14] && !rs[27] &&
        (hd_tex_class(cur_tex[0]) == 1 || getenv("HTA_VK_VEHPROBE")))
        veh_observe(count, vs, decl, indexed, base, start, min_index, num_vertices);
    if (look_flora_level() && !ffp_v && cur_ps && !g_post && !g_scene_done && cur_rt == backbuffer_id && g_pass_depth && rs[15] && vs && ps && !strncmp(vs->sbase, "vs_19c78f1c", 11) && !strncmp(ps->sbase, "ps_b48b0356", 11)) flora_observe(); /* the game's tree shader (tree_nolights.fx) */
    /* L1: opaque and cut-out scene draws whose texture has a normal map get the relief variant of their pixel shader */
    int nv = 0;
    obj_t *nrm_t = NULL;
    int nrm_stage = 0;
    if (look_nrm_level() && !ffp_v && cur_ps && !g_post && !g_scene_done && cur_rt == backbuffer_id && g_pass_depth && rs[7] && !rs[27] &&
        !g_flat && look_update()) {
        for (int s = 0; s < 8 && !nrm_t; s++) {
            if (ps->atc[s] < 0 || ps->atc[s] > 7) continue;
            obj_t *t = get_obj(cur_tex[s], 3, 0);
            if (t && t->has_img && t->nrm.img && t->rep.img) { nrm_t = t; nrm_stage = s; }
        }
        if (nrm_t && ps_relief_variant(ps, ps->atc[nrm_stage])) nv = ps->atc[nrm_stage] + 1;
        else nrm_t = NULL;
    }
    VkPipeline p = get_pipeline(vs, ps, decl, pt, nv);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);

    /* descriptors */
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
    if (vkAllocateDescriptorSets(dev, &ai, &set) != VK_SUCCESS) { frame_skipped_other++; return; }
    static float ffc[256][4];
    const void *vdata = vsc;
    if (ffp_v) {
        float wv[16], wvp[16];
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                float a = 0;
                for (int k = 0; k < 4; k++) a += xf_world[r * 4 + k] * xf_view[k * 4 + c];
                wv[r * 4 + c] = a;
            }
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                float a = 0;
                for (int k = 0; k < 4; k++) a += wv[r * 4 + k] * xf_proj[k * 4 + c];
                wvp[r * 4 + c] = a;
            }
        for (int i = 0; i < 4; i++)
            for (int k = 0; k < 4; k++) ffc[i][k] = wvp[k * 4 + i]; /* column i of WVP */
        ffc[4][0] = ffp_v == 2; ffc[4][1] = has_color; ffc[4][2] = vp[2]; ffc[4][3] = vp[3];
        ffc[5][0] = vp[0]; ffc[5][1] = vp[1];
        /* fixed-function lighting (D3DRS_LIGHTING = 137, AMBIENT = 139, material sources 145/147/148) */
        memset(ffc[6], 0, sizeof(float) * 4 * (256 - 6));
        int nl = 0;
        ffc[5][2] = rs[137] ? 1.0f : 0.0f;
        memcpy(ffc[6], &mat9[0], 16); memcpy(ffc[7], &mat9[4], 16); memcpy(ffc[8], &mat9[12], 16);
        ffc[9][0] = ((rs[139] >> 16) & 0xFF) / 255.0f; ffc[9][1] = ((rs[139] >> 8) & 0xFF) / 255.0f; ffc[9][2] = (rs[139] & 0xFF) / 255.0f;
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 4; k++) ffc[10 + i][k] = xf_world[k * 4 + i];
        for (int i = 0; i < 8 && nl < 8; i++) {
            if (!light_on[i]) continue;
            memcpy(ffc[13 + 3 * nl], lights9[i].diffuse, 16);
            memcpy(ffc[14 + 3 * nl], lights9[i].ambient, 16);
            const float *v3 = lights9[i].type == 3 ? lights9[i].dir : lights9[i].pos;
            ffc[15 + 3 * nl][0] = v3[0]; ffc[15 + 3 * nl][1] = v3[1]; ffc[15 + 3 * nl][2] = v3[2]; ffc[15 + 3 * nl][3] = (float)lights9[i].type;
            ffc[38 + nl][0] = lights9[i].range; ffc[38 + nl][1] = lights9[i].att0; ffc[38 + nl][2] = lights9[i].att1; ffc[38 + nl][3] = lights9[i].att2;
            nl++;
        }
        ffc[5][3] = (float)nl;
        ffc[37][0] = rs[145] == 1; ffc[37][1] = rs[147] == 1; ffc[37][2] = rs[148] == 1;
        vdata = ffc;
    }
    VkDeviceSize vbytes = (!ffp_v && vs->ncon > 0 && vs->ncon < 256) ? (VkDeviceSize)vs->ncon * 16 : sizeof vsc;
    if (ffp_v) vbytes = 46 * 16; /* fixed-function block uses c[0..45] */
    VkDescriptorBufferInfo vbi = {ubo_ring.buf, push_ubo(vdata, vbytes), vbytes};
    /* motion vectors: the same draw's constants from the previous frame (binding 11) */
    VkDescriptorBufferInfo pvbi = vbi;
    int mv_known = 0;
    static int mv_cam = -1;
    if (mv_cam < 0) mv_cam = getenv("HTA_VK_MVCAM") != NULL; /* test: camera motion only */
    if (g_pass_mv && ffp_v != 2 && mv_test() != 2 && !mv_cam) {
        uint32_t plen = ffp_v ? 64 : (uint32_t)vbytes;
        const void *prev = mv_prev_consts(mv_draw_key(ffp_v ? 1 : cur_vs, pt, indexed, base, start, count), vdata, plen);
        if (prev) { pvbi = (VkDescriptorBufferInfo){ubo_ring.buf, push_ubo(prev, plen), plen}; mv_known = 1; }
    }
    VkDescriptorBufferInfo pbi = {ubo_ring.buf, push_ubo(psc, sizeof psc), sizeof psc};
    VkDescriptorImageInfo ii[8];
    VkWriteDescriptorSet w[11];
    struct { float plane[6][4]; int32_t mask[4]; } clipblk;
    memcpy(clipblk.plane, clip_planes, sizeof clip_planes);
    /* Shader draws: D3D9 says clip-space planes, but the game's reflection plane then removes nearly
       everything, while the reference (Wine D3D9) clips nothing there - follow the reference unless
       HTA_VK_CLIP=1. Fixed-function draws use world-space planes (ffp.vert). */
    static int clip_shaders = -1;
    if (clip_shaders < 0) clip_shaders = getenv("HTA_VK_CLIP") != NULL;
    clipblk.mask[0] = (ffp_v || clip_shaders) ? (int32_t)(rs[152] & 0x3F) : 0;
    clipblk.mask[1] = clipblk.mask[2] = clipblk.mask[3] = 0;
    VkDescriptorBufferInfo cbi = {ubo_ring.buf, push_ubo(&clipblk, sizeof clipblk), sizeof clipblk};
    w[0] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &vbi};
    w[1] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &pbi};
    for (int s = 0; s < 8; s++) {
        obj_t *t = get_obj(cur_tex[s], 3, 0);
        image_t *im = &g_white;
        if (t && t->has_img) im = (g_post && t->hi.img && t->hi_index == g_dlss_index) ? &t->hi : t->rep.img ? &t->rep : &t->img;
        else if (t && t->is_rt) im = &g_black;
        else if (t && t->tex_kind == 1) im = &g_white_cube;
        ii[s] = (VkDescriptorImageInfo){get_sampler(s), im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        w[2 + s] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)(2 + s),
                                          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[s]};
    }
    /* the shader declares sampler types; a cube shader bound to a 2D image (or vice versa) is invalid -> use matching dummy */
    w[10] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 10, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &cbi};
    VkWriteDescriptorSet w11 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 11, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &pvbi};
    VkDescriptorBufferInfo rtbi = {g_rt_geo ? g_rt_pos.buf : g_rt_dummy.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w12 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 12, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &rtbi};
    vkUpdateDescriptorSets(dev, 11, w, 0, NULL);
    vkUpdateDescriptorSets(dev, 1, &w11, 0, NULL);
    vkUpdateDescriptorSets(dev, 1, &w12, 0, NULL);
    VkDescriptorBufferInfo uvbi = {g_rt_geo ? g_rt_uv.buf : g_rt_dummy.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w13 = w12;
    w13.dstBinding = 13;
    w13.pBufferInfo = &uvbi;
    vkUpdateDescriptorSets(dev, 1, &w13, 0, NULL);
    if (nv) {
        VkDescriptorImageInfo nii = {get_sampler(nrm_stage), nrm_t->nrm.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
        VkWriteDescriptorSet wl[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 14, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &nii},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 15, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &lbi}};
        vkUpdateDescriptorSets(dev, 2, wl, 0, NULL);
        g_look_draws++;
    }
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &set, 0, NULL);

    /* push constants: alpha test + fog */
    struct { int32_t func; float ref; int32_t fog; float pad; float color[4]; int32_t cop, ca1, ca2, aop, aa1, aa2, has_tex, pad2; float tf[4]; } pk = {0};
    pk.tf[0] = ((rs[60] >> 16) & 0xFF) / 255.0f;
    pk.tf[1] = ((rs[60] >> 8) & 0xFF) / 255.0f;
    pk.tf[2] = (rs[60] & 0xFF) / 255.0f;
    pk.tf[3] = ((rs[60] >> 24) & 0xFF) / 255.0f;
    pk.cop = tss[0][1]; pk.ca1 = tss[0][2]; pk.ca2 = tss[0][3];
    pk.aop = tss[0][4]; pk.aa1 = tss[0][5]; pk.aa2 = tss[0][6];
    pk.has_tex = cur_tex[0] != 0;
    pk.func = rs[15] ? (int32_t)rs[25] : 0;
    if (pk.func == 8) pk.func = 0;
    pk.ref = (rs[24] & 0xFF) / 255.0f;
    pk.fog = rs[28] && vs->writes_fog;
    pk.color[0] = ((rs[34] >> 16) & 0xFF) / 255.0f;
    pk.color[1] = ((rs[34] >> 8) & 0xFF) / 255.0f;
    pk.color[2] = (rs[34] & 0xFF) / 255.0f;
    pk.color[3] = 1.0f;
    vkCmdPushConstants(fcb, playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pk, &pk);
    /* D3D9 samples at integer pixel coords, Vulkan at +0.5: move geometry +0.5 px right/down */
    float hp[4] = {vp[2] > 0 ? 1.0f / vp[2] : 0, vp[3] > 0 ? -1.0f / vp[3] : 0, 0, 0};
    if (g_dlss_on && !g_post && cur_rt == backbuffer_id && vp[2] > 0 && vp[3] > 0) { /* DLSS sub-pixel jitter */
        hp[0] += 2.0f * g_jx / vp[2];
        hp[1] -= 2.0f * g_jy / vp[3];
    }
    if (getenv("HTA_VK_NOHALFPX")) hp[0] = hp[1] = 0;
    if (mv_known) { hp[2] = 0.5f * vp[2]; hp[3] = -0.5f * vp[3]; } /* NDC -> pixels (y down) for the motion vector */
    vkCmdPushConstants(fcb, playout, VK_SHADER_STAGE_VERTEX_BIT, 80, sizeof hp, hp);

    /* vertex streams */
    VkBuffer bufs[17];
    VkDeviceSize offs[17], strides[17];
    for (int s = 0; s < 16; s++) {
        obj_t *vb = get_obj(stream_vb[s], 1, 0);
        if (vb) vb->used_seq = g_frame_seq;
        bufs[s] = vb && vb->buf.buf ? vb->buf.buf : zero_vb.buf;
        offs[s] = vb && vb->buf.buf ? stream_off[s] : 0;
        strides[s] = vb && vb->buf.buf ? stream_stride[s] : 0;
    }
    bufs[16] = zero_vb.buf;
    offs[16] = 0;
    strides[16] = 0;
    vkCmdBindVertexBuffers2(fcb, 0, 17, bufs, offs, NULL, strides);

    /* dynamic state */
    float psx = post_sx(), psy = post_sy();
    if (dlss_trace()) fprintf(stderr, "post draw: rt %08x%s vs %08x ps %08x vp %.0f,%.0f %.0fx%.0f scale %.2f pass %ux%u tex0 %08x\n", cur_rt,
                              cur_rt == backbuffer_id ? "(bb)" : "", cur_vs, cur_ps, vp[0], vp[1], vp[2], vp[3], psx, pass_w, pass_h, cur_tex[0]);
    VkViewport v = {vp[0] * psx, (vp[1] + vp[3]) * psy, vp[2] * psx, -vp[3] * psy, vp[4], vp[5]};
    vkCmdSetViewport(fcb, 0, 1, &v);
    uint32_t sx = (uint32_t)(vp[0] * psx) < pass_w ? (uint32_t)(vp[0] * psx) : pass_w, sy = (uint32_t)(vp[1] * psy) < pass_h ? (uint32_t)(vp[1] * psy) : pass_h;
    uint32_t sw2 = (uint32_t)(vp[2] * psx), sh2 = (uint32_t)(vp[3] * psy);
    if (sx + sw2 > pass_w) sw2 = pass_w - sx;
    if (sy + sh2 > pass_h) sh2 = pass_h - sy;
    VkRect2D sc = {{(int32_t)sx, (int32_t)sy}, {sw2, sh2}};
    vkCmdSetScissor(fcb, 0, 1, &sc);
    VkCullModeFlags cull = rs[22] == 2 ? VK_CULL_MODE_FRONT_BIT : rs[22] == 3 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (getenv("HTA_VK_NOCULL")) cull = VK_CULL_MODE_NONE;
    vkCmdSetCullMode(fcb, cull);
    vkCmdSetFrontFace(fcb, VK_FRONT_FACE_CLOCKWISE);
    vkCmdSetDepthTestEnable(fcb, rs[7] != 0 && g_pass_depth);
    vkCmdSetDepthWriteEnable(fcb, rs[14] != 0 && g_pass_depth);
    vkCmdSetDepthCompareOp(fcb, rs[23] >= 1 && rs[23] <= 8 ? (VkCompareOp)(rs[23] - 1) : VK_COMPARE_OP_LESS_OR_EQUAL);
    /* stencil: D3DRS_STENCILENABLE 52, FAIL 53, ZFAIL 54, PASS 55, FUNC 56, REF 57, MASK 58, WRITEMASK 59,
       TWOSIDEDSTENCILMODE 185, CCW_STENCILFAIL..FUNC 186-189. D3DSTENCILOP/D3DCMP map to Vk as (value - 1). */
    int st_on = rs[52] && g_pass_depth;
    vkCmdSetStencilTestEnable(fcb, st_on);
#define SOP(v) ((v) >= 1 && (v) <= 8 ? (VkStencilOp)((v) - 1) : VK_STENCIL_OP_KEEP)
#define SCMP(v) ((v) >= 1 && (v) <= 8 ? (VkCompareOp)((v) - 1) : VK_COMPARE_OP_ALWAYS)
    /* D3D front = clockwise = Vulkan front face here */
    vkCmdSetStencilOp(fcb, VK_STENCIL_FACE_FRONT_BIT, SOP(rs[53]), SOP(rs[55]), SOP(rs[54]), SCMP(rs[56]));
    if (rs[185])
        vkCmdSetStencilOp(fcb, VK_STENCIL_FACE_BACK_BIT, SOP(rs[186]), SOP(rs[188]), SOP(rs[187]), SCMP(rs[189]));
    else
        vkCmdSetStencilOp(fcb, VK_STENCIL_FACE_BACK_BIT, SOP(rs[53]), SOP(rs[55]), SOP(rs[54]), SCMP(rs[56]));
    vkCmdSetStencilCompareMask(fcb, VK_STENCIL_FACE_FRONT_AND_BACK, rs[58] & 0xFF);
    vkCmdSetStencilWriteMask(fcb, VK_STENCIL_FACE_FRONT_AND_BACK, rs[59] & 0xFF);
    vkCmdSetStencilReference(fcb, VK_STENCIL_FACE_FRONT_AND_BACK, rs[57] & 0xFF);
    static const VkPrimitiveTopology tp[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                             VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
                                             VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
    vkCmdSetPrimitiveTopology(fcb, tp[pt < 7 ? pt : 4]);
    float bc[4] = {((rs[193] >> 16) & 0xFF) / 255.0f, ((rs[193] >> 8) & 0xFF) / 255.0f, (rs[193] & 0xFF) / 255.0f, ((rs[193] >> 24) & 0xFF) / 255.0f};
    vkCmdSetBlendConstants(fcb, bc);

    if (frame_draws % 10 == 0) ckpt(fcb, CK_DRAW, (uint32_t)frame_draws);
    if (g_scene_done && !g_ck_post) { ckpt(fcb, CK_POST, (uint32_t)frame_draws); g_ck_post = 1; }
    uint32_t nverts = prim_vertices(pt, count);
    int32_t rtpc[4];
    if (indexed) {
        obj_t *ib = get_obj(cur_ib, 2, 0);
        if (ib) ib->used_seq = g_frame_seq;
        if (!ib || !ib->buf.buf) { frame_skipped_other++; return; }
        uint32_t isz = ib->format == 102 ? 4 : 2;
        if ((uint64_t)(start + nverts) * isz > ib->size) { frame_skipped_other++; return; }
        vkCmdBindIndexBuffer(fcb, ib->buf.buf, 0, ib->format == 102 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        rt_capture_draw(rtpc, pt, 1, base, start, count, min_index, num_vertices, ffp_v, ib, vs, ps);
        vkCmdPushConstants(fcb, playout, VK_SHADER_STAGE_VERTEX_BIT, 96, sizeof rtpc, rtpc);
        vkCmdDrawIndexed(fcb, nverts, 1, start, base, 0);
    } else {
        rt_capture_draw(rtpc, pt, 0, base, start, count, 0, 0, ffp_v, NULL, vs, ps);
        vkCmdPushConstants(fcb, playout, VK_SHADER_STAGE_VERTEX_BIT, 96, sizeof rtpc, rtpc);
        vkCmdDraw(fcb, nverts, 1, start, 0);
    }
    frame_draws++;
}

static uint32_t stencil_clear;
static void clear(uint32_t flags, uint32_t col, float z)
{
    if (!fcb) return;
    if (getenv("HTA_VK_MAXDRAW") && frame_draws + frame_skipped_other >= atoi(getenv("HTA_VK_MAXDRAW"))) return;
    if (!ensure_pass()) return;
    VkClearAttachment at[2];
    int n = 0;
    if (flags & 1)
        at[n++] = (VkClearAttachment){VK_IMAGE_ASPECT_COLOR_BIT, 0,
                                      {.color = {{((col >> 16) & 0xFF) / 255.0f, ((col >> 8) & 0xFF) / 255.0f, (col & 0xFF) / 255.0f, (col >> 24) / 255.0f}}}};
    VkImageAspectFlags dsa = ((flags & 2) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((flags & 4) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    if (dsa && g_pass_depth) at[n++] = (VkClearAttachment){dsa, 0, {.depthStencil = {z, stencil_clear}}};
    if (!n) return;
    VkClearAttachment atm[3];
    if ((flags & 1) && g_pass_mv) { /* a colour clear of the scene also forgets its motion */
        memcpy(atm, at, n * sizeof *at);
        atm[n++] = (VkClearAttachment){VK_IMAGE_ASPECT_COLOR_BIT, 1, {.color = {{60000.0f, 60000.0f, 0, 0}}}};
    } else memcpy(atm, at, n * sizeof *at);
    float csx = post_sx(), csy = post_sy();
    if (dlss_trace()) fprintf(stderr, "post clear: rt %08x flags %u vp %.0fx%.0f scale %.2f\n", cur_rt, flags, vp[2], vp[3], csx);
    uint32_t cw = (uint32_t)(vp[2] * csx), ch = (uint32_t)(vp[3] * csy);
    uint32_t cx = (uint32_t)(vp[0] * csx), cy = (uint32_t)(vp[1] * csy);
    if (cx >= pass_w || cy >= pass_h) return;
    if (cx + cw > pass_w) cw = pass_w - cx;
    if (cy + ch > pass_h) ch = pass_h - cy;
    VkClearRect r = {{{(int32_t)cx, (int32_t)cy}, {cw, ch}}, 0, 1};
    vkCmdClearAttachments(fcb, n, atm, 1, &r);
}

/* ================= stream replay ================= */
static double g_op_time[64];
static uint32_t g_op_count[64];
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void process_record_(uint32_t op, uint32_t len, const uint8_t *pb);
static double g_fop_time[64];   /* this frame, for the hitch report */
static uint32_t g_fop_count[64];
static void process_record(uint32_t op, uint32_t len, const uint8_t *pb)
{
    double t = now_s();
    process_record_(op, len, pb);
    if (op < 64) { double d = now_s() - t; g_op_time[op] += d; g_op_count[op]++; g_fop_time[op] += d; g_fop_count[op]++; }
}
/* live: report frames that took long on the host and what they spent the time on */
static void hitch_report(uint32_t frame, double frame_s)
{
    static double thr = -1;
    if (thr < 0) thr = getenv("HTA_VK_HITCH_MS") ? atof(getenv("HTA_VK_HITCH_MS")) / 1000.0 : 0.05;
    if (frame_s > thr) {
        int top[3] = {-1, -1, -1};
        for (int i = 0; i < 64; i++)
            for (int k = 0; k < 3; k++)
                if (top[k] < 0 || g_fop_time[i] > g_fop_time[top[k]]) { for (int m = 2; m > k; m--) top[m] = top[m - 1]; top[k] = i; break; }
        fprintf(stderr, "hitch: frame %u took %.0f ms | waiting for game %.0f, gpu %.0f, window events %.0f | shaders %d (%.0f ms) pipelines %d (%.0f ms)", frame,
                frame_s * 1000, g_f_idle * 1000, g_f_gpu * 1000, g_f_events * 1000, g_n_shader, g_t_shader * 1000, g_n_pipe, g_t_pipe * 1000);
        for (int k = 0; k < 3; k++)
            if (top[k] >= 0 && g_fop_time[top[k]] > 0.001) fprintf(stderr, " | op %d x%u %.0f ms", top[k], g_fop_count[top[k]], g_fop_time[top[k]] * 1000);
        fprintf(stderr, "\n");
    }
    memset(g_fop_time, 0, sizeof g_fop_time); memset(g_fop_count, 0, sizeof g_fop_count);
    g_t_pipe = g_t_shader = 0; g_n_pipe = g_n_shader = 0;
    g_f_idle = g_f_gpu = g_f_events = 0;
}
static void print_profile(void)
{
    if (!getenv("HTA_VK_PROFILE")) return;
    for (int i = 0; i < 64; i++)
        if (g_op_count[i]) fprintf(stderr, "op %2d: %7u calls %8.1f ms\n", i, g_op_count[i], g_op_time[i] * 1000);
}
static void destroy_obj(uint32_t id, uint32_t kind)
{
    uint32_t i = obj_slot(id, (int)kind);
    while (obj_hash[i]) {
        if (obj_hash[i] > 0) {
            int idx = obj_hash[i] - 1;
            obj_t *o = &objs[idx];
            if (o->id == id && o->kind == (int)kind) {
                if (o->buf.buf) pool_put(&o->buf, kind == 2 ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, fcb != VK_NULL_HANDLE);
                free(o->cpu);
                if (o->has_img) dead_push(o->img.img, o->img.view, VK_NULL_HANDLE, o->img.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
                if (o->hi.img) dead_push(o->hi.img, o->hi.view, VK_NULL_HANDLE, o->hi.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
                hd_drop(o);
                if (o->own.img) dead_push(o->own.img, o->own.view, o->att_view, o->own.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
                else if (o->att_view) dead_push(VK_NULL_HANDLE, o->att_view, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
                if (o->mod) dead_push(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, o->mod, VK_NULL_HANDLE);
                if (kind >= 4 && kind <= 6) { /* pipelines are keyed by these ids: a new object may reuse the address */
                    int w = 0;
                    for (int k = 0; k < npipes; k++) {
                        int hit = (kind == 4 && pipes[k].k.vs == id) || (kind == 5 && pipes[k].k.ps == id) || (kind == 6 && pipes[k].k.decl == id);
                        if (hit) dead_push(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, pipes[k].p);
                        else pipes[w++] = pipes[k];
                    }
                    npipes = w;
                }
                memset(o, 0, sizeof *o);
                obj_hash[i] = -1;
                obj_tombs++;
                obj_free[nobj_free++] = idx;
                if (obj_tombs > OBJ_HASH / 4) { /* rebuild without tombstones */
                    memset(obj_hash, 0, sizeof obj_hash);
                    obj_tombs = 0;
                    for (int k = 0; k < nobjs; k++) {
                        if (!objs[k].id) continue;
                        uint32_t j = obj_slot(objs[k].id, objs[k].kind);
                        while (obj_hash[j]) j = (j + 1) & (OBJ_HASH - 1);
                        obj_hash[j] = k + 1;
                    }
                }
                return;
            }
        }
        i = (i + 1) & (OBJ_HASH - 1);
    }
}

static void process_record_(uint32_t op, uint32_t len, const uint8_t *pb)
{
    const uint32_t *p = (const uint32_t *)pb;
    {
        switch (op) {
        case ST_FRAME:
            g_last_frame = p[0];
            if (fcb) end_frame(p[0] - 1);
            begin_frame();
            break;
        case ST_PRESENT: end_frame(p[0]); break;
        case ST_BACKBUFFER: backbuffer_id = p[0]; bb_w = p[1]; bb_h = p[2]; break;
        case ST_RS: if (p[0] < 256) rs[p[0]] = p[1]; break;
        case ST_SS: if (p[0] < 16 && p[1] < 16) ss[p[0]][p[1]] = p[2]; break;
        case ST_TSS: if (p[0] < 8 && p[1] < 33) tss[p[0]][p[1]] = p[2]; break;
        case ST_TRANSFORM:
            if (p[0] == 256) memcpy(xf_world, &p[1], 64);
            else if (p[0] == 2) memcpy(xf_view, &p[1], 64);
            else if (p[0] == 3) memcpy(xf_proj, &p[1], 64);
            if (cur_rt == backbuffer_id && !g_post) { /* main camera for DLSS motion vectors */
                if (p[0] == 2) memcpy(g_cam_view, &p[1], 64);
                else if (p[0] == 3) memcpy(g_cam_proj, &p[1], 64);
            }
            break;
        case ST_VIEWPORT: for (int i = 0; i < 4; i++) vp[i] = (float)p[i]; memcpy(&vp[4], &p[4], 8); break;
        case ST_CLEAR: { float z; memcpy(&z, &p[2], 4); stencil_clear = p[3] & 0xFF; clear(p[0], p[1], z); } break;
        case ST_VSCONST: if (p[0] + p[1] <= 256) memcpy(vsc[p[0]], &p[2], p[1] * 16); break;
        case ST_PSCONST: if (p[0] + p[1] <= 32) memcpy(psc[p[0]], &p[2], p[1] * 16); break;
        case ST_SET_VS: cur_vs = p[0]; break;
        case ST_SET_PS: cur_ps = p[0]; break;
        case ST_SET_DECL: cur_decl = p[0]; break;
        case ST_SET_STREAM: if (p[0] < 16) { stream_vb[p[0]] = p[1]; stream_off[p[0]] = p[2]; stream_stride[p[0]] = p[3]; } break;
        case ST_SET_INDICES: cur_ib = p[0]; break;
        case ST_SET_TEXTURE: if (p[0] < 16) cur_tex[p[0]] = p[1]; break;
        case ST_DRAW: draw(p[0], 0, 0, p[1], p[2], 0, 0); break;
        case ST_DRAW_INDEXED: draw(p[0], 1, (int32_t)p[1], p[4], p[5], p[2], p[3]); break;
        case ST_DEF_VS: def_shader(p[0], 0, pb + 4, len - 4); break;
        case ST_DEF_PS: def_shader(p[0], 1, pb + 4, len - 4); break;
        case ST_DEF_DECL: {
            obj_t *o = get_obj(p[0], 6, 1);
            o->ndecl = 0;
            for (uint32_t e = 0; e < (len - 4) / 8 && o->ndecl < 64; e++) {
                const uint8_t *el = pb + 4 + e * 8;
                if (el[0] == 0xFF) break;
                memcpy(o->decl[o->ndecl++], el, 8);
            }
        } break;
        case ST_DEF_VB: upload_buffer(get_obj(p[0], 1, 1), pb + 16, p[1], VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); break;
        case ST_DEF_IB: {
            obj_t *o = get_obj(p[0], 2, 1);
            upload_buffer(o, pb + 16, p[1], VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
            o->format = p[2];
        } break;
        case ST_DESTROY: if (!getenv("HTA_VK_NODESTROY")) destroy_obj(p[0], p[1]); break;
        case ST_CURSOR: if (g_live && len >= 16) set_game_cursor(p, pb + 16); break;
        case ST_CURSOR_SHOW: if (g_live) show_game_cursor((int)p[0]); break;
        case ST_MOUSE_MODE: if (g_live && len >= 12) game_mouse_mode((int32_t)p[0], (int32_t)p[1], (int32_t)p[2]); break;
        case ST_CLIPPLANE: if (p[0] < 6) memcpy(clip_planes[p[0]], &p[1], 16); break;
        case ST_VB_UPDATE: update_buffer(get_obj(p[0], 1, 0), p[1], p[2], pb + 12, len - 12, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT); break;
        case ST_IB_UPDATE: update_buffer(get_obj(p[0], 2, 0), p[1], p[2], pb + 12, len - 12, VK_BUFFER_USAGE_INDEX_BUFFER_BIT); break;
        case ST_DEF_TEX: def_tex(p); break;
        case ST_DEF_SURFACE: def_surface(p); break;
        case ST_STRETCH: stretch(p); break;
        case ST_TEX_LEVEL: tex_level(p, pb + 24, len - 24); break;
        case ST_SET_RT:
            if (p[0] == 0) {
                cur_rt = p[1];
                /* D3D9: SetRenderTarget(0) resets the viewport to the full target */
                uint32_t w = bb_w, h = bb_h;
                obj_t *sf = get_obj(cur_rt, 7, 0);
                if (sf && cur_rt != backbuffer_id) { w = sf->sf_w; h = sf->sf_h; }
                vp[0] = vp[1] = 0; vp[2] = (float)w; vp[3] = (float)h; vp[4] = 0; vp[5] = 1;
            }
            break;
        case ST_SET_DS: cur_ds = p[0]; if (!main_ds) main_ds = p[0]; break;
        case ST_MATERIAL: if (len >= 68) memcpy(mat9, pb, 68); break;
        case ST_LIGHT: if (p[0] < 8 && len >= 4 + sizeof lights9[0]) memcpy(&lights9[p[0]], pb + 4, sizeof lights9[0]); break;
        case ST_LIGHT_ENABLE: if (p[0] < 8) light_on[p[0]] = p[1] != 0; break;
        default: break;
        }
    }
}

static void replay(const uint8_t *d, size_t n)
{
    const uint32_t *hdr = (const uint32_t *)d;
    if (n < 8 || hdr[0] != ST_MAGIC || hdr[1] != ST_VERSION) die("not an hta-vk stream");
    size_t pos = 8, last_frame = 0;
    while (pos + 8 <= n) {
        uint32_t op = *(const uint32_t *)(d + pos), len = *(const uint32_t *)(d + pos + 4);
        if (pos + 8 + len > n) break;
        if (op == ST_FRAME) last_frame = pos;
        process_record(op, len, d + pos + 8);
        if (op == ST_FRAME) menu_test(*(const uint32_t *)(d + pos + 8));
        pos += 8 + len;
    }
    /* HTA_VK_REPEAT=n: replay the last frame n more times (temporal upscalers converge on a still scene) */
    int rep = getenv("HTA_VK_REPEAT") ? atoi(getenv("HTA_VK_REPEAT")) : 0;
    for (int r = 0; r < rep && last_frame; r++)
        for (size_t q = last_frame; q + 8 <= pos;) {
            uint32_t op = *(const uint32_t *)(d + q), len = *(const uint32_t *)(d + q + 4);
            process_record(op, len, d + q + 8);
            q += 8 + len;
        }
    if (fcb) end_frame(0);
}

/* ---------- input: SDL window -> game ---------- */
static ring_input *g_in;
static uint8_t g_keydown[512];
static int g_rel_mouse;

static void in_push(uint32_t type, uint32_t a, uint32_t b)
{
    if (!g_in) return;
    uint32_t h = g_in->head;
    if (h - __atomic_load_n(&g_in->tail, __ATOMIC_ACQUIRE) >= RING_INPUT_EVENTS) return; /* game not consuming */
    uint32_t i = h % RING_INPUT_EVENTS;
    g_in->ev[i].type = type; g_in->ev[i].a = a; g_in->ev[i].b = b; g_in->ev[i].c = 0;
    __atomic_store_n(&g_in->head, h + 1, __ATOMIC_RELEASE);
}

/* SDL (USB HID) scancode -> DirectInput (PC set 1) scancode */
static int sdl_to_dik(SDL_Scancode sc)
{
    static const char *rows[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    static const int base[3] = {0x10, 0x1E, 0x2C};
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        char c = 'a' + (sc - SDL_SCANCODE_A);
        for (int r = 0; r < 3; r++) {
            const char *f = strchr(rows[r], c);
            if (f) return base[r] + (int)(f - rows[r]);
        }
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return 0x02 + (sc - SDL_SCANCODE_1);
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F10) return 0x3B + (sc - SDL_SCANCODE_F1);
    switch (sc) {
    case SDL_SCANCODE_0: return 0x0B; case SDL_SCANCODE_ESCAPE: return 0x01; case SDL_SCANCODE_MINUS: return 0x0C;
    case SDL_SCANCODE_EQUALS: return 0x0D; case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F;
    case SDL_SCANCODE_LEFTBRACKET: return 0x1A; case SDL_SCANCODE_RIGHTBRACKET: return 0x1B; case SDL_SCANCODE_RETURN: return 0x1C;
    case SDL_SCANCODE_LCTRL: return 0x1D; case SDL_SCANCODE_SEMICOLON: return 0x27; case SDL_SCANCODE_APOSTROPHE: return 0x28;
    case SDL_SCANCODE_GRAVE: return 0x29; case SDL_SCANCODE_LSHIFT: return 0x2A; case SDL_SCANCODE_BACKSLASH: return 0x2B;
    case SDL_SCANCODE_COMMA: return 0x33; case SDL_SCANCODE_PERIOD: return 0x34; case SDL_SCANCODE_SLASH: return 0x35;
    case SDL_SCANCODE_RSHIFT: return 0x36; case SDL_SCANCODE_KP_MULTIPLY: return 0x37; case SDL_SCANCODE_LALT: return 0x38;
    case SDL_SCANCODE_SPACE: return 0x39; case SDL_SCANCODE_CAPSLOCK: return 0x3A; case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45;
    case SDL_SCANCODE_SCROLLLOCK: return 0x46; case SDL_SCANCODE_KP_7: return 0x47; case SDL_SCANCODE_KP_8: return 0x48;
    case SDL_SCANCODE_KP_9: return 0x49; case SDL_SCANCODE_KP_MINUS: return 0x4A; case SDL_SCANCODE_KP_4: return 0x4B;
    case SDL_SCANCODE_KP_5: return 0x4C; case SDL_SCANCODE_KP_6: return 0x4D; case SDL_SCANCODE_KP_PLUS: return 0x4E;
    case SDL_SCANCODE_KP_1: return 0x4F; case SDL_SCANCODE_KP_2: return 0x50; case SDL_SCANCODE_KP_3: return 0x51;
    case SDL_SCANCODE_KP_0: return 0x52; case SDL_SCANCODE_KP_PERIOD: return 0x53; case SDL_SCANCODE_F11: return 0x57;
    case SDL_SCANCODE_F12: return 0x58; case SDL_SCANCODE_KP_ENTER: return 0x9C; case SDL_SCANCODE_RCTRL: return 0x9D;
    case SDL_SCANCODE_KP_DIVIDE: return 0xB5; case SDL_SCANCODE_RALT: return 0xB8; case SDL_SCANCODE_PAUSE: return 0xC5;
    case SDL_SCANCODE_HOME: return 0xC7; case SDL_SCANCODE_UP: return 0xC8; case SDL_SCANCODE_PAGEUP: return 0xC9;
    case SDL_SCANCODE_LEFT: return 0xCB; case SDL_SCANCODE_RIGHT: return 0xCD; case SDL_SCANCODE_END: return 0xCF;
    case SDL_SCANCODE_DOWN: return 0xD0; case SDL_SCANCODE_PAGEDOWN: return 0xD1; case SDL_SCANCODE_INSERT: return 0xD2;
    case SDL_SCANCODE_DELETE: return 0xD3; case SDL_SCANCODE_LGUI: return 0xDB; case SDL_SCANCODE_RGUI: return 0xDC;
    default: return 0;
    }
}

/* key state merged from several sources (1 keyboard, 2 gamepad): press on first, release on last */
static uint8_t g_key_src[512];
static uint32_t g_mouse_btn, g_pad_btn;
static void key_set(int dik, int src, int down)
{
    if (dik <= 0 || dik >= 512) return;
    uint8_t old = g_key_src[dik];
    uint8_t now = down ? (old | src) : (old & ~src);
    g_key_src[dik] = now;
    if (!old && now) in_push(IN_KEY, (uint32_t)dik, 1);
    else if (old && !now) in_push(IN_KEY, (uint32_t)dik, 0);
    g_keydown[dik] = now != 0;
}
static void buttons_push(void) { in_push(IN_BUTTONS, g_mouse_btn | g_pad_btn, 0); }

static void release_all_keys(void)
{
    for (int k = 0; k < 512; k++)
        if (g_key_src[k]) { in_push(IN_KEY, (uint32_t)k, 0); g_key_src[k] = 0; g_keydown[k] = 0; }
    g_mouse_btn = g_pad_btn = 0;
    buttons_push();
}

/* ---- gamepad (SDL3): driving on triggers/left stick, aiming on the right stick ---- */
static SDL_Gamepad *g_pad;
static float g_axis[SDL_GAMEPAD_AXIS_COUNT];
static float g_vcur_x = -1, g_vcur_y = -1, g_rel_acc_x, g_rel_acc_y;
#define DIK_W 0x11
#define DIK_S 0x1F
#define DIK_A 0x1E
#define DIK_D 0x20
static int pad_button_dik(int b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0x39;         /* A: all weapons (Space) */
    case SDL_GAMEPAD_BUTTON_WEST: return 0x25;          /* X: hand brake (K) */
    case SDL_GAMEPAD_BUTTON_NORTH: return 0x2E;         /* Y: camera (C) */
    case SDL_GAMEPAD_BUTTON_EAST: return 0x01;          /* B: Esc */
    case SDL_GAMEPAD_BUTTON_START: return 0x01;         /* Start: game menu (Esc) */
    case SDL_GAMEPAD_BUTTON_BACK: return 0x0F;          /* Back: book (Tab) */
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0x32;       /* map (M) */
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0x17;     /* inventory (I) */
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0x10;     /* quest log (Q) */
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0x22;    /* pick up all (G) */
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0x23;    /* horn (H) */
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0x13;   /* reload (R) */
    }
    return 0;
}
static int pad_button_mouse(int b)
{
    if (b == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) return 1; /* RB: primary weapon / click */
    if (b == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) return 2;  /* LB: secondary weapon */
    return 0;
}
static float stick(float v) { float a = fabsf(v); if (a < 0.15f) return 0; a = (a - 0.15f) / 0.85f; return copysignf(a * a, v); }

static void window_to_game(float x, float y, uint32_t *gx, uint32_t *gy);
/* called every loop iteration with the elapsed time */
static void pad_update(double dt)
{
    if (!g_pad || g_menu_open) return;
    float lx = g_axis[SDL_GAMEPAD_AXIS_LEFTX], ly = g_axis[SDL_GAMEPAD_AXIS_LEFTY];
    float rt = g_axis[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER], lt = g_axis[SDL_GAMEPAD_AXIS_LEFT_TRIGGER];
    /* digital keys with hysteresis */
    #define HYST(cond_on, cond_off, dik) do { int on = g_key_src[dik] & 2; if (!on && (cond_on)) key_set(dik, 2, 1); else if (on && (cond_off)) key_set(dik, 2, 0); } while (0)
    HYST(rt > 0.30f || ly < -0.45f, rt < 0.20f && ly > -0.30f, DIK_W);
    HYST(lt > 0.30f || ly > 0.45f, lt < 0.20f && ly < 0.30f, DIK_S);
    HYST(lx < -0.40f, lx > -0.25f, DIK_A);
    HYST(lx > 0.40f, lx < 0.25f, DIK_D);
    /* right stick -> mouse */
    float sx = stick(g_axis[SDL_GAMEPAD_AXIS_RIGHTX]), sy = stick(g_axis[SDL_GAMEPAD_AXIS_RIGHTY]);
    if (sx == 0 && sy == 0) return;
    float speed = 150.0f * g_set.pad_sens; /* pixels per second at full tilt */
    g_rel_acc_x += sx * speed * (float)dt;
    g_rel_acc_y += sy * speed * (float)dt;
    int dx = (int)g_rel_acc_x, dy = (int)g_rel_acc_y;
    if (!dx && !dy) return;
    g_rel_acc_x -= dx;
    g_rel_acc_y -= dy;
    in_push(IN_REL, (uint32_t)dx, (uint32_t)dy);
    if (!g_rel_mouse && bb_w) { /* also move the menu/UI cursor */
        if (g_vcur_x < 0) { g_vcur_x = bb_w / 2.0f; g_vcur_y = bb_h / 2.0f; }
        g_vcur_x += dx; g_vcur_y += dy;
        if (g_vcur_x < 0) g_vcur_x = 0;
        if (g_vcur_y < 0) g_vcur_y = 0;
        if (g_vcur_x > bb_w - 1) g_vcur_x = bb_w - 1;
        if (g_vcur_y > bb_h - 1) g_vcur_y = bb_h - 1;
        in_push(IN_CURSOR, (uint32_t)g_vcur_x, (uint32_t)g_vcur_y);
        /* keep the system pointer over the same spot so the cursor image follows */
        int ww, wh;
        SDL_GetWindowSize(g_window, &ww, &wh);
        float scx = (float)ww / bb_w, scy = (float)wh / bb_h, sc = scx < scy ? scx : scy;
        float ox = (ww - bb_w * sc) / 2, oy = (wh - bb_h * sc) / 2;
        SDL_WarpMouseInWindow(g_window, ox + g_vcur_x * sc, oy + g_vcur_y * sc);
    }
}

/* ---- game cursor (D3D SetCursorProperties) shown as the window's system cursor ---- */
static SDL_Cursor *g_game_cursor;
static int g_game_cursor_show = 1;
static void set_game_cursor(const uint32_t *hdr, const uint8_t *px)
{
    uint32_t hx = hdr[0], hy = hdr[1], w = hdr[2], h = hdr[3];
    if (!w || !h || w > 256 || h > 256) return;
    SDL_Surface *src = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ARGB8888, (void *)px, (int)w * 4);
    if (!src) return;
    float sc = 1.0f;
    int ww, wh;
    if (g_window && bb_w && SDL_GetWindowSizeInPixels(g_window, &ww, &wh)) {
        float a = (float)ww / bb_w, b = (float)wh / bb_h;
        sc = a < b ? a : b;
    }
    SDL_Surface *use = src;
    if (sc > 1.05f || sc < 0.95f) use = SDL_ScaleSurface(src, (int)(w * sc + 0.5f), (int)(h * sc + 0.5f), SDL_SCALEMODE_LINEAR);
    SDL_Cursor *c = use ? SDL_CreateColorCursor(use, (int)(hx * sc), (int)(hy * sc)) : NULL;
    if (use && use != src) SDL_DestroySurface(use);
    SDL_DestroySurface(src);
    if (!c) return;
    SDL_SetCursor(c);
    { static int n; if (n++ < 3) fprintf(stderr, "live: game cursor %ux%u (hotspot %u,%u) scale %.2f\n", w, h, hx, hy, sc); }
    if (g_game_cursor) SDL_DestroyCursor(g_game_cursor);
    g_game_cursor = c;
}
/* Mouse capture follows the game: while it hides the Windows cursor (user32 ShowCursor, seen by htamod -
   driving, cutscenes) the mouse is captured in relative mode - locked to the window, unlimited camera
   movement; while the game shows it (menus, dialogs), while the F1 menu is open or the window has no focus,
   it is a normal pointer. F10 overrides until the game's cursor state changes again. */
static void mouse_update(void)
{
    if (!g_window) return;
    int focus = (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    int game_wants = g_win_show >= 0 ? g_win_show == 0 : !g_game_cursor_show;
    int want = g_mouse_override == 2 ? 1 : g_mouse_override == 1 ? 0 : game_wants;
    if (!focus || g_menu_open) want = 0;
    if (want == g_rel_mouse) return;
    g_rel_mouse = want;
    SDL_SetWindowRelativeMouseMode(g_window, want);
    if (!want) { if (g_game_cursor_show) SDL_ShowCursor(); else SDL_HideCursor(); }
    fprintf(stderr, "live: mouse %s\n", want ? "captured" : "released");
}
static void game_mouse_mode(int clip, int show, int capture)
{
    fprintf(stderr, "live: game mouse mode clip %d show %d capture %d (frame %u)\n", clip, show, capture, g_last_frame);
    if (show != g_win_show) g_mouse_override = 0; /* menu opened / gameplay resumed: follow the game again */
    g_win_show = show;
    mouse_update();
}
static void show_game_cursor(int show)
{
    if (show != g_game_cursor_show) fprintf(stderr, "live: game cursor %s (frame %u)\n", show ? "shown" : "hidden", g_last_frame);
    g_game_cursor_show = show;
    if (!g_rel_mouse) { if (show) SDL_ShowCursor(); else SDL_HideCursor(); }
    mouse_update();
}

/* window coordinates -> game back-buffer pixels (same letterboxing as present_frame) */
static void window_to_game(float x, float y, uint32_t *gx, uint32_t *gy)
{
    int ww, wh;
    SDL_GetWindowSize(g_window, &ww, &wh);
    if (ww <= 0 || wh <= 0 || !bb_w || !bb_h) { *gx = *gy = 0; return; }
    float sx = (float)ww / bb_w, sy = (float)wh / bb_h, sc = sx < sy ? sx : sy;
    float ox = (ww - bb_w * sc) / 2, oy = (wh - bb_h * sc) / 2;
    float fx = (x - ox) / sc, fy = (y - oy) / sc;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx > bb_w - 1) fx = (float)bb_w - 1;
    if (fy > bb_h - 1) fy = (float)bb_h - 1;
    *gx = (uint32_t)fx;
    *gy = (uint32_t)fy;
}

static int handle_event(const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_EVENT_QUIT: return 0;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        int down = ev->type == SDL_EVENT_KEY_DOWN;
        if (down && ev->key.scancode == SDL_SCANCODE_F1) {
            g_menu_open = !g_menu_open;
            g_menu_dirty = 1;
            if (g_menu_open) release_all_keys();
            mouse_update();
            return 1;
        }
        if (g_menu_open) { /* the menu owns the keyboard while open */
            if (!down) return 1;
            switch (ev->key.scancode) {
            case SDL_SCANCODE_UP: menu_key(MK_UP); break;
            case SDL_SCANCODE_DOWN: menu_key(MK_DOWN); break;
            case SDL_SCANCODE_LEFT: menu_key(MK_LEFT); break;
            case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_RETURN: menu_key(MK_RIGHT); break;
            case SDL_SCANCODE_ESCAPE: menu_key(MK_CLOSE); break;
            default: break;
            }
            return 1;
        }
        if (down && ev->key.scancode == SDL_SCANCODE_F10 && !ev->key.repeat) {
            /* F10: release / capture by hand (until the game shows or hides its cursor again) */
            g_mouse_override = g_rel_mouse ? 1 : 2;
            mouse_update();
            return 1;
        }
        if (ev->key.repeat) return 1;
        key_set(sdl_to_dik(ev->key.scancode), 1, down);
        return 1;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!g_rel_mouse) {
            uint32_t gx, gy;
            window_to_game(ev->motion.x, ev->motion.y, &gx, &gy);
            in_push(IN_CURSOR, gx, gy);
        }
        int dx = (int)ev->motion.xrel, dy = (int)ev->motion.yrel;
        if (dx || dy) in_push(IN_REL, (uint32_t)dx, (uint32_t)dy);
        return 1;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        uint32_t bit = ev->button.button == SDL_BUTTON_LEFT ? 1 : ev->button.button == SDL_BUTTON_RIGHT ? 2 : ev->button.button == SDL_BUTTON_MIDDLE ? 4 : 0;
        if (!bit) return 1;
        if (!g_rel_mouse) { uint32_t gx, gy; window_to_game(ev->button.x, ev->button.y, &gx, &gy); in_push(IN_CURSOR, gx, gy); }
        g_mouse_btn = ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? (g_mouse_btn | bit) : (g_mouse_btn & ~bit);
        buttons_push();
        return 1;
    }
    case SDL_EVENT_MOUSE_WHEEL: in_push(IN_WHEEL, (uint32_t)(int)(ev->wheel.y * 120), 0); return 1;
    case SDL_EVENT_WINDOW_FOCUS_LOST: release_all_keys(); mouse_update(); return 1;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: mouse_update(); return 1;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!g_pad) { g_pad = SDL_OpenGamepad(ev->gdevice.which); if (g_pad) fprintf(stderr, "live: gamepad %s\n", SDL_GetGamepadName(g_pad)); }
        return 1;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (g_pad && SDL_GetGamepadID(g_pad) == ev->gdevice.which) { SDL_CloseGamepad(g_pad); g_pad = NULL; release_all_keys(); }
        return 1;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (ev->gaxis.axis < SDL_GAMEPAD_AXIS_COUNT) g_axis[ev->gaxis.axis] = ev->gaxis.value / 32767.0f;
        return 1;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        int down = ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (g_menu_open && down) { /* the pad drives the F1 menu while it is open */
            switch (ev->gbutton.button) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP: menu_key(MK_UP); break;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: menu_key(MK_DOWN); break;
            case SDL_GAMEPAD_BUTTON_DPAD_LEFT: menu_key(MK_LEFT); break;
            case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: case SDL_GAMEPAD_BUTTON_SOUTH: menu_key(MK_RIGHT); break;
            case SDL_GAMEPAD_BUTTON_EAST: case SDL_GAMEPAD_BUTTON_GUIDE: menu_key(MK_CLOSE); break;
            }
            return 1;
        }
        if (down && ev->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) { g_menu_open = 1; g_menu_dirty = 1; release_all_keys(); return 1; }
        int mb = pad_button_mouse(ev->gbutton.button);
        if (mb) { g_pad_btn = down ? (g_pad_btn | mb) : (g_pad_btn & ~mb); buttons_push(); return 1; }
        key_set(pad_button_dik(ev->gbutton.button), 2, down);
        return 1;
    }
    }
    return 1;
}

/* live: read records from the shared ring written by the game */
/* create the shared ring before the (slow) Vulkan/NGX init so the game finds it right away;
   host_ready is set only when the renderer can consume */
static uint8_t *g_ring_mem;
static int g_ring_fd;
static void ring_create(void)
{
    const char *path = "/dev/shm/hta_vk_ring";
    g_ring_fd = open(path, O_RDWR | O_CREAT, 0600);
    if (g_ring_fd < 0) die("open %s: %s", path, strerror(errno));
    if (ftruncate(g_ring_fd, RING_FILE_SIZE) != 0) die("ftruncate: %s", strerror(errno));
    g_ring_mem = mmap(NULL, RING_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_ring_fd, 0);
    if (g_ring_mem == MAP_FAILED) die("mmap ring failed");
    ring_header *rh = (ring_header *)g_ring_mem;
    memset(rh, 0, sizeof *rh);
    memset(g_ring_mem + RING_INPUT_OFFSET, 0, sizeof(ring_input));
    rh->magic = RING_MAGIC;
    rh->version = RING_VERSION;
    rh->data_size = RING_DATA_SIZE;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static void live_loop(void)
{
    const char *path = "/dev/shm/hta_vk_ring";
    int fd = g_ring_fd;
    uint8_t *mem = g_ring_mem;
    ring_header *rh = (ring_header *)mem;
    g_ring_hdr = rh;
    g_in = (ring_input *)(mem + RING_INPUT_OFFSET);
    const uint8_t *data = mem + RING_DATA_OFFSET;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    rh->host_ready = 1;
    settings_load();
    hd_init();
    relief_prebuild_all();
    if (g_set.fullscreen) SDL_SetWindowFullscreen(g_window, true);
    settings_save();
    fprintf(stderr, "live: waiting for the game (start it with HTA_STREAM=live)\n");
    int running = 1, attached = 0;
    double t_prev = now_s();
    while (running) {
        rh->host_heartbeat++;
        { double t = now_s(); pad_update(t - t_prev); t_prev = t; }
        SDL_Event ev;
        double te = now_s();
        while (SDL_PollEvent(&ev))
            if (!handle_event(&ev)) running = 0;
        g_f_events += now_s() - te;
        if (!attached && rh->game_attached == 1) { attached = 1; fprintf(stderr, "live: game attached\n"); }
        if (rh->game_attached == 2) { fprintf(stderr, "live: game stopped streaming\n"); break; }
        int budget = 4096; /* records per poll, keeps the window responsive */
        while (budget-- > 0) {
            uint64_t w = __atomic_load_n(&rh->wpos, __ATOMIC_ACQUIRE), r = rh->rpos;
            if (w == r) break;
            uint32_t off = (uint32_t)(r % RING_DATA_SIZE);
            if (RING_DATA_SIZE - off < 8 || *(const uint32_t *)(data + off) == RING_WRAP) {
                __atomic_store_n(&rh->rpos, r + (RING_DATA_SIZE - off), __ATOMIC_RELEASE);
                continue;
            }
            uint32_t op = *(const uint32_t *)(data + off), len = *(const uint32_t *)(data + off + 4);
            g_win_bytes += 8 + len;
            if (op < 64) { g_win_ops[op]++; g_win_opbytes[op] += len; }
            if (op != 0) process_record(op, len, data + off + 8);
            __atomic_store_n(&rh->rpos, r + 8 + len, __ATOMIC_RELEASE);
        }
        if (budget > 0) { double ti = now_s(); struct timespec ts = {0, 200000}; nanosleep(&ts, NULL); g_t_idle += now_s() - ti; g_f_idle += now_s() - ti; }
    }
    rh->host_ready = 0;
    munmap(mem, RING_FILE_SIZE);
    close(fd);
    unlink(path);
}

int main(int argc, char **argv)
{
    if (argc < 3) die("usage: hta_vk stream.bin out_dir [repo_root]\n       hta_vk --live [repo_root]");
    const uint8_t *d = NULL;
    struct stat st = {0};
    if (!strcmp(argv[1], "--live")) {
        g_live = 1;
        g_root = argv[2];
        ring_create();
    } else {
        g_outdir = argv[2];
        if (argc > 3) g_root = argv[3];
        mkdir(g_outdir, 0755);
        int fd = open(argv[1], O_RDONLY);
        if (fd < 0) die("open %s: %s", argv[1], strerror(errno));
        fstat(fd, &st);
        d = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (d == MAP_FAILED) die("mmap failed");
    }
    rs[168] = 0xF;
    init_vulkan();
    init_pipeline_layout();
    if (getenv("HTA_VK_FLAT")) {
        char path[1024];
        snprintf(path, sizeof path, "%s/out/flat.spv", g_root);
        size_t sn;
        uint32_t *spv = read_file(path, &sn);
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sn, .pCode = spv};
        CHECK(vkCreateShaderModule(dev, &ci, NULL, &g_flat));
    }
    {
        const char *names[2] = {"ffp.vert.spv", "ffp.frag.spv"};
        VkShaderModule mods[2];
        for (int i = 0; i < 2; i++) {
            char path[1024];
            snprintf(path, sizeof path, "%s/out/%s", g_root, names[i]);
            size_t sn;
            uint32_t *spv = read_file(path, &sn);
            if (!spv) die("missing %s (run make shaders)", path);
            VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sn, .pCode = spv};
            CHECK(vkCreateShaderModule(dev, &ci, NULL, &mods[i]));
            free(spv);
        }
        obj_t *v[2] = {&ffp_vs_xyz, &ffp_vs_rhw};
        for (int i = 0; i < 2; i++) {
            v[i]->id = 0xFFFF0001u + i;
            v[i]->kind = 4;
            v[i]->mod = mods[0];
            v[i]->nin = 4;
            v[i]->in_reg[3] = 3; v[i]->in_usage[3] = 3; v[i]->in_index[3] = 0;
            v[i]->in_reg[0] = 0; v[i]->in_usage[0] = i ? 9 : 0; v[i]->in_index[0] = 0;
            v[i]->in_reg[1] = 1; v[i]->in_usage[1] = 10; v[i]->in_index[1] = 0;
            v[i]->in_reg[2] = 2; v[i]->in_usage[2] = 5; v[i]->in_index[2] = 0;
        }
        ffp_ps.id = 0xFFFF0003u;
        ffp_ps.kind = 5;
        ffp_ps.mod = mods[1];
        ffp_ps.atex = 1; /* fixed function: alpha may come from stage 0 */
        memset(ffp_ps.atc, -1, sizeof ffp_ps.atc);
        ffp_ps.atc[0] = 0;
    }
    g_white = solid_image(0xFFFFFFFF, 0);
    g_black = solid_image(0xFF000000, 0);
    g_white_cube = solid_image(0xFFFFFFFF, 1);
    if (g_live) live_loop();
    else {
        if (getenv("HTA_VK_CFG")) settings_load(); /* test: the settings file of repo_root */
        hd_init();
        relief_prebuild_all();
        replay(d, st.st_size);
    }
    print_profile();
    if (g_hd_sync) { /* tests: let the thread finish, so that every hash is logged */
        hd_result r;
        while (hd_poll(&r, (size_t)-1, 1)) free(r.px);
    }
    hd_report("end");
    if (g_lt_n) fprintf(stderr, "looktime: scene GPU %.3f ms/frame over %u frames\n", g_lt_sum / g_lt_n, g_lt_n);
    if (g_lt_hn) fprintf(stderr, "looktime: headlight pass %.3f ms/frame over %u frames\n", g_lt_hsum / g_lt_hn, g_lt_hn);
    if (look_nrm_level()) fprintf(stderr, "look: relief %d/10: %u draws, %u shader variants, last sun day %.2f\n", look_nrm_level(), g_look_draws, g_look_variants, rt_day());
    vkDeviceWaitIdle(dev);
    /* no exit handlers: they unload the driver while its own threads still run (a crash now and then after all the work was done) */
    fflush(NULL);
    _exit(0);
}
