#pragma once
#include "common.h"
#include "video/out/gpu/context.h"

bool mpvk_create_instance(struct mpvk_ctx *vk, const struct pl_vk_inst_params *params);
void mpvk_destroy_surface(struct mpvk_ctx *vk, VkSurfaceKHR surface);
bool mpvk_init(struct mpvk_ctx *vk, struct ra_ctx *ctx, const char *surface_ext);
void mpvk_uninit(struct mpvk_ctx *vk);
