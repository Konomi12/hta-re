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

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reason; (void)reserved;
    return TRUE;
}
