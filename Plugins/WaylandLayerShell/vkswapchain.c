/*
 * libmateswapchain: give the game's Vulkan swapchain an alpha channel.
 *
 * Unity creates its window swapchain with VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
 * so the Wayland WSI allocates an XRGB/XBGR image and the layer-shell surface
 * comes out as an opaque black rectangle. Wayland has no opaque-window concept;
 * asking for premultiplied alpha instead makes the driver keep the alpha Unity
 * renders (the main camera clears to transparent, as it already does on X11).
 *
 * libmatelayer's dlopen() hook substitutes this library when the player asks
 * for libvulkan.so.1, so every dlsym() on that handle lands here. Anything but
 * the swapchain entry points is forwarded to the real loader, which this
 * library pulls in through its DT_NEEDED dependency on libvulkan.so.1.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define EXPORT __attribute__((visibility("default")))

static PFN_vkGetInstanceProcAddr real_gipa;
static PFN_vkGetDeviceProcAddr real_gdpa;

static void resolve(void)
{
    if (real_gipa) return;
    /* Go through matelayer's saved real dlopen so the substitution above does
     * not hand us this shim again. */
    void *(*real_dlopen)(const char *, int) =
        (void *(*)(const char *, int))dlsym(RTLD_DEFAULT, "ml_real_dlopen");
    void *h = real_dlopen ? real_dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL) : NULL;
    if (h) {
        real_gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
        real_gdpa = (PFN_vkGetDeviceProcAddr)dlsym(h, "vkGetDeviceProcAddr");
    }
}

static VkResult VKAPI_CALL create_swapchain(VkDevice device,
        const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *alloc,
        VkSwapchainKHR *out)
{
    resolve();
    PFN_vkCreateSwapchainKHR real =
        real_gdpa ? (PFN_vkCreateSwapchainKHR)real_gdpa(device, "vkCreateSwapchainKHR") : NULL;
    if (!real) return VK_ERROR_EXTENSION_NOT_PRESENT;

    VkSwapchainCreateInfoKHR c = *info;
    if (!(c.compositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)) {
        c.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        if (real(device, &c, alloc, out) == VK_SUCCESS) return VK_SUCCESS;
    }
    return real(device, info, alloc, out);   /* driver may not support it */
}

EXPORT PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *name);
EXPORT PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *name);

EXPORT PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    resolve();
    if (!real_gipa) return NULL;
    if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)create_swapchain;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    return real_gipa(instance, name);
}

EXPORT PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    resolve();
    if (!real_gdpa) return NULL;
    if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)create_swapchain;
    return real_gdpa(device, name);
}

EXPORT VkResult VKAPI_CALL vkCreateSwapchainKHR(VkDevice device,
        const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *alloc,
        VkSwapchainKHR *out)
{
    return create_swapchain(device, info, alloc, out);
}
