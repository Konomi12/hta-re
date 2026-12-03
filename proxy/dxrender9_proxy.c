/*
 * Logging proxy for Ex Machina's dxrender9.dll.
 *
 * Loads the original as dxrender9_orig.dll, calls its createIRenderer(host),
 * then replaces the returned object's vtable pointer with a copy whose entries
 * point at generated thunks (thunks.S). Each thunk records the call and jumps
 * to the original method with the stack untouched, so no signatures are needed.
 *
 * Output (next to the exe):
 *   render_trace.log   first N calls per method with raw stack dwords, startup sequence
 *   render_counts.tsv  per-method call counts, rewritten every few seconds and at exit
 */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NMETHODS 347
#define SEQ_LIMIT 4000     /* log every call for the first N calls (startup order) */
#define PER_METHOD 8       /* then at most this many detailed lines per method */
#define ARG_DWORDS 6

typedef void *(__cdecl *create_fn)(void *host);

void *rnd_orig_vtbl[NMETHODS];
extern void *rnd_thunks[NMETHODS];
static void *g_new_vtbl[NMETHODS];
static unsigned char g_argbytes[NMETHODS];
/* 64-bit: a 32-bit total wrapped negative after ~2^31 calls (hours of play) and "t <= SEQ_LIMIT" then
   logged every single call - render_trace.log grew by gigabytes and every call took the log lock */
static volatile LONG64 g_counts[NMETHODS];
static volatile LONG64 g_total;
static FILE *g_log;
static CRITICAL_SECTION g_cs;
static DWORD g_last_dump;

static void load_argbytes(void)
{
    /* generated from notes/irenderer_vtable.tsv (bytes of stack args per method) */
    FILE *f = fopen("irenderer_vtable.tsv", "r");
    char line[128];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        int idx, ab; unsigned addr;
        if (sscanf(line, "%d\t0x%x\t%d", &idx, &addr, &ab) == 3 && idx >= 0 && idx < NMETHODS)
            g_argbytes[idx] = (unsigned char)ab;
    }
    fclose(f);
}

static void dump_counts(void)
{
    FILE *f = fopen("render_counts.tsv", "w");
    if (!f) return;
    fprintf(f, "# total calls: %lld\n", (long long)g_total);
    for (int i = 0; i < NMETHODS; i++)
        if (g_counts[i]) fprintf(f, "%d\t0x%p\t%lld\n", i, rnd_orig_vtbl[i], (long long)g_counts[i]);
    fclose(f);
}

/* ---- frame capture: HTA_CAPTURE="300,900,1500" -> shot_<frame>.bmp before Present (m222) ---- */
#define M_PRESENT 222
#define DEVICE_OFFSET 0x100
static int g_dev_census;
static long g_capture_frames[32];
static int g_ncapture;
static long g_frame;

static void parse_capture_env(void)
{
    char buf[512];
    DWORD n = GetEnvironmentVariableA("HTA_CAPTURE", buf, sizeof buf);
    if (!n || n >= sizeof buf) return;
    for (char *t = strtok(buf, ","); t && g_ncapture < 32; t = strtok(NULL, ","))
        g_capture_frames[g_ncapture++] = atol(t);
}

static void write_bmp(const char *path, const uint8_t *bits, int pitch, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int row = w * 3, pad = (4 - row % 4) % 4, size = (row + pad) * h;
    uint8_t hdr[54] = {'B', 'M'};
    *(uint32_t *)(hdr + 2) = 54 + size; *(uint32_t *)(hdr + 10) = 54; *(uint32_t *)(hdr + 14) = 40;
    *(int32_t *)(hdr + 18) = w; *(int32_t *)(hdr + 22) = h; *(uint16_t *)(hdr + 26) = 1;
    *(uint16_t *)(hdr + 28) = 24; *(uint32_t *)(hdr + 34) = size;
    fwrite(hdr, 1, 54, f);
    uint8_t zero[3] = {0};
    for (int y = h - 1; y >= 0; y--) {
        const uint8_t *src = bits + (size_t)y * pitch;
        for (int x = 0; x < w; x++) fwrite(src + x * 4, 1, 3, f);   /* X8R8G8B8 -> BGR */
        fwrite(zero, 1, pad, f);
    }
    fclose(f);
}

static void capture(void *self)
{
    IDirect3DDevice9 *dev = *(IDirect3DDevice9 **)((char *)self + DEVICE_OFFSET);
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    D3DSURFACE_DESC d;
    D3DLOCKED_RECT lr;
    if (!dev || FAILED(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    IDirect3DSurface9_GetDesc(bb, &d);
    if ((d.Format == D3DFMT_X8R8G8B8 || d.Format == D3DFMT_A8R8G8B8) &&
        SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL)) &&
        SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(dev, bb, sys)) &&
        SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
        char name[64];
        snprintf(name, sizeof name, "shot_%06ld.bmp", g_frame);
        write_bmp(name, lr.pBits, lr.Pitch, d.Width, d.Height);
        IDirect3DSurface9_UnlockRect(sys);
    }
    if (sys) IDirect3DSurface9_Release(sys);
    IDirect3DSurface9_Release(bb);
}

/* ---- key injection: HTA_KEYS="300:13,320:13" -> post WM_KEYDOWN/UP(vk) to the game window at frame ---- */
static long g_key_frames[64];
static int g_key_vk[64];
static int g_nkeys;

static void parse_keys_env(void)
{
    char buf[1024];
    DWORD n = GetEnvironmentVariableA("HTA_KEYS", buf, sizeof buf);
    if (!n || n >= sizeof buf) return;
    for (char *t = strtok(buf, ","); t && g_nkeys < 64; t = strtok(NULL, ",")) {
        long fr; int vk; char h = 0;
        /* "frame:dik" taps the key; "frame:dik:h" holds it down (no release) */
        int n = sscanf(t, "%ld:%i:%c", &fr, &vk, &h);
        if (n >= 2) { g_key_frames[g_nkeys] = fr; g_key_vk[g_nkeys++] = (n == 3 && h == 'h') ? (vk | 0x10000) : vk; }
    }
}

static BOOL CALLBACK find_wnd(HWND w, LPARAM out)
{
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w)) { *(HWND *)out = w; return FALSE; }
    return TRUE;
}

/* Keep the game running without focus: the engine pauses on WM_ACTIVATEAPP(FALSE) and friends,
 * which made the live Vulkan window (or any other window) freeze it. HTA_KEEP_ACTIVE=0 disables. */
static WNDPROC g_orig_wndproc;
static HWND g_game_wnd;
static int g_keep_active = 1;
static LRESULT CALLBACK keep_active_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ACTIVATEAPP:
        if (!wp) return 0;
        break;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) return 0;
        break;
    case WM_KILLFOCUS:
        return 0;
    case WM_NCACTIVATE:
        if (!wp) return DefWindowProcA(w, msg, TRUE, lp); /* keep the caption active, skip the game */
        break;
    }
    return CallWindowProcA(g_orig_wndproc, w, msg, wp, lp);
}
static void keep_active_install(void)
{
    if (!g_keep_active || g_orig_wndproc) return;
    HWND w = NULL;
    EnumWindows(find_wnd, (LPARAM)&w);
    if (!w) return;
    g_game_wnd = w;
    g_orig_wndproc = (WNDPROC)SetWindowLongPtrA(w, GWLP_WNDPROC, (LONG_PTR)keep_active_proc);
    /* the game may already have seen a deactivation: tell it it is active again */
    PostMessageA(w, WM_ACTIVATEAPP, TRUE, 0);
    PostMessageA(w, WM_ACTIVATE, WA_ACTIVE, 0);
    if (g_log) fprintf(g_log, "# keep-active: subclassed window %p\n", (void *)w);
}

/* polls for the game window from its own thread, so it works even if the game is already paused */
static DWORD WINAPI keep_active_thread(LPVOID unused)
{
    (void)unused;
    for (int i = 0; i < 1200 && !g_orig_wndproc; i++) {
        keep_active_install();
        Sleep(50);
    }
    return 0;
}

/* Keys are DirectInput scancodes (DIK_*), injected through the input proxy
 * (input_di8.dll export hta_inject_key). Press now, release a few frames later. */
typedef int(__cdecl *inject_fn)(int dik, int pressed);
static int g_release_dik[8];
static long g_release_frame[8];

static void inject_key(int dik)
{
    static inject_fn inj;
    if (!inj) {
        HMODULE h = GetModuleHandleA("input_di8.dll");
        if (h) inj = (inject_fn)GetProcAddress(h, "hta_inject_key");
    }
    int hold = dik & 0x10000;
    dik &= 0xFFFF;
    int ok = inj ? inj(dik, 1) : 0;
    for (int i = 0; i < 8 && !hold; i++)
        if (!g_release_frame[i]) { g_release_frame[i] = g_frame + 4; g_release_dik[i] = dik; break; }
    if (g_log) fprintf(g_log, "# frame %ld: inject DIK 0x%02x -> %s\n", g_frame, dik, ok ? "ok" : "NO INPUT PROXY");
}

static void release_keys(void)
{
    static inject_fn inj;
    if (!inj) {
        HMODULE h = GetModuleHandleA("input_di8.dll");
        if (h) inj = (inject_fn)GetProcAddress(h, "hta_inject_key");
    }
    for (int i = 0; i < 8; i++)
        if (g_release_frame[i] && g_release_frame[i] <= g_frame) {
            if (inj) inj(g_release_dik[i], 0);
            g_release_frame[i] = 0;
        }
}

/* ---- mouse: HTA_MOUSE="frame:dx:dy:buttons,..." via input proxy hta_mouse ---- */
typedef int(__cdecl *mouse_fn)(int dx, int dy, int buttons);
static long g_mouse_frame[64];
static int g_mouse_dx[64], g_mouse_dy[64], g_mouse_btn[64];
static int g_nmouse;

static void parse_mouse_env(void)
{
    char buf[2048];
    DWORD n = GetEnvironmentVariableA("HTA_MOUSE", buf, sizeof buf);
    if (!n || n >= sizeof buf) return;
    for (char *t = strtok(buf, ","); t && g_nmouse < 64; t = strtok(NULL, ",")) {
        if (sscanf(t, "%ld:%d:%d:%i", &g_mouse_frame[g_nmouse], &g_mouse_dx[g_nmouse],
                   &g_mouse_dy[g_nmouse], &g_mouse_btn[g_nmouse]) == 4)
            g_nmouse++;
    }
}

static void do_mouse(int i)
{
    static mouse_fn fn;
    if (!fn) {
        HMODULE h = GetModuleHandleA("input_di8.dll");
        if (h) fn = (mouse_fn)GetProcAddress(h, "hta_mouse");
    }
    int ok = fn ? fn(g_mouse_dx[i], g_mouse_dy[i], g_mouse_btn[i]) : 0;
    if (g_log) fprintf(g_log, "# frame %ld: mouse %d %d btn %d -> %s\n", g_frame, g_mouse_dx[i], g_mouse_dy[i],
                       g_mouse_btn[i], ok ? "ok" : "NO INPUT PROXY");
}

/* ---- cursor: HTA_CURSOR="frame:x:y,..." posts WM_MOUSEMOVE (windowed mode takes the
 * cursor position from window messages; buttons come from DirectInput) ---- */
static long g_cur_frame[64];
static int g_cur_x[64], g_cur_y[64];
static int g_ncur;

static void parse_cursor_env(void)
{
    char buf[2048];
    DWORD n = GetEnvironmentVariableA("HTA_CURSOR", buf, sizeof buf);
    if (!n || n >= sizeof buf) return;
    for (char *t = strtok(buf, ","); t && g_ncur < 64; t = strtok(NULL, ","))
        if (sscanf(t, "%ld:%d:%d", &g_cur_frame[g_ncur], &g_cur_x[g_ncur], &g_cur_y[g_ncur]) == 3) g_ncur++;
}

static void do_cursor(int i)
{
    HWND w = NULL;
    EnumWindows(find_wnd, (LPARAM)&w);
    if (w) PostMessageA(w, WM_MOUSEMOVE, 0, MAKELPARAM(g_cur_x[i], g_cur_y[i]));
    if (g_log) fprintf(g_log, "# frame %ld: cursor %d,%d -> %s\n", g_frame, g_cur_x[i], g_cur_y[i], w ? "ok" : "no window");
}

/* ---- widescreen (Hor+): m198 = SetProjection(const float m[16]) ----
 * Cameras build projections from data FovX/FovY (120/90) tuned for 4:3, so on
 * wider screens the image stretches. Keep the vertical FOV and widen the
 * horizontal one: m[0] *= (4/3) / aspect. Matrices that already match the
 * screen aspect (a few render-to-texture paths use width/height) are left alone.
 * We hand the renderer a corrected copy; the game's own matrix is untouched.
 * HTA_WIDESCREEN=0 disables. */
#define M_SET_PROJECTION 198
static float g_proj_buf[8][16];
static int g_proj_slot;
static float g_aspect;
static int g_widescreen = 1;

static float screen_aspect(void *self)
{
    if (g_aspect > 0) return g_aspect;
    IDirect3DDevice9 *dev = *(IDirect3DDevice9 **)((char *)self + DEVICE_OFFSET);
    IDirect3DSurface9 *bb = NULL;
    D3DSURFACE_DESC d;
    if (dev && SUCCEEDED(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
        IDirect3DSurface9_GetDesc(bb, &d);
        IDirect3DSurface9_Release(bb);
        if (d.Height) g_aspect = (float)d.Width / (float)d.Height;
        if (g_log) fprintf(g_log, "# backbuffer %ux%u aspect %.4f\n", d.Width, d.Height, g_aspect);
    }
    return g_aspect;
}

static void fix_projection(void *self, uint32_t *args)
{
    const float *m = (const float *)(uintptr_t)args[0];
    if (!m) return;
    if (m[3] != 0.0f || m[11] < 0.99f || m[11] > 1.01f || m[15] != 0.0f || m[0] <= 0.0f) return;
    float aspect = screen_aspect(self);
    if (aspect < 1.34f) return;                      /* 4:3 or narrower: nothing to do */
    float ratio = m[5] / m[0];
    if (ratio > aspect - 0.02f && ratio < aspect + 0.02f) return;  /* already screen-correct */
    float *dst = g_proj_buf[g_proj_slot++ & 7];
    memcpy(dst, m, sizeof(float) * 16);
    dst[0] = m[0] * (4.0f / 3.0f) / aspect;
    args[0] = (uint32_t)(uintptr_t)dst;              /* original reads our copy */
}

/* ---- IDirect3DDevice9 census + shader bytecode dump (input for the Vulkan backend) ---- */
#define DEV_METHODS 119
void *dev_orig_vtbl[DEV_METHODS];
extern void *dev_thunks[DEV_METHODS];
static void *g_dev_vtbl[DEV_METHODS];
static volatile LONG g_dev_counts[DEV_METHODS];
static void *g_hooked_dev;

static void dump_shader(const char *kind, const uint32_t *code)
{
    if (!code) return;
    size_t n = 0;
    while (n < 65536 && code[n] != 0x0000FFFF) n++;
    n++;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n * 4; i++) h = (h ^ ((const uint8_t *)code)[i]) * 16777619u;
    char path[MAX_PATH];
    CreateDirectoryA("shader_dump", NULL);
    snprintf(path, sizeof path, "shader_dump\\%s_%08x.bin", kind, h);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(code, 4, n, f); fclose(f); }
}

void __cdecl dev_log_call(int idx, uint32_t *args)
{
    InterlockedIncrement(&g_dev_counts[idx]);
    if (idx == 91) dump_shader("vs", (const uint32_t *)(uintptr_t)args[1]);
    else if (idx == 106) dump_shader("ps", (const uint32_t *)(uintptr_t)args[1]);
}

static void dump_dev_counts(void)
{
    FILE *f = fopen("device_counts.tsv", "w");
    if (!f) return;
    for (int i = 0; i < DEV_METHODS; i++)
        if (g_dev_counts[i]) fprintf(f, "%d\t%ld\n", i, g_dev_counts[i]);
    fclose(f);
}

void stream_install(void **vtbl, IDirect3DDevice9 *dev);

static void hook_device(void *self)
{
    void *dev = *(void **)((char *)self + DEVICE_OFFSET);
    if (!dev || dev == g_hooked_dev) return;
    void **vt = *(void ***)dev;
    if (vt == g_dev_vtbl) return;
    for (int i = 0; i < DEV_METHODS; i++) { dev_orig_vtbl[i] = vt[i]; g_dev_vtbl[i] = dev_thunks[i]; }
    stream_install(g_dev_vtbl, dev);
    *(void ***)dev = g_dev_vtbl;
    g_hooked_dev = dev;
    if (g_log) fprintf(g_log, "# device %p hooked\n", dev);
}

void __cdecl rnd_log_call(void *self, int idx, uint32_t *args)
{
    if (g_dev_census && !g_hooked_dev) hook_device(self);
    if (idx == M_SET_PROJECTION) {
        static int nlog;
        const float *m = (const float *)(uintptr_t)args[0];
        if (g_log && m && nlog < 40 && (nlog++ % 4) == 0)
            fprintf(g_log, "# proj m0=%.4f m5=%.4f m5/m0=%.4f screen=%.4f\n", m[0], m[5], m[5] / m[0], screen_aspect(self));
    }
    if (idx == M_SET_PROJECTION && g_widescreen) fix_projection(self, args);
    if (idx == M_PRESENT) {
        g_frame++;
        if (!g_orig_wndproc) keep_active_install();
        {   /* frame timing: every 120 frames -> render_trace.log */
            static LARGE_INTEGER f, t0;
            LARGE_INTEGER t;
            if (!f.QuadPart) QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t);
            if (g_frame % 120 == 0) {
                if (t0.QuadPart && g_log) {
                    double ms = (double)(t.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart / 120;
                    fprintf(g_log, "# perf frame %ld: %.1f ms/frame (%.0f fps)\n", g_frame, ms, 1000.0 / ms);
                    fflush(g_log);
                }
                t0 = t;
            }
        }
        for (int i = 0; i < g_ncur; i++)
            if (g_cur_frame[i] == g_frame) do_cursor(i);
        for (int i = 0; i < g_nmouse; i++)
            if (g_mouse_frame[i] == g_frame) do_mouse(i);
        for (int i = 0; i < g_ncapture; i++)
            if (g_capture_frames[i] == g_frame) capture(self);
        release_keys();
        for (int i = 0; i < g_nkeys; i++)
            if (g_key_frames[i] == g_frame) inject_key(g_key_vk[i]);
    }
    LONG64 n = InterlockedIncrement64(&g_counts[idx]);
    LONG64 t = InterlockedIncrement64(&g_total);
    if (t <= SEQ_LIMIT || n <= PER_METHOD) {
        int nargs = g_argbytes[idx] / 4;
        if (nargs > ARG_DWORDS) nargs = ARG_DWORDS;
        EnterCriticalSection(&g_cs);
        if (g_log) {
            fprintf(g_log, "%lld\tm%d\tthis=%p\tn=%lld", (long long)t, idx, self, (long long)n);
            for (int a = 0; a < nargs; a++) fprintf(g_log, "\t%08x", args[a]);
            fputc('\n', g_log);
            if (t % 256 == 0) fflush(g_log);
        }
        LeaveCriticalSection(&g_cs);
    }
    if ((t & 0xFFF) == 0) {
        DWORD now = GetTickCount();
        if (now - g_last_dump > 3000) {
            g_last_dump = now;
            EnterCriticalSection(&g_cs);
            dump_counts();
            if (g_dev_census) dump_dev_counts();
            if (g_log) fflush(g_log);
            LeaveCriticalSection(&g_cs);
        }
    }
}

__declspec(dllexport) void *__cdecl createIRenderer(void *host)
{
    HMODULE h = LoadLibraryA("dxrender9_orig.dll");
    if (!h) { MessageBoxA(NULL, "dxrender9_orig.dll not found", "proxy", MB_OK); return NULL; }
    create_fn create = (create_fn)GetProcAddress(h, "createIRenderer");
    if (!create) return NULL;
    void *obj = create(host);
    if (!obj) return NULL;

    void **vt = *(void ***)obj;
    for (int i = 0; i < NMETHODS; i++) {
        rnd_orig_vtbl[i] = vt[i];
        g_new_vtbl[i] = rnd_thunks[i];
    }
    *(void ***)obj = g_new_vtbl;   /* object layout untouched, only the vptr changes */
    if (g_keep_active) CloseHandle(CreateThread(NULL, 0, keep_active_thread, NULL, 0, NULL));

    if (g_log) fprintf(g_log, "# createIRenderer(host=%p) -> obj=%p orig_vtbl=%p\n", host, obj, (void *)vt);
    return obj;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_cs);
        g_log = fopen("render_trace.log", "w");
        load_argbytes();
        parse_capture_env();
        parse_keys_env();
        parse_mouse_env();
        parse_cursor_env();
        {
            char ws[8];
            /* Hor+ now lives in htamod.dll (game-side, culling included); the old
               renderer-side matrix fix stays available as HTA_WIDESCREEN=1 */
            g_widescreen = GetEnvironmentVariableA("HTA_WIDESCREEN", ws, sizeof ws) && ws[0] == '1';
            if (GetEnvironmentVariableA("HTA_DEVICE_CENSUS", ws, sizeof ws) && ws[0] == '1') g_dev_census = 1;
            if (GetEnvironmentVariableA("HTA_STREAM", ws, sizeof ws)) g_dev_census = 1;
            if (GetEnvironmentVariableA("HTA_KEEP_ACTIVE", ws, sizeof ws) && ws[0] == '0') g_keep_active = 0;
        }
        g_last_dump = GetTickCount();
    } else if (reason == DLL_PROCESS_DETACH) {
        dump_counts();
        if (g_dev_census) dump_dev_counts();
        if (g_log) { fclose(g_log); g_log = NULL; }
    }
    return TRUE;
}
