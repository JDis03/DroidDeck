/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VK_KHR_pipeline_library as a stub, for a driver without it (every Mali below r54: r44p1 Galaxy Tab S10+,
 * r49p1 Mali-G925 tablet; neither it nor VK_EXT_graphics_pipeline_library).
 *
 * DXVK >= 2.7 (v2.7.1, proton-cachyos 10.0) lists VK_KHR_pipeline_library as REQUIRED (dxvk_device_info.cpp:878,
 * "Dependency for graphics pipeline library"; VK_EXT_graphics_pipeline_library itself is optional, :817) and
 * drops an adapter without it: "Skipping: Device does not support required feature 'khrPipelineLibrary'",
 * then "No adapters found" (the G925 tablet, RE8). The extension has no features and no commands of its own: it
 * only lets a pipeline be made with VK_PIPELINE_CREATE_LIBRARY_BIT_KHR, or from libraries
 * (VkPipelineLibraryCreateInfoKHR), and that needs VK_EXT_graphics_pipeline_library or ray tracing, which
 * the bridge does not offer here (DXVK's every library use sits behind its graphics-pipeline-library check:
 * canUsePipelineLibrary; vkd3d-proton's behind graphicsPipelineLibrary and the RT extensions). So:
 *   - the client lists it (spec 1; client/emu.c, not the shared list: the in-process layer has no such refusal) when the driver does not;
 *   - vkCreateDevice keeps it from the driver (the filter drops names the driver lacks), said once per device;
 *   - a pipeline made with the library bit (flags, or VkPipelineCreateFlags2CreateInfo) or from libraries
 *     is refused with VK_ERROR_FEATURE_NOT_PRESENT, handles VK_NULL_HANDLE, said once per device.
 * Valid usage: a library bit without the graphicsPipelineLibrary / ray tracing feature enabled is a VUID
 * violation, so any result is allowed; the registry lists no result code for it, and FEATURE_NOT_PRESENT is
 * the one that says what is wrong (the other candidates: out of memory, compile-required, device lost).
 * An app that checks the extension and then the feature never gets here.
 * Where the driver has the extension nothing is installed (the call goes to the driver as before).
 * Cost: one flags test per graphics pipeline create, only on a device made with the stub.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

static PFN_vkCreateGraphicsPipelines next_gfx[4096];
static int told[4096]; /* the refusal said once per device */

/* the create info asks for a library: the bit in the flags or in VkPipelineCreateFlags2CreateInfo, or libraries to link */
static int wants_library(const VkGraphicsPipelineCreateInfo *ci)
{
    if (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) return 1;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO &&
            (((const VkPipelineCreateFlags2CreateInfo *)b)->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR))
            return 1;
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR &&
            ((const VkPipelineLibraryCreateInfoKHR *)b)->libraryCount)
            return 1;
    }
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL plib_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                                  const VkGraphicsPipelineCreateInfo *infos,
                                                                  const VkAllocationCallbacks *al, VkPipeline *out)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkCreateGraphicsPipelines next = t && t->id < 4096 ? next_gfx[t->id] : NULL;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; infos && i < n; i++)
        if (wants_library(&infos[i])) {
            if (!__atomic_exchange_n(&told[t->id], 1, __ATOMIC_RELAXED))
                VKB_WARN("VK_KHR_pipeline_library: a pipeline library asked for (LIBRARY_BIT or VkPipelineLibraryCreateInfoKHR; "
                         "create info %u of %u) without VK_EXT_graphics_pipeline_library: refused with VK_ERROR_FEATURE_NOT_PRESENT",
                         i, n);
            if (out)
                for (uint32_t k = 0; k < n; k++) out[k] = VK_NULL_HANDLE;
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
    return next(device, cache, n, infos, al, out);
}

void vkb_plib_device_install(vkb_srv_table *t, int stub)
{
    if (!stub || t->id >= 4096 || !t->dt.vkCreateGraphicsPipelines) return;
    told[t->id] = 0;
    VKB_INFO("VK_KHR_pipeline_library offered by the bridge (the driver has none): no pipeline libraries without "
             "VK_EXT_graphics_pipeline_library; DXVK >= 2.7 requires the extension");
    next_gfx[t->id] = t->dt.vkCreateGraphicsPipelines;
    t->dt.vkCreateGraphicsPipelines = plib_CreateGraphicsPipelines;
}
