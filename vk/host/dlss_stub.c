/* Built when the NVIDIA DLSS SDK is not present (ext/dl/dlss): DLSS reports unavailable. */
#include <vulkan/vulkan.h>
int hta_dlss_required_extensions(unsigned *ni, const char ***inst, unsigned *nd, const char ***devx) { *ni = *nd = 0; (void)inst; (void)devx; return 0; }
int hta_dlss_init(VkInstance a, VkPhysicalDevice b, VkDevice c, PFN_vkGetInstanceProcAddr d, PFN_vkGetDeviceProcAddr e, const char *f, const char *g)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; return 0; }
int hta_dlss_available(void) { return 0; }
int hta_dlss_create(VkCommandBuffer cb, unsigned a, unsigned b, unsigned c, unsigned d, int q) { (void)cb; (void)a; (void)b; (void)c; (void)d; (void)q; return 0; }
int hta_dlss_eval(VkCommandBuffer cb, VkImage a, VkImageView b, VkFormat c, VkImage d, VkImageView e, VkFormat f, VkImage g, VkImageView h,
                  VkFormat i, VkImage j, VkImageView k, VkFormat l, float m, float n, int o, float p)
{ (void)cb; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; (void)m; (void)n; (void)o; (void)p; return 0; }
void hta_dlss_shutdown(VkDevice d) { (void)d; }
