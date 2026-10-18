#include "video/out/placebo/utils.h"
#include "utils.h"

#if HAVE_ANDROID
#include <dlfcn.h>
#endif

bool mpvk_create_instance(struct mpvk_ctx *vk, const struct pl_vk_inst_params *params)
{
#if HAVE_ANDROID
    struct pl_vk_inst_params local = *params;
    if (!local.get_proc_addr) {
        // API 23 can load libmpv even when the system has no Vulkan loader.
        vk->loader = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!vk->loader)
            return false;
        local.get_proc_addr = (PFN_vkGetInstanceProcAddr)
            dlsym(vk->loader, "vkGetInstanceProcAddr");
        if (!local.get_proc_addr)
            return false;
    }
    params = &local;
#endif
    vk->vkinst = pl_vk_inst_create(vk->pllog, params);
    return vk->vkinst != NULL;
}

bool mpvk_init(struct mpvk_ctx *vk, struct ra_ctx *ctx, const char *surface_ext)
{
    vk->pllog = mppl_log_create(ctx, ctx->vo->log);
    if (!vk->pllog)
        goto error;

    const char *exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        surface_ext,
    };

    mppl_log_set_probing(vk->pllog, true);
    bool created = mpvk_create_instance(vk, &(struct pl_vk_inst_params) {
        .debug = ctx->opts.debug,
        .debug_extra = ctx->opts.debug,
        .extensions = exts,
        .num_extensions = MP_ARRAY_SIZE(exts),
    });
    mppl_log_set_probing(vk->pllog, false);
    if (!created)
        goto error;

    vk->inst_extensions = vk->vkinst->extensions;
    vk->num_inst_extensions = vk->vkinst->num_extensions;
    return true;

error:
    mpvk_uninit(vk);
    return false;
}

void mpvk_destroy_surface(struct mpvk_ctx *vk, VkSurfaceKHR surface)
{
    if (!surface)
        return;

    mp_assert(vk->vkinst && vk->vkinst->get_proc_addr);
    PFN_vkDestroySurfaceKHR destroy_surface = (PFN_vkDestroySurfaceKHR)
        vk->vkinst->get_proc_addr(vk->vkinst->instance, "vkDestroySurfaceKHR");
    if (destroy_surface)
        destroy_surface(vk->vkinst->instance, surface, NULL);
}

void mpvk_uninit(struct mpvk_ctx *vk)
{
    mpvk_destroy_surface(vk, vk->surface);
    vk->surface = VK_NULL_HANDLE;
    TA_FREEP(&vk->extra_queues);
    pl_vk_inst_destroy(&vk->vkinst);
#if HAVE_ANDROID
    if (vk->loader) {
        dlclose(vk->loader);
        vk->loader = NULL;
    }
#endif
    pl_log_destroy(&vk->pllog);
}
