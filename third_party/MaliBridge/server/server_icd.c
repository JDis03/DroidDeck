/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * A Vulkan driver library used without a loader (the idea from PR #48, kb7b8z5k9d-creator).
 *
 * --vulkan <lib> (or VKBRIDGE_SERVER_VULKAN) names the library the server takes its Vulkan from.
 * The system loader exports vkGetInstanceProcAddr and is used as before. A driver library itself
 * (an ICD: PanVK, Mesa's Turnip or lavapipe, a vendor driver copied beside the app) exports only the
 * loader-ICD interface, and Android's loader cannot be pointed at one (it ignores VK_ICD_FILENAMES),
 * so the server stood without a Vulkan at all. Here the server does the loader's part for one ICD:
 *   - vk_icdNegotiateLoaderICDInterfaceVersion first, with the highest version this code keeps to
 *     (5); an ICD without it is version 1 (vk_icdGetInstanceProcAddr without negotiation);
 *   - vk_icdGetInstanceProcAddr for every name, and vk_icdGetPhysicalDeviceProcAddr (version 4 and
 *     later) for a physical-device function it does not answer for an instance;
 *   - "vkGetInstanceProcAddr" asked of it answers this wrapper, so a lookup through it comes back
 *     here and not to the bare ICD;
 *   - below version 5 a Vulkan 1.0 ICD refuses an instance asking more (VK_ERROR_INCOMPATIBLE_DRIVER),
 *     which the loader prevents by asking 1.0 in its place; done the same here.
 * The handles are the ICD's own: its dispatchable objects keep the loader-magic word a loader
 * would overwrite with its dispatch table, and nothing in the server reads that word. Device
 * functions come from the ICD's vkGetDeviceProcAddr as before. The server needs no surfaces, so
 * which side owns VkSurfaceKHR (version 3) does not arise.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#define ICD_INTERFACE_WANTED 5u

typedef VkResult(VKAPI_PTR *PFN_icdNegotiate)(uint32_t *pSupportedVersion);

static struct {
    PFN_vkGetInstanceProcAddr gipa;  /* vk_icdGetInstanceProcAddr */
    PFN_vkGetInstanceProcAddr gpdpa; /* vk_icdGetPhysicalDeviceProcAddr (same signature) */
    PFN_vkCreateInstance create;
    uint32_t iface;
    uint32_t instance_version; /* the ICD's vkEnumerateInstanceVersion; 1.0 without it */
} icd;

static VKAPI_ATTR VkResult VKAPI_CALL icd_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out)
{
    const VkApplicationInfo *app = ci->pApplicationInfo;
    if (icd.instance_version < VK_API_VERSION_1_1 && app && app->apiVersion > VK_API_VERSION_1_0) {
        VkApplicationInfo app1 = *app;
        VkInstanceCreateInfo ci1 = *ci;
        app1.apiVersion = VK_API_VERSION_1_0;
        ci1.pApplicationInfo = &app1;
        VKB_ONCE(VKB_LOG_INFO, "Vulkan driver without a loader: a Vulkan 1.0 driver (interface %u); instances ask 1.0 of it", icd.iface);
        return icd.create(&ci1, a, out);
    }
    return icd.create(ci, a, out);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL icd_GetInstanceProcAddr(VkInstance inst, const char *name)
{
    if (!name) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)icd_GetInstanceProcAddr;
    PFN_vkVoidFunction f = icd.gipa(inst, name);
    if (!inst) {
        if (f && !strcmp(name, "vkCreateInstance") && icd.iface < 5 && icd.instance_version < VK_API_VERSION_1_1) {
            icd.create = (PFN_vkCreateInstance)f;
            return (PFN_vkVoidFunction)icd_CreateInstance;
        }
        return f;
    }
    if (!f && icd.gpdpa) f = icd.gpdpa(inst, name);
    return f;
}

PFN_vkGetInstanceProcAddr vkb_icd_entry(void *lib, const char *lib_name)
{
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) return NULL;
    PFN_icdNegotiate negotiate = (PFN_icdNegotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    uint32_t iface = 1;
    if (negotiate) {
        iface = ICD_INTERFACE_WANTED;
        VkResult r = negotiate(&iface);
        if (r != VK_SUCCESS) {
            VKB_ERR("%s: the driver turned down the loader-ICD interface (vk_icdNegotiateLoaderICDInterfaceVersion %d, version %u)", lib_name, r,
                    iface);
            return NULL;
        }
        if (iface > ICD_INTERFACE_WANTED) iface = ICD_INTERFACE_WANTED;
        if (iface < 2) iface = 2; /* an ICD that negotiates is version 2 at least */
    }
    memset(&icd, 0, sizeof(icd));
    icd.gipa = gipa;
    icd.iface = iface;
    if (iface >= 4) icd.gpdpa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetPhysicalDeviceProcAddr");
    icd.instance_version = VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion eiv = (PFN_vkEnumerateInstanceVersion)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (eiv && eiv(&icd.instance_version) != VK_SUCCESS) icd.instance_version = VK_API_VERSION_1_0;
    VKB_INFO("%s has no vkGetInstanceProcAddr: a Vulkan driver, used without a loader (loader-ICD interface %u%s, instance Vulkan %u.%u); "
             "taken as an ICD (vk_icdGetInstanceProcAddr, interface version %u%s)",
             lib_name, iface, negotiate ? "" : ", not negotiated", VK_API_VERSION_MAJOR(icd.instance_version),
             VK_API_VERSION_MINOR(icd.instance_version), negotiate ? iface : 0, negotiate ? "" : ", not negotiated");
    return icd_GetInstanceProcAddr;
}
