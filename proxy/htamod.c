/*
 * htamod.dll - mod loader for Ex Machina / Hard Truck Apocalypse.
 *
 * Imported by the patched hta.exe (tools/add_import.py), so it runs before any game code.
 * It overlays mod folders on top of the game's data directory:
 *
 *   mods/<name>/data/...   replaces or adds files under data/...
 *   mods/modlist.txt       optional load order, one mod per line, first line wins;
 *                          without it every folder in mods/ is used, sorted by name.
 *                          Lines starting with '#' or '-' are ignored (disabled mods).
 *
 * Mechanism: IAT hooks of CreateFileA / GetFileAttributesA / FindFirstFileA / FindNextFileA /
 * FindClose in hta.exe, msvcr71.dll, msvcp71.dll and every game DLL loaded later. Reads of
 * data\... are redirected to the first mod that has the file; directory listings under
 * data\ are merged so the engine's resource index also sees files that exist only in mods.
 * Writes are never redirected (profiles, saves and logs stay where they were).
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#define MAX_MODS 64
static char g_mods[MAX_MODS][96]; /* "mods\\name\\" */
static int g_nmods;
static char g_cwd[MAX_PATH];
static size_t g_cwd_len;
static FILE *g_log;
static int g_logged;

typedef HANDLE(WINAPI *CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef DWORD(WINAPI *GetFileAttributesA_t)(LPCSTR);
typedef HANDLE(WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE(WINAPI *FindFirstFileA_t)(LPCSTR, LPWIN32_FIND_DATAA);
typedef BOOL(WINAPI *FindNextFileA_t)(HANDLE, LPWIN32_FIND_DATAA);
typedef BOOL(WINAPI *FindClose_t)(HANDLE);
typedef HMODULE(WINAPI *LoadLibraryA_t)(LPCSTR);

static CreateFileA_t real_CreateFileA;
static CreateFileW_t real_CreateFileW;
static int g_trace;
static GetFileAttributesA_t real_GetFileAttributesA;
static FindFirstFileA_t real_FindFirstFileA;
static FindNextFileA_t real_FindNextFileA;
static FindClose_t real_FindClose;
static LoadLibraryA_t real_LoadLibraryA;

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
}

/* Path relative to the game folder, backslashes, or NULL if outside data\. */
static const char *rel_data_path(const char *p, char *buf)
{
    if (!p) return NULL;
    size_t n = strlen(p);
    if (n >= MAX_PATH) return NULL;
    char tmp[MAX_PATH];
    for (size_t i = 0; i <= n; i++) tmp[i] = p[i] == '/' ? '\\' : p[i];
    const char *r = tmp;
    if (g_cwd_len && _strnicmp(r, g_cwd, g_cwd_len) == 0) r += g_cwd_len;
    while (r[0] == '.' && r[1] == '\\') r += 2;
    while (*r == '\\') r++;
    if (_strnicmp(r, "data", 4) != 0 || (r[4] != '\\' && r[4] != 0)) return NULL;
    strcpy(buf, r);
    return buf;
}

/* First mod that contains rel; writes the mod path into out. */
static int find_in_mods(const char *rel, char *out)
{
    for (int i = 0; i < g_nmods; i++) {
        snprintf(out, MAX_PATH, "%s%s", g_mods[i], rel);
        DWORD a = real_GetFileAttributesA(out);
        if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return 1;
    }
    return 0;
}

static HANDLE WINAPI hk_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                    DWORD disp, DWORD flags, HANDLE tmpl)
{
    char rb[MAX_PATH], mp[MAX_PATH];
    if (g_nmods && !(access & (GENERIC_WRITE | GENERIC_ALL)) && (disp == OPEN_EXISTING || disp == OPEN_ALWAYS)) {
        const char *rel = rel_data_path(name, rb);
        if (rel && g_trace) logf_("read %s\n", rel);
        if (rel && find_in_mods(rel, mp)) {
            if (g_logged < 2000) { logf_("open %s -> %s\n", rel, mp); g_logged++; }
            return real_CreateFileA(mp, access, share, sa, OPEN_EXISTING, flags, tmpl);
        }
    }
    return real_CreateFileA(name, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI hk_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                    DWORD disp, DWORD flags, HANDLE tmpl)
{
    char an[MAX_PATH], rb[MAX_PATH], mp[MAX_PATH];
    if (g_nmods && name && !(access & (GENERIC_WRITE | GENERIC_ALL)) && (disp == OPEN_EXISTING || disp == OPEN_ALWAYS) &&
        WideCharToMultiByte(CP_ACP, 0, name, -1, an, sizeof an, NULL, NULL)) {
        const char *rel = rel_data_path(an, rb);
        if (rel && g_trace) logf_("readW %s\n", rel);
        if (rel && find_in_mods(rel, mp)) {
            if (g_logged < 2000) { logf_("openW %s -> %s\n", rel, mp); g_logged++; }
            return real_CreateFileA(mp, access, share, sa, OPEN_EXISTING, flags, tmpl);
        }
    }
    return real_CreateFileW(name, access, share, sa, disp, flags, tmpl);
}

static DWORD WINAPI hk_GetFileAttributesA(LPCSTR name)
{
    DWORD a = real_GetFileAttributesA(name);
    if (a == INVALID_FILE_ATTRIBUTES && g_nmods) {
        char rb[MAX_PATH], mp[MAX_PATH];
        const char *rel = rel_data_path(name, rb);
        if (rel) {
            for (int i = 0; i < g_nmods; i++) {
                snprintf(mp, MAX_PATH, "%s%s", g_mods[i], rel);
                a = real_GetFileAttributesA(mp);
                if (a != INVALID_FILE_ATTRIBUTES) break;
            }
        }
    }
    return a;
}

/* ---- merged directory listings ---- */
#define FIND_MAGIC 0x4d4f4446 /* 'FDOM' */
typedef struct {
    DWORD magic;
    int count, pos;
    WIN32_FIND_DATAA *items;
} merged_find;

static int has_name(merged_find *m, const char *n)
{
    for (int i = 0; i < m->count; i++)
        if (_stricmp(m->items[i].cFileName, n) == 0) return 1;
    return 0;
}

static void collect(merged_find *m, int *cap, const char *pattern)
{
    WIN32_FIND_DATAA fd;
    HANDLE h = real_FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (has_name(m, fd.cFileName)) continue;
        if (m->count == *cap) {
            *cap = *cap ? *cap * 2 : 64;
            m->items = realloc(m->items, *cap * sizeof *m->items);
        }
        m->items[m->count++] = fd;
    } while (real_FindNextFileA(h, &fd));
    real_FindClose(h);
}

static HANDLE WINAPI hk_FindFirstFileA(LPCSTR pattern, LPWIN32_FIND_DATAA out)
{
    char rb[MAX_PATH], mp[MAX_PATH];
    const char *rel = g_nmods ? rel_data_path(pattern, rb) : NULL;
    if (!rel) return real_FindFirstFileA(pattern, out);
    merged_find *m = calloc(1, sizeof *m);
    int cap = 0;
    m->magic = FIND_MAGIC;
    collect(m, &cap, pattern);
    for (int i = 0; i < g_nmods; i++) {
        snprintf(mp, MAX_PATH, "%s%s", g_mods[i], rel);
        int before = m->count;
        collect(m, &cap, mp);
        if (m->count > before && g_logged < 2000) {
            logf_("list %s: +%d from %s\n", rel, m->count - before, g_mods[i]);
            g_logged++;
        }
    }
    if (!m->count) {
        free(m);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    *out = m->items[0];
    m->pos = 1;
    return (HANDLE)m;
}

static int is_ours(HANDLE h)
{
    if (!h || h == INVALID_HANDLE_VALUE || (ULONG_PTR)h < 0x10000) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(h, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
    return ((merged_find *)h)->magic == FIND_MAGIC;
}

static BOOL WINAPI hk_FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA out)
{
    if (!is_ours(h)) return real_FindNextFileA(h, out);
    merged_find *m = h;
    if (m->pos >= m->count) {
        SetLastError(ERROR_NO_MORE_FILES);
        return FALSE;
    }
    *out = m->items[m->pos++];
    return TRUE;
}

static BOOL WINAPI hk_FindClose(HANDLE h)
{
    if (!is_ours(h)) return real_FindClose(h);
    merged_find *m = h;
    m->magic = 0;
    free(m->items);
    free(m);
    return TRUE;
}

/* ---- mouse mode: the game confines / hides the pointer while driving ----
 * user32 calls are watched (logged on change) and the state is handed to the Vulkan stream
 * (dxrender9.dll export hta_stream_mouse_mode) so the Vulkan window can capture the mouse. */
typedef int(WINAPI *ShowCursor_t)(BOOL);
typedef BOOL(WINAPI *ClipCursor_t)(const RECT *);
typedef HWND(WINAPI *SetCapture_t)(HWND);
typedef BOOL(WINAPI *ReleaseCapture_t)(void);
static ShowCursor_t real_ShowCursor;
static ClipCursor_t real_ClipCursor;
static SetCapture_t real_SetCapture;
static ReleaseCapture_t real_ReleaseCapture;
static int g_clip = -1, g_show = -1, g_capt = -1;
static void mouse_state_changed(void)
{
    typedef void(__cdecl * mm_fn)(int clip, int show, int capture);
    static mm_fn fn;
    if (!fn) { HMODULE h = GetModuleHandleA("dxrender9.dll"); if (h) fn = (mm_fn)GetProcAddress(h, "hta_stream_mouse_mode"); }
    logf_("mouse: clip %d show %d capture %d (t=%lu)\n", g_clip, g_show, g_capt, GetTickCount());
    if (fn) fn(g_clip, g_show, g_capt);
}
static int WINAPI hk_ShowCursor(BOOL b)
{
    int r = real_ShowCursor(b);
    int sh = r >= 0;
    if (sh != g_show) { g_show = sh; mouse_state_changed(); }
    return r;
}
static BOOL WINAPI hk_ClipCursor(const RECT *rc)
{
    BOOL r = real_ClipCursor(rc);
    int c = rc != NULL;
    if (c != g_clip) { g_clip = c; mouse_state_changed(); }
    return r;
}
static HWND WINAPI hk_SetCapture(HWND w)
{
    HWND r = real_SetCapture(w);
    if (g_capt != 1) { g_capt = 1; mouse_state_changed(); }
    return r;
}
static BOOL WINAPI hk_ReleaseCapture(void)
{
    BOOL r = real_ReleaseCapture();
    if (g_capt != 0) { g_capt = 0; mouse_state_changed(); }
    return r;
}

/* ---- IAT patching ---- */
static void patch_module(HMODULE mod);

static HMODULE WINAPI hk_LoadLibraryA(LPCSTR name)
{
    HMODULE h = real_LoadLibraryA(name);
    if (h) {
        patch_module(h);
        /* proxies load their originals themselves; patch those too */
        const char *extra[] = {"dxrender9_orig.dll", "input_di8_orig.dll", "sound.dll", "fmod.dll"};
        for (int i = 0; i < 4; i++) {
            HMODULE e = GetModuleHandleA(extra[i]);
            if (e) patch_module(e);
        }
    }
    return h;
}

static struct {
    const char *name;
    void *hook;
} g_hooks[] = {
    {"CreateFileA", hk_CreateFileA},       {"GetFileAttributesA", hk_GetFileAttributesA},
    {"FindFirstFileA", hk_FindFirstFileA}, {"FindNextFileA", hk_FindNextFileA},
    {"FindClose", hk_FindClose},           {"CreateFileW", hk_CreateFileW},           {"LoadLibraryA", hk_LoadLibraryA},
    {"ShowCursor", hk_ShowCursor},         {"ClipCursor", hk_ClipCursor},             {"SetCapture", hk_SetCapture},
    {"ReleaseCapture", hk_ReleaseCapture},
};

static void patch_module(HMODULE mod)
{
    if (!mod || mod == GetModuleHandleA("htamod.dll")) return;
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (void *)(base + dir.VirtualAddress); d->Name; d++) {
        if (_stricmp((char *)base + d->Name, "kernel32.dll") != 0 && _stricmp((char *)base + d->Name, "user32.dll") != 0) continue;
        if (!d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA *ilt = (void *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA *iat = (void *)(base + d->FirstThunk);
        for (; ilt->u1.AddressOfData; ilt++, iat++) {
            if (ilt->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            const char *fn = (char *)((IMAGE_IMPORT_BY_NAME *)(base + ilt->u1.AddressOfData))->Name;
            for (size_t k = 0; k < sizeof g_hooks / sizeof *g_hooks; k++) {
                if (strcmp(fn, g_hooks[k].name) != 0 || (void *)iat->u1.Function == g_hooks[k].hook) continue;
                DWORD old;
                VirtualProtect(&iat->u1.Function, sizeof(void *), PAGE_READWRITE, &old);
                iat->u1.Function = (ULONG_PTR)g_hooks[k].hook;
                VirtualProtect(&iat->u1.Function, sizeof(void *), old, &old);
            }
        }
    }
}

/* ---- mod list ---- */
static int cmp_str(const void *a, const void *b) { return _stricmp(a, b); }

static void add_mod(const char *name)
{
    char p[MAX_PATH];
    snprintf(p, sizeof p, "mods\\%s", name);
    DWORD a = real_GetFileAttributesA(p);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
        logf_("mod '%s' not found, skipped\n", name);
        return;
    }
    if (g_nmods < MAX_MODS) snprintf(g_mods[g_nmods++], sizeof g_mods[0], "mods\\%s\\", name);
}

static void load_modlist(void)
{
    FILE *f = fopen("mods\\modlist.txt", "r");
    if (f) {
        char line[MAX_PATH];
        while (fgets(line, sizeof line, f)) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            char *e = s + strlen(s);
            while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
            if (!*s || *s == '#' || *s == '-') continue;
            add_mod(s);
        }
        fclose(f);
        return;
    }
    WIN32_FIND_DATAA fd;
    HANDLE h = real_FindFirstFileA("mods\\*", &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    char names[MAX_MODS][MAX_PATH];
    int n = 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.' && n < MAX_MODS)
            strcpy(names[n++], fd.cFileName);
    } while (real_FindNextFileA(h, &fd));
    real_FindClose(h);
    qsort(names, n, MAX_PATH, cmp_str);
    for (int i = 0; i < n; i++) add_mod(names[i]);
}

/* ---- widescreen (Hor+) inside the game ----
 * hta.exe builds the camera projection in FUN_0041d770; at 0x41d7d3 it computes
 * m[0] = 1.0 / tan(FovX/4) with "fdivr dword ptr [0x9e6a94]" (a shared 1.0 constant).
 * We point that one instruction at our own constant (4/3)/aspect, so the game's own matrix
 * - and the view-frustum culling derived from it - covers the wider screen. */
static float g_hor_scale = 1.0f;

static int cfg_int(const char *txt, const char *key)
{
    const char *p = strstr(txt, key);
    return p ? atoi(p + strlen(key)) : 0;
}

static void apply_widescreen(void)
{
    char ws[8];
    /* off by default: at 16:9 the game already widens the view itself (measured m5/m0 ~ 2.03
       for the driving camera); forcing Hor+ on top squeezes the image horizontally */
    if (!(GetEnvironmentVariableA("HTA_HORPLUS", ws, sizeof ws) && ws[0] == '1')) return;
    FILE *f = fopen("data\\config.cfg", "rb");
    if (!f) return;
    static char txt[65536];
    size_t n = fread(txt, 1, sizeof txt - 1, f);
    fclose(f);
    txt[n] = 0;
    int w = cfg_int(txt, "r_width=\""), h = cfg_int(txt, "r_height=\"");
    if (w <= 0 || h <= 0) return;
    float aspect = (float)w / (float)h;
    if (aspect < 1.34f) return;
    unsigned char *ins = (unsigned char *)0x41d7d3;
    if (ins[0] != 0xd8 || ins[1] != 0x3d || *(DWORD *)(ins + 2) != 0x9e6a94) {
        logf_("widescreen: unexpected code at 0x41d7d3, not patched\n");
        return;
    }
    g_hor_scale = (4.0f / 3.0f) / aspect;
    DWORD old;
    VirtualProtect(ins + 2, 4, PAGE_EXECUTE_READWRITE, &old);
    *(DWORD *)(ins + 2) = (DWORD)(uintptr_t)&g_hor_scale;
    VirtualProtect(ins + 2, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), ins, 6);
    logf_("widescreen: %dx%d aspect %.3f, Hor+ scale %.4f\n", w, h, aspect, g_hor_scale);
}

__declspec(dllexport) int __cdecl htamod_init(void) { return g_nmods; }

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reserved;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    real_CreateFileA = (CreateFileA_t)GetProcAddress(k32, "CreateFileA");
    real_GetFileAttributesA = (GetFileAttributesA_t)GetProcAddress(k32, "GetFileAttributesA");
    real_FindFirstFileA = (FindFirstFileA_t)GetProcAddress(k32, "FindFirstFileA");
    real_FindNextFileA = (FindNextFileA_t)GetProcAddress(k32, "FindNextFileA");
    real_FindClose = (FindClose_t)GetProcAddress(k32, "FindClose");
    real_LoadLibraryA = (LoadLibraryA_t)GetProcAddress(k32, "LoadLibraryA");
    real_CreateFileW = (CreateFileW_t)GetProcAddress(k32, "CreateFileW");
    HMODULE u32 = GetModuleHandleA("user32.dll"); /* hta.exe imports it: normally already loaded */
    if (!u32) u32 = LoadLibraryA("user32.dll");
    real_ShowCursor = (ShowCursor_t)GetProcAddress(u32, "ShowCursor");
    real_ClipCursor = (ClipCursor_t)GetProcAddress(u32, "ClipCursor");
    real_SetCapture = (SetCapture_t)GetProcAddress(u32, "SetCapture");
    real_ReleaseCapture = (ReleaseCapture_t)GetProcAddress(u32, "ReleaseCapture");
    g_trace = GetEnvironmentVariableA("HTAMOD_TRACE", NULL, 0) > 0;

    g_cwd_len = GetCurrentDirectoryA(sizeof g_cwd - 1, g_cwd);
    if (g_cwd_len && g_cwd[g_cwd_len - 1] != '\\') { g_cwd[g_cwd_len++] = '\\'; g_cwd[g_cwd_len] = 0; }

    if (real_GetFileAttributesA("mods") != INVALID_FILE_ATTRIBUTES) g_log = fopen("mods\\htamod.log", "w");
    load_modlist();
    logf_("htamod: %d mod(s) active, game dir %s\n", g_nmods, g_cwd);
    for (int i = 0; i < g_nmods; i++) logf_("  [%d] %s\n", i, g_mods[i]);
    apply_widescreen();

    const char *mods[] = {NULL, "msvcr71.dll", "msvcp71.dll", "mfc71.dll", "dxrender9_orig.dll",
                          "dxrender9.dll", "input_di8.dll", "sound.dll", "fmod.dll"};
    patch_module(GetModuleHandleA(NULL));
    for (int i = 1; i < 9; i++) {
        HMODULE h = GetModuleHandleA(mods[i]);
        if (h) patch_module(h);
    }
    return TRUE;
}
