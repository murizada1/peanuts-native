// SPDX-FileCopyrightText: Copyright 2026 vfvx001 and the Peanuts Native contributors (this wrapper; ZeroFG itself is Apache-2.0 OR GPL-2.0-or-later, see app/NOTICE.md)
// SPDX-License-Identifier: GPL-3.0-or-later
#include "zerofg_c.h"
#include <memory>
#include <new>
#include "zerofg/zerofg.h"

struct zfg {
    zerofg::CreateInfo info;
    std::unique_ptr<zerofg::Interpolator> engine;
};

static std::unique_ptr<zerofg::Interpolator> make(zerofg::CreateInfo &info, zerofg::Backend backend, zerofg::Status *status) {
    info.backend = backend;
    return zerofg::Interpolator::Create(info, status);
}

static zerofg::Image wrap(const zfg_image &i) {
    zerofg::Image o;
    o.image = i.image; o.view = i.view; o.layout = i.layout; o.format = i.format;
    o.width = i.width; o.height = i.height; o.usage = i.usage; o.sequence = i.sequence;
    return o;
}

extern "C" {

zfg *zfg_create(const zfg_config *c, int *status) {
    zerofg::Status st = zerofg::Status::kSuccess;
    zfg *z = new (std::nothrow) zfg;
    if (!z) { if (status) *status = (int)zerofg::Status::kOutOfMemory; return nullptr; }
    z->info.vulkan.instance = c->instance; z->info.vulkan.physical_device = c->physical_device; z->info.vulkan.device = c->device;
    z->info.vulkan.get_instance_proc_addr = c->get_instance_proc_addr;
    z->info.mode = c->economy ? zerofg::Mode::kReallyZero : zerofg::Mode::kZero;
    z->info.frame_context_count = c->frame_contexts;
    z->info.capabilities.effective_api_version = c->api_version;
    z->info.capabilities.synchronization2_enabled = c->synchronization2 != 0;
    z->info.capabilities.shader_storage_image_extended_formats_enabled = c->extended_formats != 0;
    z->info.capabilities.shader_float16_enabled = c->shader_float16 != 0;
    z->info.capabilities.shader_float16_supported = c->shader_float16 != 0;   // (vka_dev.c enables what the GPU supports)
    z->info.capabilities.subgroup_size = c->subgroup_size;
    z->info.capabilities.subgroup_min_size = c->subgroup_min_size;
    z->info.capabilities.subgroup_max_size = c->subgroup_max_size;
    z->info.capabilities.subgroup_supported_stages = c->subgroup_stages;
    z->info.capabilities.subgroup_supported_operations = c->subgroup_operations;
    z->engine = make(z->info, zerofg::Backend::kAuto, &st);
    if (!z->engine) z->engine = make(z->info, zerofg::Backend::kCompat, &st);
    if (!z->engine) { delete z; if (status) *status = (int)st; return nullptr; }
    if (status) *status = 0;
    return z;
}

int zfg_resize(zfg *z, uint32_t width, uint32_t height, VkFormat input_format, VkFormat output_format) {
    zerofg::Status st = z->engine->Resize(width, height, input_format, output_format);
    if (st == zerofg::Status::kSuccess || z->info.backend != zerofg::Backend::kAuto) return (int)st;
    zerofg::Status again = zerofg::Status::kSuccess;
    std::unique_ptr<zerofg::Interpolator> portable = make(z->info, zerofg::Backend::kCompat, &again);
    if (!portable) { z->info.backend = zerofg::Backend::kAuto; return (int)st; }   // keep the engine we have; the caller sees the first failure
    again = portable->Resize(width, height, input_format, output_format);
    if (again != zerofg::Status::kSuccess) { z->info.backend = zerofg::Backend::kAuto; return (int)st; }
    z->engine = std::move(portable);
    return 0;
}

int zfg_interpolate(zfg *z, VkCommandBuffer cb, uint32_t context, const zfg_image *previous, const zfg_image *current, float phase, const zfg_image *output) {
    return (int)z->engine->Interpolate(cb, context, wrap(*previous), wrap(*current), phase, wrap(*output));
}

void zfg_destroy(zfg *z) { delete z; }

}
