/*
 * D3D9 command stream recorder (input for the hta-vk Vulkan host).
 *
 * HTA_STREAM="first:count" records device calls of frames [first, first+count) to
 * hta_stream.bin. At the first recorded frame the full device state is dumped through the
 * Get* methods; resources (buffers, textures, shaders, declarations) are sent lazily the first
 * time they are bound, and re-sent when the game locked them since (dynamic buffers/textures).
 * Objects are not kept alive: Release is hooked per class and a released object is removed from the
 * table and announced with ST_DESTROY (keeping everything alive leaked memory until the 32-bit game
 * slowed to a crawl after a while).
 *
 * Record: u32 op, u32 payload_bytes, payload. Ops: see vk/host/stream.h.
 */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <initguid.h>
#include "../vk/host/stream.h"
#include "../vk/host/ring.h"
DEFINE_GUID(IID_HTA_Tex9, 0x85c31227, 0x3de5, 0x4f00, 0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5);
DEFINE_GUID(IID_HTA_Cube9, 0xfff32f81, 0xd953, 0x473a, 0x92, 0x23, 0x93, 0xd6, 0x52, 0xab, 0xa9, 0x3f);

extern void *dev_orig_vtbl[119];

static FILE *g_out;
static ring_header *g_ring; /* live mode */
static uint8_t *g_ring_data;
static int g_live;
static void send_cursor(void);
/* game-side profile (live): QPC ticks per category, written to stream_perf.log every 120 frames */
static LARGE_INTEGER g_qf;
static LONGLONG g_p_wait, g_p_ring, g_p_flush, g_p_rec;
static LONGLONG g_p_op[64]; static LONG g_n_op[64];
static LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static ring_input *g_in;
static int g_no_d3d_draw; /* live: the Vulkan window is the only output */
#define SKIP_D3D (g_no_d3d_draw && g_live && g_active)

/* ---- input from the Vulkan window ---- */
typedef int(__cdecl *inj_key_fn)(int, int);
typedef int(__cdecl *inj_mouse_fn)(int, int, int);
typedef int(__cdecl *inj_wheel_fn)(int);
static inj_key_fn p_key;
static inj_mouse_fn p_mouse;
static inj_wheel_fn p_wheel;
static int g_buttons;
static HWND g_wnd;
static BOOL CALLBACK find_game_wnd(HWND w, LPARAM out)
{
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w)) { *(HWND *)out = w; return FALSE; }
    return TRUE;
}
static void pump_input(void)
{
    if (!g_in) return;
    if (!p_key) {
        HMODULE h = GetModuleHandleA("input_di8.dll");
        if (h) {
            p_key = (inj_key_fn)GetProcAddress(h, "hta_inject_key");
            p_mouse = (inj_mouse_fn)GetProcAddress(h, "hta_mouse");
            p_wheel = (inj_wheel_fn)GetProcAddress(h, "hta_mouse_wheel");
        }
    }
    if (!g_wnd) EnumWindows(find_game_wnd, (LPARAM)&g_wnd);
    uint32_t head = g_in->head;
    MemoryBarrier();
    while (g_in->tail != head) {
        uint32_t i = g_in->tail % RING_INPUT_EVENTS;
        uint32_t t = g_in->ev[i].type, a = g_in->ev[i].a, b = g_in->ev[i].b;
        switch (t) {
        case IN_KEY: if (p_key) p_key((int)a, (int)b); break;
        case IN_CURSOR:
            if (g_wnd) PostMessageA(g_wnd, WM_MOUSEMOVE, (g_buttons & 1 ? MK_LBUTTON : 0) | (g_buttons & 2 ? MK_RBUTTON : 0), MAKELPARAM(a, b));
            break;
        case IN_REL: if (p_mouse) p_mouse((int)a, (int)b, g_buttons); break;
        case IN_BUTTONS: g_buttons = (int)a; if (p_mouse) p_mouse(0, 0, g_buttons); break;
        case IN_WHEEL: if (p_wheel) p_wheel((int)a); break;
        }
        MemoryBarrier();
        g_in->tail++;
    }
}

/* hide the (now empty) D3D9 window: off-screen, never activated */
static void hide_game_window(void)
{
    static int done;
    if (done || !g_wnd) return;
    done = 1;
    SetWindowPos(g_wnd, HWND_BOTTOM, -20000, -20000, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
}
static int g_first = -1, g_count, g_frame, g_active, g_done;
static CRITICAL_SECTION g_scs;
static IDirect3DDevice9 *g_dev;

/* ---------- object table ---------- */
typedef struct {
    void *obj;
    int sent;
    volatile LONG dirty;
    void *lk_ptr; /* write-through of buffer locks: pointer/range of the current lock */
    UINT lk_off, lk_size;
    DWORD lk_flags;
    /* The real lock pointer is write-combined GPU memory: reading it back is ~10 MB/s and made
     * streaming crawl. The game writes into this RAM shadow instead; Unlock copies it out. */
    uint8_t *shadow;
    UINT shadow_size;
    void *real_ptr;
    int idx;            /* position in g_objs */
    uint32_t kind;      /* host object kind, 0 = unknown yet */
    void *container;    /* surfaces: owning texture */
    uint32_t sdesc[4];  /* surfaces: width, height, format, usage as sent */
    int dead;           /* released by the game but maybe still bound: destroyed once unbound */
} objinfo;
static objinfo **g_objs;   /* all objects (stable pointers) */
static int g_nobjs, g_capobjs;
static objinfo **g_hash;  /* open-addressing table keyed by the D3D object pointer */
static uint32_t g_hcap;

static uint32_t hslot(void *p, uint32_t cap) { return (uint32_t)(((uintptr_t)p >> 3) * 2654435761u) & (cap - 1); }
#define TOMB ((objinfo *)1)
static uint32_t g_ntomb;

static void hash_insert(objinfo *o)
{
    uint32_t i = hslot(o->obj, g_hcap);
    while (g_hash[i] && g_hash[i] != TOMB) i = (i + 1) & (g_hcap - 1);
    if (g_hash[i] == TOMB) g_ntomb--;
    g_hash[i] = o;
}

/* constant time lookup: the linear scan made every draw O(objects) and the game crawl in big levels */
static objinfo *find_obj(void *p, int create)
{
    if (g_hcap) {
        uint32_t i = hslot(p, g_hcap);
        while (g_hash[i]) {
            if (g_hash[i] != TOMB && g_hash[i]->obj == p) return g_hash[i];
            i = (i + 1) & (g_hcap - 1);
        }
    }
    if (!create) return NULL;
    if ((uint32_t)(g_nobjs + 1 + g_ntomb) * 2 > g_hcap) {
        uint32_t ncap = g_hcap ? ((uint32_t)(g_nobjs + 1) * 4 > g_hcap ? g_hcap * 2 : g_hcap) : 4096;
        g_ntomb = 0;
        free(g_hash);
        g_hash = calloc(ncap, sizeof *g_hash);
        g_hcap = ncap;
        for (int k = 0; k < g_nobjs; k++) hash_insert(g_objs[k]);
    }
    if (g_nobjs == g_capobjs) {
        g_capobjs = g_capobjs ? g_capobjs * 2 : 1024;
        g_objs = realloc(g_objs, g_capobjs * sizeof *g_objs);
    }
    objinfo *o = calloc(1, sizeof *o);
    o->obj = p;
    o->idx = g_nobjs;
    g_objs[g_nobjs++] = o;
    hash_insert(o);
    return o;
}

static void rec(uint32_t op, const void *a, uint32_t na, const void *b, uint32_t nb);
static int g_recording(void);
/* the game released the object: forget it (call with g_scs held) */
static void forget_obj(void *p)
{
    if (!g_hcap) return;
    uint32_t i = hslot(p, g_hcap);
    while (g_hash[i]) {
        if (g_hash[i] != TOMB && g_hash[i]->obj == p) {
            objinfo *o = g_hash[i];
            g_hash[i] = TOMB;
            g_ntomb++;
            g_objs[o->idx] = g_objs[--g_nobjs];
            g_objs[o->idx]->idx = o->idx;
            if (o->sent && o->kind && g_recording()) {
                uint32_t h[2] = {(uint32_t)(uintptr_t)p, o->kind};
                rec(ST_DESTROY, h, sizeof h, NULL, 0);
            }
            if (o->kind == 3) { /* texture: its surfaces die with it */
                for (int k = g_nobjs - 1; k >= 0; k--)
                    if (g_objs[k]->container == p) forget_obj(g_objs[k]->obj);
            }
            free(o->shadow);
            free(o);
            return;
        }
        i = (i + 1) & (g_hcap - 1);
    }
}

/* ---------- writer ---------- */
/* live: wait until `need` bytes are free; gives up (and stops streaming) if the host stalls */
static int ring_wait_(uint64_t need);
static int ring_wait(uint64_t need)
{
    if (g_ring->data_size - (g_ring->wpos - g_ring->rpos) >= need) return 1;
    LONGLONG t = qpc();
    int r = ring_wait_(need);
    g_p_ring += qpc() - t;
    return r;
}
static int ring_wait_(uint64_t need)
{
    DWORD start = GetTickCount();
    uint32_t hb = g_ring->host_heartbeat;
    while (g_ring->data_size - (g_ring->wpos - g_ring->rpos) < need) {
        if (g_ring->host_heartbeat != hb) { hb = g_ring->host_heartbeat; start = GetTickCount(); }
        if (GetTickCount() - start > 30000 || !g_ring->host_ready) {
            g_ring->game_attached = 2; /* host gone: the game keeps running on D3D9 alone */
            g_live = 0;
            g_active = 0;
            g_done = 1;
            return 0;
        }
        Sleep(0);
    }
    return 1;
}

static void ring_rec(uint32_t op, const void *a, uint32_t na, const void *b, uint32_t nb)
{
    uint32_t size = g_ring->data_size;
    uint32_t need = (8 + na + nb + 3) & ~3u;
    if (need > size / 2) return; /* cannot happen with the 256 MB ring; never block forever */
    uint64_t w = g_ring->wpos;
    uint32_t off = (uint32_t)(w % size);
    if (off + need > size) {
        if (!ring_wait(size - off)) return;
        if (size - off >= 8) *(uint32_t *)(g_ring_data + off) = RING_WRAP;
        w += size - off;
        MemoryBarrier();
        g_ring->wpos = w;
        off = 0;
    }
    if (!ring_wait(need)) return;
    uint8_t *dst = g_ring_data + off;
    uint32_t h[2] = {op, need - 8};
    memcpy(dst, h, 8);
    if (na) memcpy(dst + 8, a, na);
    if (nb) memcpy(dst + 8 + na, b, nb);
    MemoryBarrier();
    g_ring->wpos = w + need;
}

static void rec(uint32_t op, const void *a, uint32_t na, const void *b, uint32_t nb)
{
    if (g_live) {
        LONGLONG t = qpc(); ring_rec(op, a, na, b, nb); LONGLONG d = qpc() - t;
        g_p_rec += d;
        if (op < 64) { g_p_op[op] += d; g_n_op[op]++; }
        return;
    }
    if (!g_out) return;
    uint32_t h[2] = {op, na + nb};
    fwrite(h, 4, 2, g_out);
    if (na) fwrite(a, 1, na, g_out);
    if (nb) fwrite(b, 1, nb, g_out);
}
#define REC(op, ...)                                                       \
    do {                                                                   \
        uint32_t _v[] = {__VA_ARGS__};                                     \
        rec(op, _v, sizeof _v, NULL, 0);                                   \
    } while (0)

/* ---------- original device methods ---------- */
#define ORIG(idx, type) ((type)dev_orig_vtbl[idx])
typedef HRESULT(WINAPI *pf_lockvb)(IDirect3DVertexBuffer9 *, UINT, UINT, void **, DWORD);
typedef HRESULT(WINAPI *pf_unlockvb)(IDirect3DVertexBuffer9 *);
typedef HRESULT(WINAPI *pf_lockib)(IDirect3DIndexBuffer9 *, UINT, UINT, void **, DWORD);
typedef HRESULT(WINAPI *pf_unlockib)(IDirect3DIndexBuffer9 *);
typedef HRESULT(WINAPI *pf_locktex)(IDirect3DTexture9 *, UINT, D3DLOCKED_RECT *, const RECT *, DWORD);
typedef HRESULT(WINAPI *pf_lockcube)(IDirect3DCubeTexture9 *, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT *, const RECT *, DWORD);

/* resource vtables are shared per class: patch Lock in place to mark objects dirty */
static pf_lockvb o_lockvb;
static pf_lockib o_lockib;
static pf_unlockvb o_unlockvb;
static pf_unlockib o_unlockib;
static pf_locktex o_locktex;
static pf_lockcube o_lockcube;

/* Hooks run on the game's own threads (e.g. the video thread updating a texture) and must never
 * wait for g_scs: the render thread may hold it while calling into D3D on the same resource.
 * If the lock is busy, the object goes to a lock-free pending list, applied later under g_scs. */
#define PENDING_MAX 4096
static void *volatile g_pending[PENDING_MAX];
static volatile LONG g_npending;
static void pending_add(void *p)
{
    LONG i = InterlockedIncrement(&g_npending) - 1;
    if (i < PENDING_MAX) g_pending[i] = p;
}
static void *volatile g_dead[PENDING_MAX];
static volatile LONG g_ndead;
static void pending_apply(void) /* call with g_scs held */
{
    LONG nd = InterlockedExchange(&g_ndead, 0);
    if (nd > PENDING_MAX) nd = PENDING_MAX; /* lost entries only cost a stale table entry */
    for (LONG i = 0; i < nd; i++) { objinfo *o = find_obj(g_dead[i], 0); if (o && o->kind != 7) o->dead = 1; }
    LONG n = InterlockedExchange(&g_npending, 0);
    if (n > PENDING_MAX) {
        /* overflow: everything may be stale - resend all on next use */
        for (int i = 0; i < g_nobjs; i++) g_objs[i]->dirty = 1;
        return;
    }
    for (LONG i = 0; i < n; i++) {
        objinfo *o = find_obj(g_pending[i], 0);
        if (o) o->dirty = 1;
    }
}
static void mark_dirty(void *p)
{
    if (!TryEnterCriticalSection(&g_scs)) { pending_add(p); return; }
    objinfo *o = find_obj(p, 0);
    if (o) o->dirty = 1;
    LeaveCriticalSection(&g_scs);
}
/* Buffers already known to the host get their written range forwarded at Unlock - no read-back
 * (reading a dynamic D3D9 buffer forces a GPU sync in Wine and made streaming crawl). */
static int g_recording(void);
static void rec(uint32_t op, const void *a, uint32_t na, const void *b, uint32_t nb);
static FILE *g_dbg;
#define DBG(...) do { if (g_dbg) { fprintf(g_dbg, "%lu ", GetCurrentThreadId()); fprintf(g_dbg, __VA_ARGS__); fflush(g_dbg); } } while (0)
/* active shadowed locks of this thread (lock-free lookup at Unlock); objinfo pointers are stable */
static __thread struct { void *buf; objinfo *o; } tl_locks[8];

/* returns the pointer the game should write to (shadow) or the real pointer unchanged */
static void *lock_begin(void *b, UINT off, UINT size, UINT total, void *ptr, DWORD f)
{
    if (f & D3DLOCK_READONLY) return ptr;
    DBG("lock_begin %p enter\n", b);
    if (!TryEnterCriticalSection(&g_scs)) { pending_add(b); return ptr; }
    DBG("lock_begin %p got cs\n", b);
    objinfo *o = find_obj(b, 0);
    void *ret = ptr;
    if (o) {
        if (o->sent && g_recording() && ptr && off < total && !o->lk_ptr) {
            if (o->shadow_size < total) {
                free(o->shadow);
                o->shadow = calloc(1, total);
                o->shadow_size = o->shadow ? total : 0;
            }
            if (o->shadow) {
                o->lk_off = off;
                o->lk_size = (size && off + size <= total) ? size : total - off;
                o->lk_flags = f;
                o->real_ptr = ptr;
                o->lk_ptr = o->shadow + off;
                ret = o->lk_ptr;
                int slot = -1;
                for (int i = 0; i < 8; i++) if (!tl_locks[i].buf) { slot = i; break; }
                if (slot >= 0) { tl_locks[slot].buf = b; tl_locks[slot].o = o; }
                else { /* too many nested locks on this thread: no shadow */
                    o->lk_ptr = NULL; o->real_ptr = NULL; o->dirty = 1; ret = ptr;
                }
            } else {
                o->dirty = 1;
            }
        } else {
            o->dirty = 1;
        }
    }
    LeaveCriticalSection(&g_scs);
    return ret;
}
static void lock_end(void *b, uint32_t op)
{
    objinfo *o = NULL;
    for (int i = 0; i < 8; i++)
        if (tl_locks[i].buf == b) { o = tl_locks[i].o; tl_locks[i].buf = NULL; tl_locks[i].o = NULL; break; }
    if (!o || !o->lk_ptr) return;
    /* always hand the game's data to the real D3D buffer (RAM -> GPU, writes only) */
    if (o->real_ptr) memcpy(o->real_ptr, o->lk_ptr, o->lk_size);
    if (TryEnterCriticalSection(&g_scs)) {
        if (g_recording()) {
            uint32_t h[3] = {(uint32_t)(uintptr_t)b, o->lk_off, o->lk_flags};
            rec(op, h, sizeof h, o->lk_ptr, o->lk_size);
        } else {
            o->dirty = 1;
        }
        LeaveCriticalSection(&g_scs);
    } else {
        pending_add(b); /* forwarded later as a full resend */
    }
    o->lk_ptr = NULL;
    o->real_ptr = NULL;
}

static HRESULT WINAPI h_lockvb(IDirect3DVertexBuffer9 *b, UINT o, UINT s, void **p, DWORD f)
{
    DBG("h_lockvb %p off %u size %u flags %lx\n", b, o, s, f);
    HRESULT hr = o_lockvb(b, o, s, p, f);
    DBG("h_lockvb %p orig returned %lx\n", b, hr);
    if (SUCCEEDED(hr)) {
        D3DVERTEXBUFFER_DESC d;
        IDirect3DVertexBuffer9_GetDesc(b, &d);
        if (p) *p = lock_begin(b, o, s, d.Size, *p, f);
    }
    return hr;
}
static HRESULT WINAPI h_unlockvb(IDirect3DVertexBuffer9 *b)
{
    lock_end(b, ST_VB_UPDATE);
    DBG("h_unlockvb %p calling orig\n", b);
    HRESULT hr = o_unlockvb(b);
    DBG("h_unlockvb %p done\n", b);
    return hr;
}
static HRESULT WINAPI h_lockib(IDirect3DIndexBuffer9 *b, UINT o, UINT s, void **p, DWORD f)
{
    HRESULT hr = o_lockib(b, o, s, p, f);
    if (SUCCEEDED(hr)) {
        D3DINDEXBUFFER_DESC d;
        IDirect3DIndexBuffer9_GetDesc(b, &d);
        if (p) *p = lock_begin(b, o, s, d.Size, *p, f);
    }
    return hr;
}
static HRESULT WINAPI h_unlockib(IDirect3DIndexBuffer9 *b)
{
    lock_end(b, ST_IB_UPDATE);
    return o_unlockib(b);
}
static HRESULT WINAPI h_locktex(IDirect3DTexture9 *t, UINT l, D3DLOCKED_RECT *r, const RECT *rc, DWORD f)
{
    if (!(f & D3DLOCK_READONLY)) mark_dirty(t);
    return o_locktex(t, l, r, rc, f);
}
static HRESULT WINAPI h_lockcube(IDirect3DCubeTexture9 *t, D3DCUBEMAP_FACES fc, UINT l, D3DLOCKED_RECT *r, const RECT *rc, DWORD f)
{
    if (!(f & D3DLOCK_READONLY)) mark_dirty(t);
    return o_lockcube(t, fc, l, r, rc, f);
}
static void patch_slot(void **vt, int idx, void *hook, void **orig);
/* Release hooks (vtable slot 2), one per class */
typedef ULONG(WINAPI *pf_release)(IUnknown *);
static void obj_released(void *p)
{
    /* D3D9 allows releasing an object that is still bound and drawing with it: only mark it here */
    if (TryEnterCriticalSection(&g_scs)) {
        objinfo *o = find_obj(p, 0);
        /* surfaces: Wine keeps device surfaces (render targets, depth, back buffer) with a public
           refcount of 0 - never treat them as released; texture surfaces die with their texture */
        if (o && o->kind != 7) o->dead = 1;
        LeaveCriticalSection(&g_scs);
        return;
    }
    LONG i = InterlockedIncrement(&g_ndead) - 1;
    if (i < PENDING_MAX) g_dead[i] = p;
}
#define RELEASE_HOOK(name)                                                         \
    static pf_release o_rel_##name;                                                \
    static ULONG WINAPI h_rel_##name(IUnknown *u)                                  \
    {                                                                              \
        ULONG r = o_rel_##name(u);                                                 \
        if (r == 0) obj_released(u);                                               \
        return r;                                                                  \
    }                                                                              \
    static void hook_rel_##name(void *obj)                                         \
    {                                                                              \
        if (!o_rel_##name) patch_slot(*(void ***)obj, 2, h_rel_##name, (void **)&o_rel_##name); \
    }
RELEASE_HOOK(vb) RELEASE_HOOK(ib) RELEASE_HOOK(tex) RELEASE_HOOK(cube) RELEASE_HOOK(vs) RELEASE_HOOK(ps)
RELEASE_HOOK(decl) RELEASE_HOOK(surf)

static void patch_slot(void **vt, int idx, void *hook, void **orig)
{
    if (vt[idx] == hook) return;
    DWORD old;
    VirtualProtect(&vt[idx], 4, PAGE_READWRITE, &old);
    *orig = vt[idx];
    vt[idx] = hook;
    VirtualProtect(&vt[idx], 4, old, &old);
}

/* ---------- lazy resource upload ---------- */
static void send_vb(IDirect3DVertexBuffer9 *vb)
{
    objinfo *o = find_obj(vb, 1);
    if (o->dead) return; /* released but still bound: the host keeps its copy */
    if (o->sent && !o->dirty) return;
    D3DVERTEXBUFFER_DESC d;
    IDirect3DVertexBuffer9_GetDesc(vb, &d);
    void *p = NULL;
    if (!o_lockvb) {
        patch_slot(*(void ***)vb, 11, h_lockvb, (void **)&o_lockvb);
        patch_slot(*(void ***)vb, 12, h_unlockvb, (void **)&o_unlockvb);
    }
    if (FAILED(o_lockvb(vb, 0, 0, &p, D3DLOCK_READONLY)) || !p) return;
    uint32_t h[4] = {(uint32_t)(uintptr_t)vb, d.Size, d.Usage, d.FVF};
    rec(ST_DEF_VB, h, sizeof h, p, d.Size);
    IDirect3DVertexBuffer9_Unlock(vb);
    hook_rel_vb(vb);
    o->kind = 1;
    o->sent = 1;
    o->dirty = 0;
}

static void send_ib(IDirect3DIndexBuffer9 *ib)
{
    objinfo *o = find_obj(ib, 1);
    if (o->dead) return; /* released but still bound: the host keeps its copy */
    if (o->sent && !o->dirty) return;
    D3DINDEXBUFFER_DESC d;
    IDirect3DIndexBuffer9_GetDesc(ib, &d);
    void *p = NULL;
    if (!o_lockib) {
        patch_slot(*(void ***)ib, 11, h_lockib, (void **)&o_lockib);
        patch_slot(*(void ***)ib, 12, h_unlockib, (void **)&o_unlockib);
    }
    if (FAILED(o_lockib(ib, 0, 0, &p, D3DLOCK_READONLY)) || !p) return;
    uint32_t h[4] = {(uint32_t)(uintptr_t)ib, d.Size, d.Format, d.Usage};
    rec(ST_DEF_IB, h, sizeof h, p, d.Size);
    IDirect3DIndexBuffer9_Unlock(ib);
    hook_rel_ib(ib);
    o->kind = 2;
    o->sent = 1;
    o->dirty = 0;
}

static int is_block(D3DFORMAT f)
{
    return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5;
}

static void send_level(uint32_t id, uint32_t face, uint32_t level, D3DSURFACE_DESC *d, D3DLOCKED_RECT *lr, int ok)
{
    uint32_t rows = is_block(d->Format) ? (d->Height + 3) / 4 : d->Height;
    uint32_t h[6] = {id, face, level, d->Width, d->Height, ok ? (uint32_t)lr->Pitch : 0};
    if (!ok) { rec(ST_TEX_LEVEL, h, sizeof h, NULL, 0); return; }
    rec(ST_TEX_LEVEL, h, sizeof h, lr->pBits, lr->Pitch * rows);
}

static void send_tex(IDirect3DBaseTexture9 *bt)
{
    objinfo *o = find_obj(bt, 1);
    if (o->dead) return; /* released but still bound: the host keeps its copy */
    if (o->sent && !o->dirty) return;
    D3DRESOURCETYPE type = IDirect3DBaseTexture9_GetType(bt);
    uint32_t id = (uint32_t)(uintptr_t)bt;
    DWORD levels = IDirect3DBaseTexture9_GetLevelCount(bt);
    if (type == D3DRTYPE_TEXTURE) {
        IDirect3DTexture9 *t = (IDirect3DTexture9 *)bt;
        if (!o_locktex) patch_slot(*(void ***)t, 19, h_locktex, (void **)&o_locktex);
        D3DSURFACE_DESC d;
        IDirect3DTexture9_GetLevelDesc(t, 0, &d);
        uint32_t h[8] = {id, 0, d.Format, d.Width, d.Height, levels, d.Usage, d.Pool};
        rec(ST_DEF_TEX, h, sizeof h, NULL, 0);
        int lockable = !(d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL));
        if ((d.Usage & D3DUSAGE_RENDERTARGET) && g_dev) {
            /* carry-over content (previous-frame effects): read level 0 back through a sysmem copy */
            typedef HRESULT(WINAPI *pf_cops)(IDirect3DDevice9 *, UINT, UINT, D3DFORMAT, D3DPOOL, IDirect3DSurface9 **, HANDLE *);
            typedef HRESULT(WINAPI *pf_grtd)(IDirect3DDevice9 *, IDirect3DSurface9 *, IDirect3DSurface9 *);
            IDirect3DSurface9 *src = NULL, *sys = NULL;
            if (SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(t, 0, &src)) && src &&
                SUCCEEDED(ORIG(36, pf_cops)(g_dev, d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL)) && sys) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(ORIG(32, pf_grtd)(g_dev, src, sys)) && SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
                    send_level(id, 0, 0, &d, &lr, 1);
                    IDirect3DSurface9_UnlockRect(sys);
                }
            }
            if (sys) IDirect3DSurface9_Release(sys);
            if (src) IDirect3DSurface9_Release(src);
        }
        for (DWORD l = 0; l < levels && lockable; l++) {
            D3DLOCKED_RECT lr;
            IDirect3DTexture9_GetLevelDesc(t, l, &d);
            int ok = SUCCEEDED(o_locktex(t, l, &lr, NULL, D3DLOCK_READONLY));
            send_level(id, 0, l, &d, &lr, ok);
            if (ok) IDirect3DTexture9_UnlockRect(t, l);
        }
    } else if (type == D3DRTYPE_CUBETEXTURE) {
        IDirect3DCubeTexture9 *t = (IDirect3DCubeTexture9 *)bt;
        if (!o_lockcube) patch_slot(*(void ***)t, 19, h_lockcube, (void **)&o_lockcube);
        D3DSURFACE_DESC d;
        IDirect3DCubeTexture9_GetLevelDesc(t, 0, &d);
        uint32_t h[8] = {id, 1, d.Format, d.Width, d.Height, levels, d.Usage, d.Pool};
        rec(ST_DEF_TEX, h, sizeof h, NULL, 0);
        int lockable = !(d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL));
        for (int f = 0; f < 6 && lockable; f++)
            for (DWORD l = 0; l < levels; l++) {
                D3DLOCKED_RECT lr;
                IDirect3DCubeTexture9_GetLevelDesc(t, l, &d);
                int ok = SUCCEEDED(o_lockcube(t, f, l, &lr, NULL, D3DLOCK_READONLY));
                send_level(id, f, l, &d, &lr, ok);
                if (ok) IDirect3DCubeTexture9_UnlockRect(t, f, l);
            }
    } else {
        uint32_t h[8] = {id, 2, 0, 0, 0, 0, 0, 0};
        rec(ST_DEF_TEX, h, sizeof h, NULL, 0);
    }
    if (type == D3DRTYPE_CUBETEXTURE) hook_rel_cube(bt); else hook_rel_tex(bt);
    o->kind = 3;
    o->sent = 1;
    o->dirty = 0;
}

static void send_shader(void *sh, int ps)
{
    objinfo *o = find_obj(sh, 1);
    if (o->sent) return;
    UINT size = 0;
    if (ps) IDirect3DPixelShader9_GetFunction((IDirect3DPixelShader9 *)sh, NULL, &size);
    else IDirect3DVertexShader9_GetFunction((IDirect3DVertexShader9 *)sh, NULL, &size);
    void *buf = malloc(size);
    if (ps) IDirect3DPixelShader9_GetFunction((IDirect3DPixelShader9 *)sh, buf, &size);
    else IDirect3DVertexShader9_GetFunction((IDirect3DVertexShader9 *)sh, buf, &size);
    uint32_t id = (uint32_t)(uintptr_t)sh;
    rec(ps ? ST_DEF_PS : ST_DEF_VS, &id, 4, buf, size);
    free(buf);
    if (ps) hook_rel_ps(sh); else hook_rel_vs(sh);
    o->kind = ps ? 5 : 4;
    o->sent = 1;
}

static void send_decl(IDirect3DVertexDeclaration9 *dc)
{
    objinfo *o = find_obj(dc, 1);
    if (o->sent) return;
    UINT n = 0;
    IDirect3DVertexDeclaration9_GetDeclaration(dc, NULL, &n);
    D3DVERTEXELEMENT9 *e = malloc(n * sizeof *e);
    IDirect3DVertexDeclaration9_GetDeclaration(dc, e, &n);
    uint32_t id = (uint32_t)(uintptr_t)dc;
    rec(ST_DEF_DECL, &id, 4, e, n * sizeof *e);
    free(e);
    hook_rel_decl(dc);
    o->kind = 6;
    o->sent = 1;
}

static void send_surface(IDirect3DSurface9 *sf)
{
    if (!sf) return;
    objinfo *o = find_obj(sf, 1);
    D3DSURFACE_DESC d;
    IDirect3DSurface9_GetDesc(sf, &d);
    if (o->sent && o->kind != 7) { /* a released object's address, now a surface */
        forget_obj(sf);
        o = find_obj(sf, 1);
    }
    if (o->sent) {
        /* Standalone surfaces are never seen being released (below: obj_released), so the game can
           free one and get a different surface at the same address. The host would keep the old image
           - a colour target bound as depth faults the GPU. Compare what was sent with what is there. */
        int same = o->sdesc[0] == d.Width && o->sdesc[1] == d.Height && o->sdesc[2] == (uint32_t)d.Format &&
                   o->sdesc[3] == d.Usage;
        if (same) {
            void *c = NULL;
            if (SUCCEEDED(IDirect3DSurface9_GetContainer(sf, &IID_HTA_Tex9, &c)) && c) IUnknown_Release((IUnknown *)c);
            else if (SUCCEEDED(IDirect3DSurface9_GetContainer(sf, &IID_HTA_Cube9, &c)) && c) IUnknown_Release((IUnknown *)c);
            else c = NULL;
            if (c == o->container) return;
        }
        /* described again below; the host replaces its image */
    }
    uint32_t tex = 0, face = 0, level = 0;
    IDirect3DTexture9 *t = NULL;
    IDirect3DCubeTexture9 *ct = NULL;
    if (SUCCEEDED(IDirect3DSurface9_GetContainer(sf, &IID_HTA_Tex9, (void **)&t)) && t) {
        send_tex((IDirect3DBaseTexture9 *)t);
        tex = (uint32_t)(uintptr_t)t;
        DWORD n = IDirect3DTexture9_GetLevelCount(t);
        for (DWORD l = 0; l < n; l++) {
            IDirect3DSurface9 *s2 = NULL;
            if (SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(t, l, &s2)) && s2) {
                if (s2 == sf) level = l;
                IDirect3DSurface9_Release(s2);
            }
        }
        IDirect3DTexture9_Release(t);
    } else if (SUCCEEDED(IDirect3DSurface9_GetContainer(sf, &IID_HTA_Cube9, (void **)&ct)) && ct) {
        send_tex((IDirect3DBaseTexture9 *)ct);
        tex = (uint32_t)(uintptr_t)ct;
        DWORD n = IDirect3DCubeTexture9_GetLevelCount(ct);
        for (int f = 0; f < 6; f++)
            for (DWORD l = 0; l < n; l++) {
                IDirect3DSurface9 *s2 = NULL;
                if (SUCCEEDED(IDirect3DCubeTexture9_GetCubeMapSurface(ct, f, l, &s2)) && s2) {
                    if (s2 == sf) { face = f; level = l; }
                    IDirect3DSurface9_Release(s2);
                }
            }
        IDirect3DCubeTexture9_Release(ct);
    }
    REC(ST_DEF_SURFACE, (uint32_t)(uintptr_t)sf, tex, face, level, d.Width, d.Height, d.Format, d.Usage);
    o->kind = 7;
    o->sdesc[0] = d.Width; o->sdesc[1] = d.Height; o->sdesc[2] = (uint32_t)d.Format; o->sdesc[3] = d.Usage;
    o->container = (void *)(uintptr_t)tex;
    o->sent = 1;
}

/* ---------- current bindings (needed to resend dirty data before draws) ---------- */
static IDirect3DVertexBuffer9 *g_streams[16];
static IDirect3DIndexBuffer9 *g_indices;
static IDirect3DBaseTexture9 *g_textures[16];
static void *g_cur_vs, *g_cur_ps, *g_cur_decl, *g_cur_rt[4], *g_cur_ds;

static int is_bound(void *p)
{
    if (p == g_indices || p == g_cur_vs || p == g_cur_ps || p == g_cur_decl || p == g_cur_ds) return 1;
    for (int i = 0; i < 16; i++) if (p == g_streams[i] || p == g_textures[i]) return 1;
    for (int i = 0; i < 4; i++) if (p == g_cur_rt[i]) return 1;
    return 0;
}
/* end of frame: dead objects that are no longer bound are really gone (host gets ST_DESTROY) */
static void sweep_dead(void)
{
    pending_apply();
    for (int k = g_nobjs - 1; k >= 0; k--) {
        if (k >= g_nobjs) continue;
        objinfo *o = g_objs[k];
        if (o->dead && !is_bound(o->obj)) forget_obj(o->obj);
    }
}
/* the game passes a pointer explicitly: if our entry is dead, this is a new object at a reused address */
static void revive_check(void *p)
{
    if (!p) return;
    objinfo *o = find_obj(p, 0);
    if (o && o->dead) forget_obj(p);
}

static void flush_bindings_(void);
static void flush_bindings(void)
{
    LONGLONG t = qpc();
    flush_bindings_();
    g_p_flush += qpc() - t;
}
static void flush_bindings_(void)
{
    pending_apply();
    for (int i = 0; i < 16; i++) {
        if (g_streams[i]) send_vb(g_streams[i]);
        if (g_textures[i]) send_tex(g_textures[i]);
    }
    if (g_indices) send_ib(g_indices);
}

/* ---------- full state snapshot at window start ---------- */
typedef HRESULT(WINAPI *pf_getrs)(IDirect3DDevice9 *, D3DRENDERSTATETYPE, DWORD *);
typedef HRESULT(WINAPI *pf_getss)(IDirect3DDevice9 *, DWORD, D3DSAMPLERSTATETYPE, DWORD *);
typedef HRESULT(WINAPI *pf_gettss)(IDirect3DDevice9 *, DWORD, D3DTEXTURESTAGESTATETYPE, DWORD *);
typedef HRESULT(WINAPI *pf_gettr)(IDirect3DDevice9 *, D3DTRANSFORMSTATETYPE, D3DMATRIX *);
typedef HRESULT(WINAPI *pf_getconst)(IDirect3DDevice9 *, UINT, float *, UINT);
typedef HRESULT(WINAPI *pf_getptr)(IDirect3DDevice9 *, void **);
typedef HRESULT(WINAPI *pf_getstream)(IDirect3DDevice9 *, UINT, IDirect3DVertexBuffer9 **, UINT *, UINT *);
typedef HRESULT(WINAPI *pf_gettex)(IDirect3DDevice9 *, DWORD, IDirect3DBaseTexture9 **);
typedef HRESULT(WINAPI *pf_getvp)(IDirect3DDevice9 *, D3DVIEWPORT9 *);
typedef HRESULT(WINAPI *pf_getsurf)(IDirect3DDevice9 *, DWORD, IDirect3DSurface9 **);
typedef HRESULT(WINAPI *pf_getds)(IDirect3DDevice9 *, IDirect3DSurface9 **);
typedef HRESULT(WINAPI *pf_getbb)(IDirect3DDevice9 *, UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **);

static void snapshot(IDirect3DDevice9 *dev)
{
    IDirect3DSurface9 *bb = NULL;
    if (SUCCEEDED(ORIG(18, pf_getbb)(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC d;
        IDirect3DSurface9_GetDesc(bb, &d);
        REC(ST_BACKBUFFER, (uint32_t)(uintptr_t)bb, d.Width, d.Height, d.Format);
        IDirect3DSurface9_Release(bb); /* device keeps it alive */
    }
    for (DWORD s = 7; s <= 209; s++) {
        DWORD v;
        if (SUCCEEDED(ORIG(58, pf_getrs)(dev, s, &v))) REC(ST_RS, s, v);
    }
    for (DWORD st = 0; st < 8; st++) {
        for (DWORD t = 1; t <= 13; t++) {
            DWORD v;
            if (SUCCEEDED(ORIG(68, pf_getss)(dev, st, t, &v))) REC(ST_SS, st, t, v);
        }
        for (DWORD t = 1; t <= 32; t++) {
            DWORD v;
            if (SUCCEEDED(ORIG(66, pf_gettss)(dev, st, t, &v))) REC(ST_TSS, st, t, v);
        }
    }
    static const DWORD tr[] = {2, 3, 16, 17, 18, 19, 20, 21, 22, 23, 256};
    for (unsigned i = 0; i < sizeof tr / sizeof *tr; i++) {
        D3DMATRIX m;
        if (SUCCEEDED(ORIG(45, pf_gettr)(dev, tr[i], &m))) {
            uint32_t s = tr[i];
            rec(ST_TRANSFORM, &s, 4, &m, 64);
        }
    }
    float c[256 * 4];
    if (SUCCEEDED(ORIG(95, pf_getconst)(dev, 0, c, 256))) {
        uint32_t h[2] = {0, 256};
        rec(ST_VSCONST, h, 8, c, sizeof c);
    }
    if (SUCCEEDED(ORIG(110, pf_getconst)(dev, 0, c, 32))) {
        uint32_t h[2] = {0, 32};
        rec(ST_PSCONST, h, 8, c, 32 * 16);
    }
    for (DWORD i = 0; i < 6; i++) {
        typedef HRESULT(WINAPI *pf_getclip)(IDirect3DDevice9 *, DWORD, float *);
        float pl[4];
        if (SUCCEEDED(ORIG(56, pf_getclip)(dev, i, pl))) rec(ST_CLIPPLANE, &i, 4, pl, 16);
    }
    send_cursor(); /* cursor set before streaming started */
    D3DVIEWPORT9 vp;
    if (SUCCEEDED(ORIG(48, pf_getvp)(dev, &vp))) REC(ST_VIEWPORT, vp.X, vp.Y, vp.Width, vp.Height, *(uint32_t *)&vp.MinZ, *(uint32_t *)&vp.MaxZ);
    IDirect3DSurface9 *rt = NULL;
    if (SUCCEEDED(ORIG(38, pf_getsurf)(dev, 0, &rt)) && rt) {
        send_surface(rt);
        REC(ST_SET_RT, 0, (uint32_t)(uintptr_t)rt);
        IDirect3DSurface9_Release(rt);
    }
    IDirect3DSurface9 *ds = NULL;
    if (SUCCEEDED(ORIG(40, pf_getds)(dev, &ds)) && ds) {
        send_surface(ds);
        REC(ST_SET_DS, (uint32_t)(uintptr_t)ds);
        IDirect3DSurface9_Release(ds);
    }
    void *p = NULL;
    if (SUCCEEDED(ORIG(88, pf_getptr)(dev, &p)) && p) {
        send_decl(p);
        REC(ST_SET_DECL, (uint32_t)(uintptr_t)p);
        IUnknown_Release((IUnknown *)p);
    }
    p = NULL;
    if (SUCCEEDED(ORIG(93, pf_getptr)(dev, &p)) && p) {
        send_shader(p, 0);
        REC(ST_SET_VS, (uint32_t)(uintptr_t)p);
        IUnknown_Release((IUnknown *)p);
    } else REC(ST_SET_VS, 0);
    p = NULL;
    if (SUCCEEDED(ORIG(108, pf_getptr)(dev, &p)) && p) {
        send_shader(p, 1);
        REC(ST_SET_PS, (uint32_t)(uintptr_t)p);
        IUnknown_Release((IUnknown *)p);
    } else REC(ST_SET_PS, 0);
    for (UINT s = 0; s < 4; s++) {
        IDirect3DVertexBuffer9 *vb = NULL;
        UINT off = 0, stride = 0;
        if (SUCCEEDED(ORIG(101, pf_getstream)(dev, s, &vb, &off, &stride)) && vb) {
            g_streams[s] = vb;
            send_vb(vb);
            REC(ST_SET_STREAM, s, (uint32_t)(uintptr_t)vb, off, stride);
            IDirect3DVertexBuffer9_Release(vb);
        }
    }
    p = NULL;
    if (SUCCEEDED(ORIG(105, pf_getptr)(dev, &p)) && p) {
        g_indices = p;
        send_ib(p);
        REC(ST_SET_INDICES, (uint32_t)(uintptr_t)p);
        IUnknown_Release((IUnknown *)p);
    }
    for (DWORD s = 0; s < 8; s++) {
        IDirect3DBaseTexture9 *t = NULL;
        if (SUCCEEDED(ORIG(64, pf_gettex)(dev, s, &t)) && t) {
            g_textures[s] = t;
            send_tex(t);
            REC(ST_SET_TEXTURE, s, (uint32_t)(uintptr_t)t);
            IDirect3DBaseTexture9_Release(t);
        } else REC(ST_SET_TEXTURE, s, 0);
    }
}

/* ---------- device method wrappers ---------- */
#define ACTIVE (g_active && (g_out || g_live))
static int g_recording(void) { return ACTIVE; }

static int g_live_wanted;
/* map the ring shared with the native host (tmpfs file); harmless to call repeatedly */
static void try_open_ring(void)
{
    if (g_ring) return;
    HANDLE f = CreateFileA("Z:\\dev\\shm\\hta_vk_ring", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    HANDLE m = CreateFileMappingA(f, NULL, PAGE_READWRITE, 0, RING_FILE_SIZE, NULL);
    ring_header *r = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, RING_FILE_SIZE) : NULL;
    if (m) CloseHandle(m);
    CloseHandle(f);
    if (!r) return;
    if (r->magic != RING_MAGIC || r->version != RING_VERSION) { UnmapViewOfFile(r); return; }
    g_ring_data = (uint8_t *)r + RING_DATA_OFFSET;
    g_in = (ring_input *)((uint8_t *)r + RING_INPUT_OFFSET);
    char d3d[8];
    g_no_d3d_draw = !(GetEnvironmentVariableA("HTA_D3D9_DRAW", d3d, sizeof d3d) && d3d[0] == '1');
    MemoryBarrier();
    g_ring = r;
}
static LONGLONG g_p_lock; /* time spent waiting for g_scs held by another thread */
static void lock_timed(void)
{
    if (TryEnterCriticalSection(&g_scs)) return;
    LONGLONG t = qpc();
    EnterCriticalSection(&g_scs);
    g_p_lock += qpc() - t;
}
#define LOCK() lock_timed()
#define UNLOCK() LeaveCriticalSection(&g_scs)

/* exact D3D9 reference for the recorded frame: hta_ref_<frame>.bgra (u32 w, u32 h, BGRA rows) */
static void save_reference(IDirect3DDevice9 *d, int frame)
{
    typedef HRESULT(WINAPI *pf_getbb)(IDirect3DDevice9 *, UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **);
    typedef HRESULT(WINAPI *pf_cops)(IDirect3DDevice9 *, UINT, UINT, D3DFORMAT, D3DPOOL, IDirect3DSurface9 **, HANDLE *);
    typedef HRESULT(WINAPI *pf_grtd)(IDirect3DDevice9 *, IDirect3DSurface9 *, IDirect3DSurface9 *);
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    if (FAILED(ORIG(18, pf_getbb)(d, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC desc;
    IDirect3DSurface9_GetDesc(bb, &desc);
    if (SUCCEEDED(ORIG(36, pf_cops)(d, desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sys, NULL)) && sys &&
        SUCCEEDED(ORIG(32, pf_grtd)(d, bb, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
            char name[64];
            snprintf(name, sizeof name, "hta_ref_%06d.bgra", frame);
            FILE *f = fopen(name, "wb");
            if (f) {
                uint32_t hdr[2] = {desc.Width, desc.Height};
                fwrite(hdr, 4, 2, f);
                for (UINT y = 0; y < desc.Height; y++) fwrite((char *)lr.pBits + y * lr.Pitch, 4, desc.Width, f);
                fclose(f);
            }
            IDirect3DSurface9_UnlockRect(sys);
        }
    }
    if (sys) IDirect3DSurface9_Release(sys);
    IDirect3DSurface9_Release(bb);
}

static LONGLONG g_hw0, g_hr0, g_hc0, g_hl0; /* accumulators at the previous Present (hitch log) */
static HRESULT WINAPI w_Present(IDirect3DDevice9 *d, const RECT *a, const RECT *b, HWND c, const RGNDATA *e)
{
    LOCK();
    sweep_dead();
    if (ACTIVE) { if (!g_live) save_reference(d, g_frame); REC(ST_PRESENT, (uint32_t)g_frame); }
    if (g_live && g_active) {
        pump_input();
        if (g_no_d3d_draw) hide_game_window();
    }
    if (g_live && g_active) {
        /* like D3D's frame latency limit: never run more than 2 frames ahead of the Vulkan window */
        DWORD start = GetTickCount();
        uint32_t hb = g_ring->host_heartbeat;
        LONGLONG tw = qpc();
        while ((int32_t)((uint32_t)g_frame - g_ring->host_frame) > 2) {
            if (g_ring->host_heartbeat != hb) { hb = g_ring->host_heartbeat; start = GetTickCount(); }
            if (GetTickCount() - start > 30000 || !g_ring->host_ready) {
                g_ring->game_attached = 2;
                g_live = 0; g_active = 0; g_done = 1;
                break;
            }
            Sleep(0);
        }
        g_p_wait += qpc() - tw;
        static LONGLONG t_last;
        static FILE *perf;
        if (!g_qf.QuadPart) QueryPerformanceFrequency(&g_qf);
        {   /* every frame over 25 ms: where did the game thread spend it (HTA_STREAM_PERF) */
            static LONGLONG f_last;
            LONGLONG now = qpc();
            if (f_last && perf) {
                double ms = (now - f_last) * 1000.0 / g_qf.QuadPart;
                if (ms > 25)
                    fprintf(perf, "hitch frame %d (qpc %lld): %.0f ms | wait for window %.0f, ring full %.0f, recording %.0f, stream lock %.0f, game itself %.0f\n", g_frame, (long long)now, ms,
                            (g_p_wait - g_hw0) * 1000.0 / g_qf.QuadPart, (g_p_ring - g_hr0) * 1000.0 / g_qf.QuadPart, (g_p_rec - g_hc0) * 1000.0 / g_qf.QuadPart,
                            (g_p_lock - g_hl0) * 1000.0 / g_qf.QuadPart,
                            ms - (g_p_wait - g_hw0 + g_p_ring - g_hr0 + g_p_rec - g_hc0 + g_p_lock - g_hl0) * 1000.0 / g_qf.QuadPart),
                    fflush(perf);
            }
            f_last = now; g_hw0 = g_p_wait; g_hr0 = g_p_ring; g_hc0 = g_p_rec; g_hl0 = g_p_lock;
            if (!perf && GetEnvironmentVariableA("HTA_STREAM_PERF", NULL, 0)) perf = fopen("stream_perf.log", "w");
        }
        if (g_frame % 120 == 0) {
            LONGLONG now = qpc();
            if (!perf && GetEnvironmentVariableA("HTA_STREAM_PERF", NULL, 0)) perf = fopen("stream_perf.log", "w");
            if (perf && t_last) {
                double k = 1000.0 / g_qf.QuadPart / 120;
                MEMORYSTATUSEX ms = {sizeof ms};
                GlobalMemoryStatusEx(&ms);
                fprintf(perf, "frame %d: %.1f ms/frame | wait for window %.1f, ring full %.1f, ring writes %.1f, flush_bindings %.1f | objects %d, free address space %llu MB\n",
                        g_frame, (now - t_last) * k, g_p_wait * k, g_p_ring * k, g_p_rec * k, g_p_flush * k, g_nobjs,
                        (unsigned long long)(ms.ullAvailVirtual >> 20));
                fflush(perf);
            }
            if (perf && t_last) {
                double k = 1000.0 / g_qf.QuadPart / 120;
                for (int i = 0; i < 64; i++)
                    if (g_n_op[i]) fprintf(perf, "   op %2d: %7.1f recs/frame %6.2f ms/frame\n", i, g_n_op[i] / 120.0, g_p_op[i] * k);
            }
            memset(g_p_op, 0, sizeof g_p_op); memset((void *)g_n_op, 0, sizeof g_n_op);
            t_last = now;
            g_p_wait = g_p_ring = g_p_rec = g_p_flush = 0;
            g_hw0 = g_hr0 = g_hc0 = 0;
        }
    }
    g_frame++;
    if (g_live_wanted && !g_ring && !g_done && g_frame % 60 == 0) try_open_ring();
    if (g_ring && !g_done && !g_active && g_ring->host_ready && g_ring->game_attached == 0) {
        /* live: a host is waiting - start streaming with a full state snapshot */
        g_live = 1;
        g_ring->game_attached = 1;
        g_active = 1;
        uint32_t hdr[2] = {ST_MAGIC, ST_VERSION};
        rec(0, hdr, 8, NULL, 0); /* op 0 = stream header */
        REC(ST_FRAME, (uint32_t)g_frame);
        snapshot(d);
    } else if (g_live && g_active) {
        REC(ST_FRAME, (uint32_t)g_frame);
    } else if (g_out && !g_done) {
        if (g_frame == g_first) {
            g_active = 1;
            REC(ST_FRAME, (uint32_t)g_frame);
            snapshot(d);
        } else if (g_active && g_frame >= g_first + g_count) {
            g_active = 0;
            g_done = 1;
            fclose(g_out);
            g_out = NULL;
        } else if (g_active) {
            REC(ST_FRAME, (uint32_t)g_frame);
        }
    }
    UNLOCK();
    return ORIG(17, HRESULT(WINAPI *)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *))(d, a, b, c, e);
}

static HRESULT WINAPI w_SetRenderState(IDirect3DDevice9 *d, D3DRENDERSTATETYPE s, DWORD v)
{
    LOCK(); if (ACTIVE) REC(ST_RS, s, v); UNLOCK();
    return ORIG(57, HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DRENDERSTATETYPE, DWORD))(d, s, v);
}
static HRESULT WINAPI w_SetSamplerState(IDirect3DDevice9 *d, DWORD st, D3DSAMPLERSTATETYPE t, DWORD v)
{
    LOCK(); if (ACTIVE) REC(ST_SS, st, t, v); UNLOCK();
    return ORIG(69, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, D3DSAMPLERSTATETYPE, DWORD))(d, st, t, v);
}
static HRESULT WINAPI w_SetTextureStageState(IDirect3DDevice9 *d, DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD v)
{
    LOCK(); if (ACTIVE) REC(ST_TSS, st, t, v); UNLOCK();
    return ORIG(67, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, D3DTEXTURESTAGESTATETYPE, DWORD))(d, st, t, v);
}
static HRESULT WINAPI w_SetTransform(IDirect3DDevice9 *d, D3DTRANSFORMSTATETYPE s, const D3DMATRIX *m)
{
    LOCK();
    if (ACTIVE && m) { uint32_t v = s; rec(ST_TRANSFORM, &v, 4, m, 64); }
    UNLOCK();
    return ORIG(44, HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DTRANSFORMSTATETYPE, const D3DMATRIX *))(d, s, m);
}
static HRESULT WINAPI w_SetViewport(IDirect3DDevice9 *d, const D3DVIEWPORT9 *vp)
{
    LOCK();
    if (ACTIVE && vp) REC(ST_VIEWPORT, vp->X, vp->Y, vp->Width, vp->Height, *(uint32_t *)&vp->MinZ, *(uint32_t *)&vp->MaxZ);
    UNLOCK();
    return ORIG(47, HRESULT(WINAPI *)(IDirect3DDevice9 *, const D3DVIEWPORT9 *))(d, vp);
}
static HRESULT WINAPI w_Clear(IDirect3DDevice9 *d, DWORD n, const D3DRECT *r, DWORD f, D3DCOLOR c, float z, DWORD s)
{
    LOCK(); if (ACTIVE) REC(ST_CLEAR, f, c, *(uint32_t *)&z, s); UNLOCK();
    if (SKIP_D3D) return D3D_OK;
    return ORIG(43, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, const D3DRECT *, DWORD, D3DCOLOR, float, DWORD))(d, n, r, f, c, z, s);
}
static HRESULT WINAPI w_SetVSConstF(IDirect3DDevice9 *d, UINT start, const float *v, UINT n)
{
    LOCK();
    if (ACTIVE && v) { uint32_t h[2] = {start, n}; rec(ST_VSCONST, h, 8, v, n * 16); }
    UNLOCK();
    return ORIG(94, HRESULT(WINAPI *)(IDirect3DDevice9 *, UINT, const float *, UINT))(d, start, v, n);
}
static HRESULT WINAPI w_SetPSConstF(IDirect3DDevice9 *d, UINT start, const float *v, UINT n)
{
    LOCK();
    if (ACTIVE && v) { uint32_t h[2] = {start, n}; rec(ST_PSCONST, h, 8, v, n * 16); }
    UNLOCK();
    return ORIG(109, HRESULT(WINAPI *)(IDirect3DDevice9 *, UINT, const float *, UINT))(d, start, v, n);
}
static HRESULT WINAPI w_SetVertexShader(IDirect3DDevice9 *d, IDirect3DVertexShader9 *sh)
{
    LOCK();
    revive_check(sh); g_cur_vs = sh;
    if (ACTIVE) { if (sh) send_shader(sh, 0); REC(ST_SET_VS, (uint32_t)(uintptr_t)sh); }
    UNLOCK();
    return ORIG(92, HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DVertexShader9 *))(d, sh);
}
static HRESULT WINAPI w_SetPixelShader(IDirect3DDevice9 *d, IDirect3DPixelShader9 *sh)
{
    LOCK();
    revive_check(sh); g_cur_ps = sh;
    if (ACTIVE) { if (sh) send_shader(sh, 1); REC(ST_SET_PS, (uint32_t)(uintptr_t)sh); }
    UNLOCK();
    return ORIG(107, HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DPixelShader9 *))(d, sh);
}
static HRESULT WINAPI w_SetVertexDeclaration(IDirect3DDevice9 *d, IDirect3DVertexDeclaration9 *dc)
{
    LOCK();
    revive_check(dc); g_cur_decl = dc;
    if (ACTIVE) { if (dc) send_decl(dc); REC(ST_SET_DECL, (uint32_t)(uintptr_t)dc); }
    UNLOCK();
    return ORIG(87, HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DVertexDeclaration9 *))(d, dc);
}
static HRESULT WINAPI w_SetStreamSource(IDirect3DDevice9 *d, UINT s, IDirect3DVertexBuffer9 *vb, UINT off, UINT stride)
{
    LOCK();
    revive_check(vb);
    if (s < 16) g_streams[s] = vb;
    if (ACTIVE) REC(ST_SET_STREAM, s, (uint32_t)(uintptr_t)vb, off, stride);
    UNLOCK();
    return ORIG(100, HRESULT(WINAPI *)(IDirect3DDevice9 *, UINT, IDirect3DVertexBuffer9 *, UINT, UINT))(d, s, vb, off, stride);
}
static HRESULT WINAPI w_SetIndices(IDirect3DDevice9 *d, IDirect3DIndexBuffer9 *ib)
{
    LOCK();
    revive_check(ib);
    g_indices = ib;
    if (ACTIVE) REC(ST_SET_INDICES, (uint32_t)(uintptr_t)ib);
    UNLOCK();
    return ORIG(104, HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DIndexBuffer9 *))(d, ib);
}
static HRESULT WINAPI w_SetTexture(IDirect3DDevice9 *d, DWORD st, IDirect3DBaseTexture9 *t)
{
    LOCK();
    revive_check(t);
    if (st < 16) g_textures[st] = t;
    if (ACTIVE) REC(ST_SET_TEXTURE, st, (uint32_t)(uintptr_t)t);
    UNLOCK();
    return ORIG(65, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, IDirect3DBaseTexture9 *))(d, st, t);
}
static HRESULT WINAPI w_DrawPrimitive(IDirect3DDevice9 *d, D3DPRIMITIVETYPE t, UINT start, UINT n)
{
    LOCK();
    if (ACTIVE) { flush_bindings(); REC(ST_DRAW, t, start, n); }
    UNLOCK();
    if (SKIP_D3D) return D3D_OK;
    return ORIG(81, HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT))(d, t, start, n);
}
static HRESULT WINAPI w_DrawIndexedPrimitive(IDirect3DDevice9 *d, D3DPRIMITIVETYPE t, INT base, UINT minv, UINT nv, UINT si, UINT n)
{
    LOCK();
    if (ACTIVE) { flush_bindings(); REC(ST_DRAW_INDEXED, t, (uint32_t)base, minv, nv, si, n); }
    UNLOCK();
    if (SKIP_D3D) return D3D_OK;
    return ORIG(82, HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT))(d, t, base, minv, nv, si, n);
}
static HRESULT WINAPI w_SetRenderTarget(IDirect3DDevice9 *d, DWORD i, IDirect3DSurface9 *s)
{
    LOCK();
    revive_check(s);
    if (i < 4) g_cur_rt[i] = s;
    if (ACTIVE) { send_surface(s); REC(ST_SET_RT, i, (uint32_t)(uintptr_t)s); }
    UNLOCK();
    return ORIG(37, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, IDirect3DSurface9 *))(d, i, s);
}
static HRESULT WINAPI w_SetDepthStencilSurface(IDirect3DDevice9 *d, IDirect3DSurface9 *s)
{
    LOCK();
    revive_check(s);
    g_cur_ds = s;
    if (ACTIVE) { send_surface(s); REC(ST_SET_DS, (uint32_t)(uintptr_t)s); }
    UNLOCK();
    return ORIG(39, HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DSurface9 *))(d, s);
}
static HRESULT WINAPI w_SetMaterial(IDirect3DDevice9 *d, const D3DMATERIAL9 *m)
{
    LOCK(); if (ACTIVE && m) rec(ST_MATERIAL, m, sizeof *m, NULL, 0); UNLOCK();
    return ORIG(49, HRESULT(WINAPI *)(IDirect3DDevice9 *, const D3DMATERIAL9 *))(d, m);
}
static HRESULT WINAPI w_SetLight(IDirect3DDevice9 *d, DWORD i, const D3DLIGHT9 *l)
{
    LOCK(); if (ACTIVE && l) rec(ST_LIGHT, &i, 4, l, sizeof *l); UNLOCK();
    return ORIG(51, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, const D3DLIGHT9 *))(d, i, l);
}
static HRESULT WINAPI w_LightEnable(IDirect3DDevice9 *d, DWORD i, BOOL e)
{
    LOCK(); if (ACTIVE) REC(ST_LIGHT_ENABLE, i, (uint32_t)e); UNLOCK();
    return ORIG(53, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, BOOL))(d, i, e);
}

/* ---- D3D hardware cursor -> shown by the Vulkan window as the system cursor ---- */
static uint32_t *g_cur_px;
static uint32_t g_cur_hdr[4]; /* hx, hy, w, h */
static int g_cur_show = 1;
static int32_t g_mouse_mode[3] = {-1, -1, -1}; /* user32 clip / show / capture, from htamod */
static int g_scs_ready;
static void send_cursor(void)
{
    if (g_cur_px) rec(ST_CURSOR, g_cur_hdr, sizeof g_cur_hdr, g_cur_px, g_cur_hdr[2] * g_cur_hdr[3] * 4);
    uint32_t sh = (uint32_t)g_cur_show;
    rec(ST_CURSOR_SHOW, &sh, 4, NULL, 0);
    rec(ST_MOUSE_MODE, g_mouse_mode, sizeof g_mouse_mode, NULL, 0);
}
/* htamod: the game changed ClipCursor / ShowCursor / SetCapture state (any thread) */
__declspec(dllexport) void __cdecl hta_stream_mouse_mode(int clip, int show, int capture)
{
    g_mouse_mode[0] = clip; g_mouse_mode[1] = show; g_mouse_mode[2] = capture;
    if (!g_scs_ready) return;
    LOCK();
    if (ACTIVE) rec(ST_MOUSE_MODE, g_mouse_mode, sizeof g_mouse_mode, NULL, 0);
    UNLOCK();
}
static HRESULT WINAPI w_SetCursorProperties(IDirect3DDevice9 *d, UINT hx, UINT hy, IDirect3DSurface9 *bmp)
{
    LOCK();
    if (bmp) {
        D3DSURFACE_DESC desc;
        D3DLOCKED_RECT lr;
        IDirect3DSurface9_GetDesc(bmp, &desc);
        if (desc.Format == D3DFMT_A8R8G8B8 && desc.Width <= 256 && desc.Height <= 256 &&
            SUCCEEDED(IDirect3DSurface9_LockRect(bmp, &lr, NULL, D3DLOCK_READONLY))) {
            free(g_cur_px);
            g_cur_px = malloc(desc.Width * desc.Height * 4);
            for (UINT y = 0; y < desc.Height; y++) memcpy(g_cur_px + y * desc.Width, (char *)lr.pBits + y * lr.Pitch, desc.Width * 4);
            IDirect3DSurface9_UnlockRect(bmp);
            g_cur_hdr[0] = hx; g_cur_hdr[1] = hy; g_cur_hdr[2] = desc.Width; g_cur_hdr[3] = desc.Height;
            if (ACTIVE) send_cursor();
        }
    }
    UNLOCK();
    return ORIG(10, HRESULT(WINAPI *)(IDirect3DDevice9 *, UINT, UINT, IDirect3DSurface9 *))(d, hx, hy, bmp);
}
static BOOL WINAPI w_ShowCursor(IDirect3DDevice9 *d, BOOL show)
{
    LOCK();
    g_cur_show = show ? 1 : 0;
    if (ACTIVE) { uint32_t sh = (uint32_t)g_cur_show; rec(ST_CURSOR_SHOW, &sh, 4, NULL, 0); }
    UNLOCK();
    return ORIG(12, BOOL(WINAPI *)(IDirect3DDevice9 *, BOOL))(d, show);
}

static HRESULT WINAPI w_SetClipPlane(IDirect3DDevice9 *d, DWORD i, const float *pl)
{
    LOCK();
    if (ACTIVE && pl) rec(ST_CLIPPLANE, &i, 4, pl, 16);
    UNLOCK();
    return ORIG(55, HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, const float *))(d, i, pl);
}

static HRESULT WINAPI w_StretchRect(IDirect3DDevice9 *d, IDirect3DSurface9 *src, const RECT *sr, IDirect3DSurface9 *dst, const RECT *dr, D3DTEXTUREFILTERTYPE f)
{
    LOCK();
    if (ACTIVE) {
        send_surface(src);
        send_surface(dst);
        REC(ST_STRETCH, (uint32_t)(uintptr_t)src, (uint32_t)(uintptr_t)dst, sr != NULL, sr ? sr->left : 0, sr ? sr->top : 0,
            sr ? sr->right : 0, sr ? sr->bottom : 0, dr != NULL, dr ? dr->left : 0, dr ? dr->top : 0, dr ? dr->right : 0,
            dr ? dr->bottom : 0, f);
    }
    UNLOCK();
    if (SKIP_D3D) return D3D_OK;
    return ORIG(34, HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DSurface9 *, const RECT *, IDirect3DSurface9 *, const RECT *, D3DTEXTUREFILTERTYPE))(d, src, sr, dst, dr, f);
}

void stream_install(void **vtbl, IDirect3DDevice9 *dev)
{
    char v[64];
    if (!GetEnvironmentVariableA("HTA_STREAM", v, sizeof v)) return;
    InitializeCriticalSection(&g_scs);
    g_scs_ready = 1;
    g_dev = dev;
    if (GetEnvironmentVariableA("HTA_STREAM_DEBUG", NULL, 0)) g_dbg = fopen("stream_debug.log", "w");
    if (!strcmp(v, "live")) {
        /* the Vulkan window may start before or after the game: try now, then once a second */
        g_live_wanted = 1;
        try_open_ring();
    } else {
        if (sscanf(v, "%d:%d", &g_first, &g_count) != 2 || g_count <= 0) return;
        g_out = fopen("hta_stream.bin", "wb");
        if (!g_out) return;
        uint32_t hdr[2] = {ST_MAGIC, ST_VERSION};
        fwrite(hdr, 4, 2, g_out);
    }
    vtbl[17] = w_Present;
    vtbl[57] = w_SetRenderState;
    vtbl[69] = w_SetSamplerState;
    vtbl[67] = w_SetTextureStageState;
    vtbl[44] = w_SetTransform;
    vtbl[47] = w_SetViewport;
    vtbl[43] = w_Clear;
    vtbl[94] = w_SetVSConstF;
    vtbl[109] = w_SetPSConstF;
    vtbl[92] = w_SetVertexShader;
    vtbl[107] = w_SetPixelShader;
    vtbl[87] = w_SetVertexDeclaration;
    vtbl[100] = w_SetStreamSource;
    vtbl[104] = w_SetIndices;
    vtbl[65] = w_SetTexture;
    vtbl[81] = w_DrawPrimitive;
    vtbl[82] = w_DrawIndexedPrimitive;
    vtbl[37] = w_SetRenderTarget;
    vtbl[39] = w_SetDepthStencilSurface;
    vtbl[49] = w_SetMaterial;
    vtbl[51] = w_SetLight;
    vtbl[53] = w_LightEnable;
    vtbl[34] = w_StretchRect;
    vtbl[55] = w_SetClipPlane;
    vtbl[10] = w_SetCursorProperties;
    vtbl[12] = w_ShowCursor;
}
