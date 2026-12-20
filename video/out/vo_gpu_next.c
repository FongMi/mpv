/*
 * Copyright (C) 2021 Niklas Haas
 *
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

#include <libplacebo/colorspace.h>
#include <libplacebo/swapchain.h>

#include "common/common.h"
#include "common/msg.h"
#include "common/stats.h"
#include "misc/bstr.h"
#include "options/m_config.h"
#include "sub/osd.h"
#include "video/hwdec.h"
#include "video/mp_image.h"
#include "vo.h"
#include "gpu/context.h"
#include "gpu_next/context.h"
#include "gpu_next/video.h"

#if HAVE_ANDROID_MEDIA_NDK && HAVE_VULKAN
#include "hwdec/hwdec_aimagereader_vk.h"
#endif

#if HAVE_ANDROID
#include "android_common.h"
#include "android_osd_overlay.h"
#endif

struct priv {
    struct mp_log *log;
    struct ra_ctx *ra_ctx;
    struct gpu_ctx *context;
    pl_swapchain sw;
    struct mppl_video *renderer;
    struct stats_ctx *stats;
    bool frame_pending;
    enum vo_dovi_output frame_dovi_output;
    uint64_t frame_fel_id;
    uint64_t last_fel_frame_id;
#if HAVE_ANDROID
    struct android_osd_overlay *osd_overlay;
#endif
    struct mp_image_params target_params;
};

static pl_swapchain get_active_swapchain(struct priv *p)
{
    pl_swapchain sw;
    return ra_ctx_get_pl_swapchain(p->ra_ctx, &sw) ? sw : p->sw;
}

static bool set_colorspace_hint(struct priv *p, struct pl_color_space *hint)
{
    struct ra_swapchain *sw = p->ra_ctx->swapchain;
    pl_swapchain pl_sw = get_active_swapchain(p);
    if (!hint) {
        ra_swapchain_set_color(sw, pl_sw, NULL);
        return false;
    }

    struct mp_image_params params = {
        .color = *hint,
        .repr = {
            .sys = PL_COLOR_SYSTEM_RGB,
            .levels = mppl_video_get_output_levels(p->renderer),
            .alpha = p->ra_ctx->opts.want_alpha ? PL_ALPHA_INDEPENDENT : PL_ALPHA_NONE,
        },
    };

    enum ra_color_hint_result result = ra_swapchain_set_color(
        sw, pl_sw, &params);
    if (result == RA_COLOR_HINT_EXTERNAL)
        *hint = params.color;
    return result == RA_COLOR_HINT_EXTERNAL;
}

static bool draw_frame(struct vo *vo, struct vo_frame *frame)
{
#if HAVE_ANDROID
    vo_android_surface_frame_drawn(vo, 0, 0);
#endif
    struct priv *p = vo->priv;
    struct ra_swapchain *sw = p->ra_ctx->swapchain;

    bool external_osd = false;
#if HAVE_ANDROID
    external_osd = android_osd_overlay_active(p->osd_overlay);
    if (external_osd) {
        double pts = frame->current ? frame->current->pts : MP_NOPTS_VALUE;
        if (!android_osd_overlay_render(p->osd_overlay, pts)) {
            vo_event(vo, VO_EVENT_WIN_STATE);
            vo_report_backend_error(vo);
            return VO_FALSE;
        }
    }
#endif

    struct pl_color_space display_csp = {0};
    // TODO: Implement this for all backends
    if (sw->fns->target_csp)
        display_csp = sw->fns->target_csp(sw);
    float display_ref_luma = sw->fns->target_ref_luma ? sw->fns->target_ref_luma(sw) : 0;
    bool backend_error;
    if (!mppl_video_begin_frame(p->renderer, frame, display_csp,
                                display_ref_luma, &backend_error))
    {
        if (backend_error)
            vo_report_backend_error(vo);
        return VO_FALSE;
    }

    struct pl_color_space hint = {0};
    bool external_params = false;
    enum mppl_video_hint hint_mode = mppl_video_get_target_hint(p->renderer, frame, &hint);
    bool fel_gles = vo->extra.android_dovi_fel && frame->current &&
                    frame->current->hw_device_ref &&
                    strcmp(p->ra_ctx->fns->name, "android") == 0;
    if (fel_gles) {
        hint.primaries = PL_COLOR_PRIM_BT_2020;
        hint.transfer = PL_COLOR_TRC_PQ;
        hint_mode = MPPL_VIDEO_HINT_SET;
        external_params = set_colorspace_hint(p, &hint);
        if (!external_params || hint.transfer != PL_COLOR_TRC_PQ) {
            mppl_video_skip_frame(p->renderer, frame);
            vo_report_backend_error(vo);
            return VO_FALSE;
        }
    } else if (hint_mode == MPPL_VIDEO_HINT_SET) {
        external_params = set_colorspace_hint(p, &hint);
    } else if (hint_mode == MPPL_VIDEO_HINT_NONE) {
        external_params = set_colorspace_hint(p, NULL);
    }

    struct pl_swapchain_frame swframe;
    bool should_draw = sw->fns->start_frame(sw, NULL); // for wayland logic
    pl_swapchain pl_sw = get_active_swapchain(p);
    if (!pl_sw || !should_draw || !pl_swapchain_start_frame(pl_sw, &swframe)) {
        mppl_video_skip_frame(p->renderer, frame);
        if (mppl_video_take_source_capture_error(p->renderer) ||
            ((vo->extra.android_dovi_p5 || vo->extra.android_dovi_fel) &&
             should_draw && pl_sw))
            vo_report_backend_error(vo);
        return VO_FALSE;
    }

    if (external_params)
        swframe.color_space = hint;
    int fb_depth = sw->fns->color_depth ? sw->fns->color_depth(sw) : 0;

    struct mp_image_params target_params;
    bool rendered_video;
    bool dovi_fel = frame->current && frame->current->hw_device_ref &&
                    frame->current->enhancement_layer;
    uint64_t previous_fel_frames =
        dovi_fel ? mppl_video_get_dovi_fel_rendered(p->renderer) : 0;
    bool ok = mppl_video_render_frame(p->renderer, frame, &swframe, fb_depth,
                                      hint_mode == MPPL_VIDEO_HINT_NONE ? NULL : &hint,
                                      external_osd, &target_params,
                                      &rendered_video, &backend_error);
    if (backend_error)
        vo_report_backend_error(vo);
    p->frame_pending = true;
    p->frame_dovi_output = VO_DOVI_NONE;
    if (ok && !backend_error && rendered_video && frame->current) {
        const struct mp_image_params *params = &frame->current->params;
        if (dovi_fel) {
            p->frame_dovi_output = VO_DOVI_FEL;
        } else if (params->dovi_fel_p81) {
            p->frame_dovi_output = VO_DOVI_P81;
        } else if (vo->extra.android_dovi_fel) {
            // The pair filter consumes an EL without residuals before rendering.
            if (params->repr.dovi)
                p->frame_dovi_output = VO_DOVI_ZERO_RESIDUAL;
            else if (params->color.transfer == PL_COLOR_TRC_PQ)
                p->frame_dovi_output = VO_DOVI_HDR10;
        }
    }
    bool reconstructed_fel = p->frame_dovi_output == VO_DOVI_FEL &&
        mppl_video_get_dovi_fel_rendered(p->renderer) != previous_fel_frames;
    p->frame_fel_id = reconstructed_fel ? frame->frame_id : 0;
#if HAVE_ANDROID
    if (rendered_video)
        vo_android_surface_frame_drawn(vo, swframe.fbo->params.w,
                                       swframe.fbo->params.h);
#endif
    if (!ok)
        return VO_TRUE;

    mp_mutex_lock(&vo->params_mutex);
    p->target_params = target_params;
    vo->target_params = &p->target_params;

    if (vo->params) {
        // Augment metadata with the peak detection results
        vo->has_peak_detect_values = mppl_video_get_hdr_metadata(p->renderer,
                                                                 &vo->params->color.hdr);
    }
    mp_mutex_unlock(&vo->params_mutex);

    return VO_TRUE;
}

static void publish_motion_info(struct vo *vo, struct mppl_video *renderer)
{
    struct voctrl_motion_info info;
    mppl_video_get_motion_info(renderer, &info);
    vo_set_motion_info(vo, &info);
}

static void publish_dovi_fel_info(struct vo *vo, bool submitted)
{
    struct priv *p = vo->priv;
    enum vo_dovi_output output = submitted ? p->frame_dovi_output : VO_DOVI_NONE;
    bool new_frame = output == VO_DOVI_FEL && p->frame_fel_id > p->last_fel_frame_id;
    // Only the VO thread writes this state.
    if (output == vo->dovi_output && !new_frame)
        return;

    mp_mutex_lock(&vo->params_mutex);
    vo->dovi_output = output;
    if (new_frame) {
        vo->dovi_fel_frames++;
        p->last_fel_frame_id = p->frame_fel_id;
    }
    mp_mutex_unlock(&vo->params_mutex);
}

static void flip_page(struct vo *vo)
{
    struct priv *p = vo->priv;
    pl_swapchain pl_sw = get_active_swapchain(p);

    bool submitted = false;
    if (p->frame_pending) {
        stats_time_start(p->stats, "present-submit");
        submitted = pl_sw && pl_swapchain_submit_frame(pl_sw);
        stats_time_end(p->stats, "present-submit");
        if (pl_sw && !submitted) {
            MP_ERR(vo, "Failed presenting frame!\n");
            if (vo->extra.android_dovi_p5 || vo->extra.android_dovi_fel)
                vo_report_backend_error(vo);
        }
        publish_dovi_fel_info(vo, submitted);
        p->frame_pending = false;
    }

#if HAVE_ANDROID
    if (!submitted) {
        stats_time_start(p->stats, "present-notify");
        vo_android_surface_frame_drawn(vo, 0, 0);
        stats_time_end(p->stats, "present-notify");
    }
#endif
    stats_time_start(p->stats, "present-swap");
    gpu_ctx_swap_buffers(p->context);
    stats_time_end(p->stats, "present-swap");
    mppl_video_report_motion_stats(p->renderer, submitted);
    publish_motion_info(vo, p->renderer);
#if HAVE_ANDROID
    if (submitted && strcmp(p->ra_ctx->fns->type, "vulkan") == 0) {
        stats_time_start(p->stats, "present-notify");
        vo_android_surface_frame_presented(vo, vo->dwidth, vo->dheight);
        stats_time_end(p->stats, "present-notify");
    }
    stats_time_start(p->stats, "present-osd");
    bool osd_ok = android_osd_overlay_present(p->osd_overlay);
    stats_time_end(p->stats, "present-osd");
    if (!osd_ok) {
        vo_event(vo, VO_EVENT_WIN_STATE);
        vo_report_backend_error(vo);
    }
#endif
}

static void get_vsync(struct vo *vo, struct vo_vsync_info *info)
{
    struct priv *p = vo->priv;
    struct ra_swapchain *sw = p->ra_ctx->swapchain;
    if (sw->fns->get_vsync) {
        stats_time_start(p->stats, "present-vsync");
        sw->fns->get_vsync(sw, info);
        stats_time_end(p->stats, "present-vsync");
    }
}

static int query_format(struct vo *vo, int format)
{
    struct priv *p = vo->priv;
    return mppl_video_check_format(p->renderer, format);
}

static struct mp_image *get_image(struct vo *vo, int imgfmt, int w, int h,
                                  int stride_align, int flags)
{
    struct priv *p = vo->priv;
    return mppl_video_get_image(p->renderer, imgfmt, w, h, stride_align, flags);
}

static struct mp_image *get_image_ts(struct vo *vo, int imgfmt, int w, int h,
                                     int stride_align, int flags)
{
    struct priv *p = vo->priv;
    if (!p->context->gpu->limits.thread_safe)
        return NULL;
    return get_image(vo, imgfmt, w, h, stride_align, flags);
}

static void resize(struct vo *vo)
{
    struct priv *p = vo->priv;
    struct mp_rect src, dst;
    struct mp_osd_res osd;
#if HAVE_ANDROID
    android_osd_overlay_invalidate_geometry(p->osd_overlay);
    android_osd_overlay_get_video_rects(p->osd_overlay, &src, &dst, &osd);
#else
    vo_get_src_dst_rects(vo, &src, &dst, &osd);
#endif
    if (vo->dwidth && vo->dheight) {
        gpu_ctx_resize(p->context, vo->dwidth, vo->dheight);
        vo->want_redraw = true;
    }

    mppl_video_resize(p->renderer, src, dst, osd);
}

static int reconfig(struct vo *vo, struct mp_image_params *params)
{
    struct priv *p = vo->priv;
    if (!p->ra_ctx->fns->reconfig(p->ra_ctx))
        return -1;

    if (params)
        mppl_video_config(p->renderer, params);
    resize(vo);
    mp_mutex_lock(&vo->params_mutex);
    vo->target_params = NULL;
    vo->dovi_output = VO_DOVI_NONE;
    if (params)
        vo->dovi_fel_frames = 0;
    mp_mutex_unlock(&vo->params_mutex);
    return 0;
}

// Returns whether the ICC profile was updated (even on failure)
static bool update_auto_profile(struct priv *p, int *events)
{
    if (!mppl_video_icc_auto_enabled(p->renderer))
        return false;

    MP_VERBOSE(p, "Querying ICC profile...\n");
    bstr icc = {0};
    int r = p->ra_ctx->fns->control(p->ra_ctx, events, VOCTRL_GET_ICC_PROFILE, &icc);

    if (r != VO_NOTAVAIL) {
        if (r == VO_FALSE) {
            MP_WARN(p, "Could not retrieve an ICC profile.\n");
        } else if (r == VO_NOTIMPL) {
            MP_ERR(p, "icc-profile-auto not implemented on this platform.\n");
        }

        mppl_video_set_icc_profile(p->renderer, icc);
        return true;
    }

    return false;
}

static int control(struct vo *vo, uint32_t request, void *data)
{
    struct priv *p = vo->priv;

    switch (request) {
#if HAVE_ANDROID
    case VOCTRL_GET_ANDROID_VIDEO_SURFACE_TRANSFORM:
        *(bool *)data = android_osd_overlay_transforms_video(p->osd_overlay);
        return VO_TRUE;
    case VOCTRL_UPDATE_OSD_SIZE:
        android_osd_overlay_invalidate_geometry(p->osd_overlay);
        vo->want_redraw = true;
        return VO_TRUE;
    case VOCTRL_UPDATE_OSD_SURFACE:
    case VOCTRL_UPDATE_WINDOW:
        if (!android_osd_overlay_set_surface(p->osd_overlay,
                                             vo->opts->android_osd_wid))
            return VO_FALSE;
        resize(vo);
        if (request == VOCTRL_UPDATE_OSD_SURFACE)
            return VO_TRUE;
        break;
#endif
    case VOCTRL_SET_PANSCAN:
        resize(vo);
        return VO_TRUE;
    case VOCTRL_PAUSE:
        if (mppl_video_showing_interpolated_frame(p->renderer))
            vo->want_redraw = true;
        mppl_video_set_paused(p->renderer, true);
        publish_motion_info(vo, p->renderer);
        return VO_TRUE;
    case VOCTRL_RESUME:
        mppl_video_set_paused(p->renderer, false);
        publish_motion_info(vo, p->renderer);
        return VO_TRUE;

    case VOCTRL_UPDATE_RENDER_OPTS: {
        mppl_video_reload_options(p->renderer);
        publish_motion_info(vo, p->renderer);
        mppl_video_configure_queue(p->renderer, vo);

        p->ra_ctx->opts.want_alpha = mppl_video_want_alpha(p->renderer);
        if (p->ra_ctx->fns->update_render_opts)
            p->ra_ctx->fns->update_render_opts(p->ra_ctx);
        vo->want_redraw = true;

        // Also re-query the auto profile, in case `update_render_options`
        // unloaded a manually specified icc profile in favor of
        // icc-profile-auto
        int events = 0;
        update_auto_profile(p, &events);
        vo_event(vo, events);
        return VO_TRUE;
    }

    case VOCTRL_PREPARE_DECODER_FLUSH:
        return mppl_video_prepare_decoder_flush(p->renderer, data) ? VO_TRUE : VO_FALSE;

    case VOCTRL_RESET:
        mppl_video_reset(p->renderer);
        p->frame_dovi_output = VO_DOVI_NONE;
        mp_mutex_lock(&vo->params_mutex);
        vo->dovi_output = VO_DOVI_NONE;
        vo->dovi_fel_frames = 0;
        mp_mutex_unlock(&vo->params_mutex);
        publish_motion_info(vo, p->renderer);
        return VO_TRUE;

    case VOCTRL_PERFORMANCE_DATA:
        mppl_video_perfdata(p->renderer, data);
        return true;

    case VOCTRL_SCREENSHOT:
        mppl_video_screenshot(p->renderer, data);
        if (mppl_video_take_source_capture_error(p->renderer))
            vo_report_backend_error(vo);
        return true;

    case VOCTRL_EXTERNAL_RESIZE:
        reconfig(vo, NULL);
        return true;

    case VOCTRL_LOAD_HWDEC_API:
        mppl_video_load_hwdecs(p->renderer, vo->hwdec_devs, data);
        return true;
    }

    int events = 0;
    int r = p->ra_ctx->fns->control(p->ra_ctx, &events, request, data);
    if (events & VO_EVENT_ICC_PROFILE_CHANGED) {
        if (update_auto_profile(p, &events))
            vo->want_redraw = true;
    }
    if (events & VO_EVENT_RESIZE)
        resize(vo);
    if (events & VO_EVENT_EXPOSE)
        vo->want_redraw = true;
    vo_event(vo, events);

    return r;
}

static void wakeup(struct vo *vo)
{
    struct priv *p = vo->priv;
    if (p->ra_ctx && p->ra_ctx->fns->wakeup)
        p->ra_ctx->fns->wakeup(p->ra_ctx);
}

static void wait_events(struct vo *vo, int64_t until_time_ns)
{
    struct priv *p = vo->priv;
    if (p->ra_ctx && p->ra_ctx->fns->wait_events) {
        p->ra_ctx->fns->wait_events(p->ra_ctx, until_time_ns);
    } else {
        vo_wait_default(vo, until_time_ns);
    }
}

static void uninit(struct vo *vo)
{
    struct priv *p = vo->priv;

#if HAVE_ANDROID
    android_osd_overlay_destroy(p->osd_overlay);
#endif

    vo_set_motion_info(vo, NULL);
    mppl_video_uninit(p->renderer);
    hwdec_devices_set_loader(vo->hwdec_devs, NULL, NULL);
    hwdec_devices_destroy(vo->hwdec_devs);

    p->sw = NULL;
    gpu_ctx_destroy(&p->context);
    ra_ctx_destroy(&p->ra_ctx);
}

static void load_hwdec_api(void *ctx, struct hwdec_imgfmt_request *params)
{
    vo_control(ctx, VOCTRL_LOAD_HWDEC_API, params);
}

static int init_renderer(struct vo *vo, struct ra_ctx_opts options)
{
    struct priv *p = vo->priv;
    p->ra_ctx = ra_ctx_create(vo, options);
    if (!p->ra_ctx)
        return -1;
#if HAVE_ANDROID_MEDIA_NDK && HAVE_VULKAN
    if (vo->extra.android_dovi_fel &&
        strcmp(p->ra_ctx->fns->name, "androidvk") == 0 &&
        !aimagereader_vk_available(p->ra_ctx, vo->log,
            vo->opts->android_vulkan_aimagereader_backend))
        goto fail;
#endif
    p->context = gpu_ctx_create(vo->log, p->ra_ctx, vo->probing);
    if (!p->context || !gpu_ctx_create_swapchain(p->context, vo->opts->swapchain_depth))
        goto fail;
    p->log = vo->log;
    p->sw = p->context->swapchain;

#if HAVE_ANDROID
    p->osd_overlay = android_osd_overlay_create(vo);
    if (!p->osd_overlay ||
        !android_osd_overlay_set_surface(p->osd_overlay, vo->opts->android_osd_wid))
        goto fail;
#endif

    p->renderer = mppl_video_init(vo->log, vo->global, p->context);
    if (!p->renderer)
        goto fail;
    p->stats = mppl_video_stats(p->renderer);
    publish_motion_info(vo, p->renderer);
    mppl_video_set_osd_source(p->renderer, vo->osd);
    mppl_video_configure_queue(p->renderer, vo);

    vo->hwdec_devs = hwdec_devices_create();
    hwdec_devices_set_loader(vo->hwdec_devs, load_hwdec_api, vo);
    mppl_video_init_hwdecs(p->renderer, vo->hwdec_devs, false);
    return 0;

fail:
#if HAVE_ANDROID
    android_osd_overlay_destroy(p->osd_overlay);
    p->osd_overlay = NULL;
#endif
    p->sw = NULL;
    gpu_ctx_destroy(&p->context);
    ra_ctx_destroy(&p->ra_ctx);
    return -1;
}

static int preinit(struct vo *vo)
{
    struct ra_ctx_opts *ctx_opts = mp_get_config_group(vo, vo->global, &ra_ctx_conf);
    struct ra_ctx_opts options = *ctx_opts;
    options.want_alpha = mppl_video_opts_want_alpha(vo->global);
    static struct m_obj_settings android[] = {{.name = "android"}, {0}};
    bool fel = vo->extra.android_dovi_fel;
    const char *context = options.context_list ? options.context_list[0].name : NULL;
    const char *api = options.context_type_list ? options.context_type_list[0].name : NULL;
    bool explicit_gles = (context && !strcmp(context, "android")) ||
        ((!context || !strcmp(context, "auto")) && api && !strcmp(api, "opengl"));
    bool gles = vo->extra.android_dovi_gles || (fel && explicit_gles);
    bool vulkan = vo->extra.android_dovi_p5 &&
        ((context && !strcmp(context, "androidvk")) ||
         (api && !strcmp(api, "vulkan")));
    if (fel || vulkan || gles) {
        static struct m_obj_settings androidvk[] = {{.name = "androidvk"}, {0}};
        options.context_list = gles ? android : androidvk;
        options.context_type_list = NULL;
    }
    int ret = init_renderer(vo, options);
    if (ret < 0 && !gles && (fel || vulkan) &&
        !vo->extra.android_dovi_vulkan_probe)
    {
        MP_WARN(vo, "Profile %d Vulkan initialization failed, trying OpenGL ES.\n",
                fel ? 7 : 5);
        options.context_list = android;
        ret = init_renderer(vo, options);
        if (ret == 0)
            vo->extra.android_dovi_gles = true;
    }
    talloc_free(ctx_opts);
    return ret;
}

const struct vo_driver video_out_gpu_next = {
    .description = "Video output based on libplacebo",
    .name = "gpu-next",
    .caps = VO_CAP_ROTATE90 |
            VO_CAP_FILM_GRAIN |
            VO_CAP_VFLIP |
            VO_CAP_GPU_DOVI |
            0x0,
    .preinit = preinit,
    .query_format = query_format,
    .reconfig = reconfig,
    .control = control,
    .get_image = get_image,
    .get_image_ts = get_image_ts,
    .draw_frame = draw_frame,
    .flip_page = flip_page,
    .get_vsync = get_vsync,
    .wait_events = wait_events,
    .wakeup = wakeup,
    .uninit = uninit,
    .priv_size = sizeof(struct priv),
};
