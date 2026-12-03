/* i686 PE: can a 32-bit Win32 process under Proton create a Vulkan instance + device? */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <stdio.h>
#include <vulkan/vulkan.h>
int main(void)
{
    FILE *o = fopen("vkprobe.txt", "w");
    HMODULE h = LoadLibraryA("vulkan-1.dll");
    if (!h) { fprintf(o, "no vulkan-1.dll\n"); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(h, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    const char *ext[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "hta-vk", 1, "hta-vk", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 2, ext};
    VkInstance inst;
    VkResult r = ci(&ici, NULL, &inst);
    fprintf(o, "vkCreateInstance = %d\n", r);
    if (r) return 1;
    PFN_vkEnumeratePhysicalDevices epd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties ede = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 8; VkPhysicalDevice pd[8];
    epd(inst, &n, pd);
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p; gpp(pd[i], &p);
        uint32_t ne = 0; ede(pd[i], NULL, &ne, NULL);
        VkExtensionProperties *e = malloc(ne * sizeof *e); ede(pd[i], NULL, &ne, e);
        int rt = 0, rq = 0;
        for (uint32_t k = 0; k < ne; k++) {
            if (!strcmp(e[k].extensionName, "VK_KHR_ray_tracing_pipeline")) rt = 1;
            if (!strcmp(e[k].extensionName, "VK_KHR_ray_query")) rq = 1;
        }
        fprintf(o, "%s api %u.%u.%u  ext=%u rt_pipeline=%d ray_query=%d\n", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
                VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), ne, rt, rq);
    }
    fclose(o);
    return 0;
}
