/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <time.h>

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include "osdep/timer.h"
#include "video/out/android_common.h"
#include "common.h"
#include "context.h"
#include "present.h"
#include "utils.h"

struct priv {
    struct mpvk_ctx vk;
};

static VkSurfaceKHR android_create_surface(struct ra_ctx *ctx,
                                           ANativeWindow *native_window,
                                           int msgl)
{
    struct priv *p = ctx->priv;
    struct mpvk_ctx *vk = &p->vk;
    if (!native_window) {
        MP_MSG(ctx, msgl, "Missing Android native window\n");
        return VK_NULL_HANDLE;
    }

    VkAndroidSurfaceCreateInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
         .window = native_window,
    };

    VkInstance inst = vk->vkinst->instance;
    PFN_vkCreateAndroidSurfaceKHR create_surface = (PFN_vkCreateAndroidSurfaceKHR)
        vk->vkinst->get_proc_addr(inst, "vkCreateAndroidSurfaceKHR");
    if (!create_surface ||
        !vk->vkinst->get_proc_addr(inst, "vkDestroySurfaceKHR"))
    {
        MP_MSG(ctx, msgl, "Failed to load Android Vulkan surface functions\n");
        return VK_NULL_HANDLE;
    }

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkResult res = create_surface(inst, &info, NULL, &surface);
    if (res != VK_SUCCESS) {
        MP_MSG(ctx, msgl, "Failed creating Android surface\n");
        return VK_NULL_HANDLE;
    }

    return surface;
}

static void android_uninit(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    ra_vk_ctx_uninit(ctx);
    mpvk_uninit(&p->vk);

    vo_android_uninit(ctx->vo);
}

static bool android_check_visible(struct ra_ctx *ctx)
{
    return vo_android_has_native_window(ctx->vo) &&
           ra_vk_ctx_has_surface(ctx);
}

#ifdef PL_HAVE_VULKAN_PRESENTATION_FEEDBACK
static void android_get_vsync(struct ra_ctx *ctx, struct vo_vsync_info *info)
{
    info->queue_display_time_only = true;
    info->displayed_estimated = true;
    struct priv *p = ctx->priv;
    struct pl_vulkan_presentation_feedback feedback;
    if (!p->vk.swapchain ||
        !pl_vulkan_get_presentation_feedback(p->vk.swapchain, &feedback)) {
        return;
    }
    if (feedback.latest_submit_begin_ns > INT64_MAX ||
        feedback.matched_submit_begin_ns > INT64_MAX ||
        feedback.actual_present_ns > INT64_MAX) {
        return;
    }

    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before)) {
        MP_ERR(ctx, "Failed reading presentation clock\n");
        return;
    }
    int64_t now = mp_time_ns();
    if (clock_gettime(CLOCK_MONOTONIC, &after)) {
        MP_ERR(ctx, "Failed reading presentation clock\n");
        return;
    }
    if (before.tv_sec < 0 || after.tv_sec < 0 ||
        before.tv_sec > (INT64_MAX - before.tv_nsec) / 1000000000 ||
        after.tv_sec > (INT64_MAX - after.tv_nsec) / 1000000000) {
        return;
    }

    // Historical feedback estimates the latest accepted presentation. It is
    // not a measurement of that frame, nor a count of physical vsyncs.
    info->displayed_time = mpvk_present_time(
        feedback.latest_submit_begin_ns, feedback.matched_submit_begin_ns,
        feedback.actual_present_ns,
        MP_TIME_S_TO_NS(before.tv_sec) + before.tv_nsec, now,
        MP_TIME_S_TO_NS(after.tv_sec) + after.tv_nsec);
}
#endif

static bool android_init(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv = talloc_zero(ctx, struct priv);
    struct mpvk_ctx *vk = &p->vk;
    int msgl = ctx->opts.probing ? MSGL_V : MSGL_ERR;

    if (!vo_android_init(ctx->vo))
        goto fail;

    if (!mpvk_init(vk, ctx, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME))
        goto fail;

    struct ra_ctx_params params = {
        .check_visible = android_check_visible,
#ifdef PL_HAVE_VULKAN_PRESENTATION_FEEDBACK
        .get_vsync = android_get_vsync,
#endif
        // Rotated SurfaceViews may stay suboptimal even after recreation.
        // surfaceChanged drives explicit resizes through android_reconfig.
        .allow_suboptimal = true,
        // Storage-capable 10-bit swapchains can prevent hardware composition
        // when Android applies a display rotation. Keep the presentation image
        // renderable and blit-capable so the driver may choose a tiled layout.
        .disable_swapchain_storage = true,
    };

    vk->surface = android_create_surface(ctx, vo_android_native_window(ctx->vo),
                                         msgl);
    if (vk->surface == VK_NULL_HANDLE)
        goto fail;

    if (!ra_vk_ctx_init(ctx, vk, params, VK_PRESENT_MODE_FIFO_KHR))
        goto fail;

    ctx->swapchain->color_hint_cache_enabled = true;
    ctx->supports_auto_colorspace_hint = true;
    return true;
fail:
    android_uninit(ctx);
    return false;
}

static bool android_reconfig(struct ra_ctx *ctx)
{
    if (!vo_android_has_native_window(ctx->vo))
        return true;

    int w, h;
    if (!vo_android_surface_size(ctx->vo, &w, &h))
        return false;

    // Update window geometry to prevent screen tearing
    ANativeWindow *native_window = vo_android_native_window(ctx->vo);
    if (native_window) {
        int32_t current_format = ANativeWindow_getFormat(native_window);
        ANativeWindow_setBuffersGeometry(native_window, w, h, current_format);
    }

    ra_vk_ctx_resize(ctx, w, h);
    return true;
}

static bool android_detach_window(struct ra_ctx *ctx)
{
    if (!ra_vk_ctx_detach_surface(ctx))
        return false;

    vo_android_set_native_window(ctx->vo, NULL);
    return true;
}

static bool android_update_window(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    struct mpvk_ctx *vk = &p->vk;
    if (ctx->vo->opts->WinID == 0 || ctx->vo->opts->WinID == -1)
        return android_detach_window(ctx);

    ANativeWindow *native_window = vo_android_create_native_window(ctx->vo);
    if (!native_window)
        return false;

    VkSurfaceKHR surface = android_create_surface(ctx, native_window, MSGL_ERR);
    if (surface == VK_NULL_HANDLE)
        goto fail;

    if (!ra_vk_ctx_replace_surface(ctx, surface, VK_PRESENT_MODE_FIFO_KHR)) {
        mpvk_destroy_surface(vk, surface);
        goto fail;
    }

    vo_android_set_native_window(ctx->vo, native_window);
    if (!android_reconfig(ctx))
        return false;

    return true;

fail:
    ANativeWindow_release(native_window);
    return false;
}

static int android_control(struct ra_ctx *ctx, int *events, int request, void *arg)
{
    switch (request) {
    case VOCTRL_UPDATE_WINDOW:
        if (!android_update_window(ctx))
            return VO_FALSE;
        *events |= VO_EVENT_RESIZE | VO_EVENT_EXPOSE;
        return VO_TRUE;
    }

    return VO_NOTIMPL;
}

const struct ra_ctx_fns ra_ctx_vulkan_android = {
    .type           = "vulkan",
    .name           = "androidvk",
    .description    = "Android/Vulkan",
    .reconfig       = android_reconfig,
    .control        = android_control,
    .init           = android_init,
    .uninit         = android_uninit,
};
