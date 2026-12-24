// SPDX-FileCopyrightText: Copyright 2026 vfvx001 and the Peanuts Native contributors (this wrapper; ZeroFG itself is Apache-2.0 OR GPL-2.0-or-later, see app/NOTICE.md)
// SPDX-License-Identifier: GPL-3.0-or-later
// C face of ZeroFG's zerofg::Interpolator (its API is C++, the host is C). One engine, one caller: vka_framegen.c's ZeroFG path.
// ZeroFG records into the command buffer it is given and never submits, waits or presents (INTEGRATION.md): the host keeps all of that.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct zfg zfg;

typedef struct {
    VkInstance instance; VkPhysicalDevice physical_device; VkDevice device;
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    uint32_t api_version;                  // the logical device's effective version (1.3 or later is required)
    int synchronization2, extended_formats, shader_float16;   // what is ENABLED on the logical device, not what the GPU could do (vka_dev.c enables all it reports)
    uint32_t subgroup_size, subgroup_min_size, subgroup_max_size;   // VkPhysicalDeviceVulkan11Properties / 13Properties: ZeroFG's subgroup fast paths read them
    uint32_t subgroup_stages, subgroup_operations;                  // VkShaderStageFlags, VkSubgroupFeatureFlags
    uint32_t frame_contexts;               // one per phase of a pair, at least N + 1 for xN, at most 8
    int economy;                           // 1: ReallyZero, the economy engine; 0: Zero, the quality engine
} zfg_config;

typedef struct {
    VkImage image; VkImageView view;
    VkImageLayout layout;                  // the layout it is in when the recorded work runs (SHADER_READ_ONLY_OPTIMAL or GENERAL)
    VkFormat format; uint32_t width, height; VkImageUsageFlags usage;
    uint64_t sequence;                     // strictly increasing per real frame, 0 = unknown (every call is then a full record)
} zfg_image;

// 0 = success, else zerofg::Status: 1 invalid argument, 2 unsupported (keep the normal path), 3 out of memory, 4 Vulkan error. NULL on failure, *status says why.
// A failed create or resize on the automatic backend is tried once more on the portable one (INTEGRATION.md, Create).
zfg *zfg_create(const zfg_config *config, int *status);
// Outside a frame, with the queue idle (vka_queue_idle): a resize that falls back to the portable backend replaces the engine, and the old one must not be in use.
int zfg_resize(zfg *z, uint32_t width, uint32_t height, VkFormat input_format, VkFormat output_format);
// phase strictly between 0 and 1: (g + 1) / (ngen + 1) for generated frame g. Each phase of a pair gets its own context index; reuse an index only
// after the submission that used it has completed. previous and current must stay alive until the pair's last phase completes.
int zfg_interpolate(zfg *z, VkCommandBuffer cb, uint32_t context, const zfg_image *previous, const zfg_image *current, float phase, const zfg_image *output);
void zfg_destroy(zfg *z);   // no submission that used it may still be running (vka_queue_idle first)

#ifdef __cplusplus
}
#endif
