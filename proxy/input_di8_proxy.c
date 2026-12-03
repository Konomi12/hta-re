/*
 * Proxy for Ex Machina's input_di8.dll (DirectInput 8 plugin).
 *
 * Loads the original as input_di8_orig.dll, forwards createIInput(host) and keeps
 * the returned IInput object. Exports hta_inject_key(dik_scancode, pressed), which
 * pushes an event into the plugin's own keyboard queue through its internal
 * push function (input_di8.dll RVA 0x2780, __thiscall(ushort code, u64 time, int pressed)),
 * exactly like its DirectInput reader thread does.
 */
#include <windows.h>
#include <stdint.h>

typedef void *(__cdecl *create_fn)(void *host);
typedef void(__attribute__((thiscall)) *push_fn)(void *self, unsigned short code, unsigned long long time, int pressed);

#define RVA_PUSH_KEY 0x2780

static void *g_input;
static push_fn g_push;

__declspec(dllexport) void *__cdecl createIInput(void *host)
{
    HMODULE h = LoadLibraryA("input_di8_orig.dll");
    if (!h) { MessageBoxA(NULL, "input_di8_orig.dll not found", "proxy", MB_OK); return NULL; }
    create_fn create = (create_fn)GetProcAddress(h, "createIInput");
    if (!create) return NULL;
    g_push = (push_fn)((char *)h + RVA_PUSH_KEY);
    g_input = create(host);
    return g_input;
}

__declspec(dllexport) int __cdecl hta_inject_key(int dik, int pressed)
{
    if (!g_input || !g_push) return 0;
    g_push(g_input, (unsigned short)(dik & 0xff), (unsigned long long)GetTickCount(), pressed ? 1 : 0);
    return 1;
}

/* Mouse: the DI thread accumulates x/y/wheel into +0x11c/+0x120/+0x124 and stores
 * the button bitmask at +0x134, all under the mutex at +0x17c; IInput::Update turns
 * the accumulators into per-frame deltas (GetParam 0..2), GetParam(3) = buttons. */
#define OFF_ACC_X 0x11c
#define OFF_ACC_Y 0x120
#define OFF_BUTTONS 0x134
#define OFF_MOUSE_MUTEX 0x17c

__declspec(dllexport) int __cdecl hta_mouse(int dx, int dy, int buttons)
{
    if (!g_input) return 0;
    char *p = (char *)g_input;
    HANDLE m = *(HANDLE *)(p + OFF_MOUSE_MUTEX);
    WaitForSingleObject(m, INFINITE);
    *(int *)(p + OFF_ACC_X) += dx;
    *(int *)(p + OFF_ACC_Y) += dy;
    *(int *)(p + OFF_BUTTONS) = buttons;
    ReleaseMutex(m);
    return 1;
}

#define OFF_ACC_WHEEL 0x124
__declspec(dllexport) int __cdecl hta_mouse_wheel(int delta)
{
    if (!g_input) return 0;
    char *p = (char *)g_input;
    HANDLE m = *(HANDLE *)(p + OFF_MOUSE_MUTEX);
    WaitForSingleObject(m, INFINITE);
    *(int *)(p + OFF_ACC_WHEEL) += delta;
    ReleaseMutex(m);
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reason; (void)reserved;
    return TRUE;
}
