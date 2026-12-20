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

#include <sys/stat.h>
#include <time.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/options.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/icc.h>
#include <libplacebo/shaders/lut.h>
#include <libplacebo/utils/libav.h>
#include <libplacebo/utils/frame_queue.h>

#include "video.h"
#include "context.h"
#include "motion.h"
#include "motion_clock.h"
#include "config.h"
#include "common/common.h"
#include "common/stats.h"
#include "misc/io_utils.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "osdep/io.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "stream/stream.h"
#include "sub/draw_bmp.h"
#include "video/fmt-conversion.h"
#include "video/mp_image.h"
#include "video/out/placebo/utils.h"
#include "video/out/gpu/context.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/gpu/utils.h"
#include "video/out/gpu/video.h"
#include "video/out/gpu/video_shaders.h"
#include "sub/osd.h"


struct osd_entry {
    pl_tex tex;
    struct pl_overlay_part *parts;
    int num_parts;
    int change_id;
};

struct overlay_state {
    struct osd_entry entries[MAX_OSD_PARTS];
    struct pl_overlay *overlays;
    int num_overlays;
};

struct scaler_params {
    struct pl_filter_config config;
};

struct user_hook {
    char *path;
    const struct pl_hook *hook;
};

struct user_lut {
    char *opt;
    char *path;
    int type;
    struct pl_custom_lut *lut;
};

struct frame_info {
    int count;
    struct pl_dispatch_info info[VO_PASS_PERF_MAX];
};

struct cache {
    struct mp_log *log;
    struct mpv_global *global;
    char *dir;
    const char *name;
    size_t size_limit;
    pl_cache cache;
};

// Mapping state of single hwdec frame.
struct hwdec_slot {
    struct ra_hwdec_mapper *mapper;
    struct timer_pool *timer;
    struct mp_pass_perf perf;
    struct mp_image *owner;   // queue entry image that owns the mapping
    bool acquired;            // between acquire and release of a render pass
    pl_tex tex[4];            // plane textures of the current mapping
    pl_tex snapshot_spares[4];
    int retained_surfaces;
};

enum motion_state {
    MOTION_DISABLED,
    MOTION_READY,
    MOTION_UNSUPPORTED,
    MOTION_SOURCE,
    MOTION_IDLE,
    MOTION_ACTIVE,
    MOTION_ERROR,
};

struct frame_params {
    struct pl_render_params params;
    bool motion;
    bool can_interpolate;
    bool time_fields;
    double pts_offset;
};

struct mppl_video {
    struct mp_log *log;
    struct mpv_global *global;
    struct stats_ctx *stats;
    struct osd_state *osd;
    struct ra_ctx *ra_ctx;
    struct ra_hwdec_ctx hwdec_ctx;
    struct hwdec_slot hwdec;
    struct hwdec_slot el_hwdec;
    pl_dispatch hwdec_dispatch;
    bool point_hwdec;
    // Owns a source waiting for an external image, before queue handoff.
    struct mp_image *pending_frame;
    struct source_frame **source_frames;
    int num_source_frames;
    uint64_t dovi_fel_rendered;
    struct timer_pool *sw_upload_timer;
    struct mp_pass_perf sw_upload_perf;

    // Allocated DR buffers
    mp_mutex dr_lock;
    pl_buf *dr_buffers;
    int num_dr_buffers;

    pl_log pllog;
    pl_gpu gpu;
    pl_renderer rr;
    pl_queue queue;
    pl_source_peak_state source_peak;
    uint64_t source_epoch;
    char *source_lut_path;
    int source_lut_type;
    float last_ref_luma;
    int source_srgb_power22;
    bool motion_views;
    uint64_t *source_ids;
    uint64_t *render_signatures;
    bool queue_fields;
    struct mp_motion *motion;
    struct mp_motion_clock motion_clock;
    int motion_fps;
    enum motion_state motion_state;
    bool motion_bypass_reported;
    uint64_t motion_captured;
    uint64_t motion_submitted;
    uint64_t motion_last_captured;
    uint64_t motion_last_submitted;
    uint64_t motion_last_generated;
    int64_t motion_epoch;
    int64_t motion_stats_time;
    bool source_capture_failed;
    struct frame_params frame_params;
    pl_fmt osd_fmt[SUBBITMAP_COUNT];
    pl_tex *sub_tex;
    int num_sub_tex;

    struct mp_rect src, dst;
    struct mp_osd_res osd_res;
    struct overlay_state osd_state;

    uint64_t last_id;
    double queue_pts[VO_MAX_REQ_FRAMES];
    double queue_pts_offset;
    uint64_t last_source_id;
    uint64_t reset_map_failed_id;
    uint64_t osd_sync;
    double last_pts;
    bool is_interpolated;
    bool want_reset;
    bool want_seek_reset;
    bool flush_cache;
    bool paused;
    bool hwdec_map_retry;
    bool hwdec_map_failed;
    int req_frames;

    pl_options pars;
    struct m_config_cache *opts_cache;
    struct m_config_cache *next_opts_cache;
    struct gl_next_opts *next_opts;
    struct cache shader_cache, icc_cache;
    struct mp_csp_equalizer_state *video_eq;
    struct scaler_params scalers[SCALER_COUNT];
    const struct pl_hook **hooks; // storage for `params.hooks`
    const struct pl_hook_par **source_parameters;
    enum pl_color_levels output_levels;

    struct pl_icc_params icc_params;
    char *icc_path;
    pl_icc_object icc_profile;
    bool use_embedded_icc;
    pl_icc_object image_icc;  // Last opened embedded profile
    uint64_t image_icc_signature;

    // Cached shaders, preserved across options updates
    struct user_hook *user_hooks;
    int num_user_hooks;

    // Performance data of last frame
    struct frame_info perf_fresh;
    struct frame_info perf_redraw;
    struct frame_info perf_motion;

    struct mp_image_params image_params;

    // Color space and reference white of the display, from mppl_video_begin_frame()
    struct pl_color_space display_csp;
    float display_ref_luma;

    // Bits per channel of the framebuffer, 0 if unknown
    int fb_depth;
};

static void update_render_options(struct mppl_video *p);
static void update_hook_opts_dynamic(struct mppl_video *p, const struct pl_hook *hook,
                                     const struct mp_image *mpi,
                                     struct pl_render_params *params);
static void update_lut(struct mppl_video *p, struct user_lut *lut);
static struct pl_color_space get_profile_csp(struct mppl_video *p, struct pl_color_space csp,
                                             const struct pl_icc_profile *profile);

struct gl_next_opts {
    struct pl_tone_map_constants tone_constants;
    bool delayed_peak;
    int sub_hdr_peak;
    int android_dovi_peak;
    int image_subs_hdr_peak;
    int border_background;
    float background_blur_radius;
    float corner_rounding;
    bool inter_preserve;
#if PL_API_VER >= 418
    int frame_interp_algo;
    int frame_interp_visualize;
    struct pl_frame_interp_params frame_interp_params;
#endif
    int motion_fps;
    struct user_lut lut;
    struct user_lut image_lut;
    struct user_lut target_lut;
    char **raw_opts;
};

const struct m_opt_choice_alternatives lut_types[] = {
    {"auto",        PL_LUT_UNKNOWN},
    {"native",      PL_LUT_NATIVE},
    {"normalized",  PL_LUT_NORMALIZED},
    {"conversion",  PL_LUT_CONVERSION},
    {0}
};

#define OPT_BASE_STRUCT struct gl_next_opts
const struct m_sub_options gl_next_conf = {
    .opts = (const struct m_option[]) {
        {"tone-mapping-knee-adaptation", OPT_FLOAT(tone_constants.knee_adaptation), M_RANGE(0, 1)},
        {"tone-mapping-knee-minimum", OPT_FLOAT(tone_constants.knee_minimum), M_RANGE(0, 0.5)},
        {"tone-mapping-knee-maximum", OPT_FLOAT(tone_constants.knee_maximum), M_RANGE(0.5, 1)},
        {"tone-mapping-knee-default", OPT_FLOAT(tone_constants.knee_default), M_RANGE(0, 1)},
        {"tone-mapping-knee-offset", OPT_FLOAT(tone_constants.knee_offset), M_RANGE(0.5, 2)},
        {"tone-mapping-slope-tuning", OPT_FLOAT(tone_constants.slope_tuning), M_RANGE(0, 10)},
        {"tone-mapping-slope-offset", OPT_FLOAT(tone_constants.slope_offset), M_RANGE(0, 1)},
        {"tone-mapping-spline-contrast", OPT_FLOAT(tone_constants.spline_contrast), M_RANGE(0, 1.5)},
        {"tone-mapping-reinhard-contrast", OPT_FLOAT(tone_constants.reinhard_contrast), M_RANGE(0, 1)},
        {"tone-mapping-linear-knee", OPT_FLOAT(tone_constants.linear_knee), M_RANGE(0, 1)},
        {"tone-mapping-exposure", OPT_FLOAT(tone_constants.exposure), M_RANGE(0, 10)},
#if HAVE_ANDROID
        {"android-dolby-vision-peak", OPT_INT(android_dovi_peak), M_RANGE(0, 10000)},
#endif
        {"sub-hdr-peak", OPT_CHOICE(sub_hdr_peak, {"auto", 0}, {"sdr", PL_COLOR_SDR_WHITE}),
            M_RANGE(10, 10000)},
        {"image-subs-hdr-peak", OPT_CHOICE(image_subs_hdr_peak, {"sdr", PL_COLOR_SDR_WHITE},
            {"video", -1}, {"video-static", -2}, {"video-dynamic", -3}),  M_RANGE(10, 10000)},
        {"allow-delayed-peak-detect", OPT_BOOL(delayed_peak)},
        {"border-background", OPT_CHOICE(border_background,
            {"none",  BACKGROUND_NONE},
            {"color", BACKGROUND_COLOR},
            {"tiles", BACKGROUND_TILES}
            ,{"blur", BACKGROUND_BLUR})},
        {"background-blur-radius", OPT_FLOAT(background_blur_radius)},
        {"corner-rounding", OPT_FLOAT(corner_rounding), M_RANGE(0, 1)},
        {"interpolation-preserve", OPT_BOOL(inter_preserve)},
#if PL_API_VER >= 418
        {"motion-algo", OPT_CHOICE(frame_interp_algo,
            {"gather",    PL_FRAME_INTERP_GATHER},
            {"visualize", PL_FRAME_INTERP_VISUALIZE})},
        {"motion-visualize", OPT_CHOICE(frame_interp_visualize,
            {"flow",      PL_MOTION_VISUALIZE_FLOW},
            {"quality",   PL_MOTION_VISUALIZE_QUALITY},
            {"occlusion", PL_MOTION_VISUALIZE_OCCLUSION})},
        {"motion-strength", OPT_FLOAT(frame_interp_params.strength),
            M_RANGE(-1, 1)},
        {"motion-trace-steps", OPT_INT(frame_interp_params.trace_steps),
            M_RANGE(0, 16)},
        {"motion-block-size-coarse",
            OPT_INT(frame_interp_params.motion.block_size_coarse), M_RANGE(2, 64)},
        {"motion-block-size-fine",
            OPT_INT(frame_interp_params.motion.block_size_fine), M_RANGE(1, 64)},
        {"motion-pyramid-levels",
            OPT_CHOICE(frame_interp_params.motion.pyramid_levels, {"auto", 0}), M_RANGE(1, 16)},
        {"motion-search-radius-coarse",
            OPT_INT(frame_interp_params.motion.search_radius_coarse), M_RANGE(0, 32)},
        {"motion-search-radius-fine",
            OPT_INT(frame_interp_params.motion.search_radius_fine), M_RANGE(0, 32)},
        {"motion-inpaint-threshold",
            OPT_FLOAT(frame_interp_params.motion.inpaint_threshold), M_RANGE(0, 1)},
        {"motion-scale",
            OPT_FLOAT(frame_interp_params.motion.scale), M_RANGE(0.5, 1)},
        {"motion-quality-radius",
            OPT_FLOAT(frame_interp_params.motion.quality_radius), M_RANGE(0, 1)},
#endif
        {"motion-interpolation", OPT_INT(motion_fps), M_RANGE(0, 240)},
        {"lut", OPT_STRING(lut.opt), .flags = M_OPT_FILE},
        {"lut-type", OPT_CHOICE_C(lut.type, lut_types)},
        {"image-lut", OPT_STRING(image_lut.opt), .flags = M_OPT_FILE},
        {"image-lut-type", OPT_CHOICE_C(image_lut.type, lut_types)},
        {"target-lut", OPT_STRING(target_lut.opt), .flags = M_OPT_FILE},
        // No `target-lut-type` because we don't support non-RGB targets
        {"libplacebo-opts", OPT_KEYVALUELIST(raw_opts)},
        {0},
    },
    .defaults = &(struct gl_next_opts) {
        .tone_constants = { PL_TONE_MAP_CONSTANTS },
        .border_background = BACKGROUND_COLOR,
        .background_blur_radius = 16.0f,
        .inter_preserve = true,
#if PL_API_VER >= 418
        .frame_interp_params = { PL_FRAME_INTERP_DEFAULTS },
#endif
        .image_subs_hdr_peak = 1000,
    },
    .size = sizeof(struct gl_next_opts),
    .change_flags = UPDATE_VIDEO,
};

static pl_buf get_dr_buf(struct mppl_video *p, const uint8_t *ptr)
{
    mp_mutex_lock(&p->dr_lock);

    for (int i = 0; i < p->num_dr_buffers; i++) {
        pl_buf buf = p->dr_buffers[i];
        if (ptr >= buf->data && ptr < buf->data + buf->params.size) {
            mp_mutex_unlock(&p->dr_lock);
            return buf;
        }
    }

    mp_mutex_unlock(&p->dr_lock);
    return NULL;
}

static void free_dr_buf(void *opaque, uint8_t *data)
{
    struct mppl_video *p = opaque;
    mp_mutex_lock(&p->dr_lock);

    for (int i = 0; i < p->num_dr_buffers; i++) {
        if (p->dr_buffers[i]->data == data) {
            pl_buf buf = p->dr_buffers[i];
            MP_TARRAY_REMOVE_AT(p->dr_buffers, p->num_dr_buffers, i);
            mp_mutex_unlock(&p->dr_lock);
            pl_buf_destroy(p->gpu, &buf);
            return;
        }
    }

    MP_ASSERT_UNREACHABLE();
}

struct mp_image *mppl_video_get_image(struct mppl_video *p, int imgfmt, int w, int h,
                                      int stride_align, int flags)
{
    pl_gpu gpu = p->gpu;
    if (!gpu->limits.max_mapped_size)
        return NULL;

    if ((flags & VO_DR_FLAG_HOST_CACHED) && !gpu->limits.host_cached)
        return NULL;

    stride_align = mp_lcm(stride_align, gpu->limits.align_tex_xfer_pitch);
    stride_align = mp_lcm(stride_align, gpu->limits.align_tex_xfer_offset);
    int size = mp_image_get_alloc_size(imgfmt, w, h, stride_align);
    if (size < 0)
        return NULL;

    pl_buf buf = pl_buf_create(gpu, &(struct pl_buf_params) {
        .memory_type = PL_BUF_MEM_HOST,
        .host_mapped = true,
        .size = size + stride_align,
    });

    if (!buf)
        return NULL;

    struct mp_image *mpi = mp_image_from_buffer(imgfmt, w, h, stride_align,
                                                buf->data, buf->params.size,
                                                p, free_dr_buf);
    if (!mpi) {
        pl_buf_destroy(gpu, &buf);
        return NULL;
    }

    mp_mutex_lock(&p->dr_lock);
    MP_TARRAY_APPEND(p, p->dr_buffers, p->num_dr_buffers, buf);
    mp_mutex_unlock(&p->dr_lock);

    return mpi;
}

static bool upload_overlay_tex(struct mppl_video *p, struct osd_entry *entry,
                               const struct sub_bitmaps *item)
{
    pl_fmt tex_fmt = p->osd_fmt[item->format];
    if (!entry->tex)
        MP_TARRAY_POP(p->sub_tex, p->num_sub_tex, &entry->tex);
    // pl_tex_recreate() invalidates the texture even when it keeps it, so
    // only call it when the size or format has to change. Textures only
    // ever grow, so a size mismatch means the texture is too small.
    pl_tex tex = entry->tex;
    if (!tex || tex->params.w < item->packed_w ||
        tex->params.h < item->packed_h || tex->params.format != tex_fmt)
    {
        entry->change_id = 0;
        bool ok = pl_tex_recreate(p->gpu, &entry->tex, &(struct pl_tex_params) {
            .format = tex_fmt,
            .w = MPMAX(item->packed_w, tex ? tex->params.w : 0),
            .h = MPMAX(item->packed_h, tex ? tex->params.h : 0),
            .host_writable = true,
            .sampleable = true,
        });
        if (!ok) {
            MP_ERR(p, "Failed recreating OSD texture!\n");
            return false;
        }
    }
    if (entry->change_id == item->change_id)
        return true;
    struct pl_tex_transfer_params upload_params = {
        .tex        = entry->tex,
        .rc         = { .x1 = item->packed_w, .y1 = item->packed_h, },
        .row_pitch  = item->packed->stride[0],
        .ptr        = item->packed->planes[0],
    };
    // Keep the image alive until it's fully read.
    if (p->gpu->limits.callbacks) {
        upload_params.callback = talloc_free;
        upload_params.priv = mp_image_new_ref(item->packed);
    }
    if (!pl_tex_upload(p->gpu, &upload_params)) {
        MP_ERR(p, "Failed uploading OSD texture!\n");
        talloc_free(upload_params.priv);
        entry->change_id = 0;
        return false;
    }
    entry->change_id = item->change_id;
    return true;
}

// Duplicate overlay parts for each eye in stereo 3D modes
static void dup_stereo_parts(struct mppl_video *p, struct osd_entry *entry, int start,
                             struct mp_osd_res res, const int div[2])
{
    int num_eye_parts = entry->num_parts - start;
    for (int x = 0; x < div[0]; x++) {
        for (int y = 0; y < div[1]; y++) {
            if (x == 0 && y == 0)
                continue;
            float off_x = res.w * x;
            float off_y = res.h * y;
            for (int i = 0; i < num_eye_parts; i++) {
                struct pl_overlay_part duped = entry->parts[start + i];
                duped.dst.x0 += off_x;
                duped.dst.x1 += off_x;
                duped.dst.y0 += off_y;
                duped.dst.y1 += off_y;
                MP_TARRAY_APPEND(p, entry->parts, entry->num_parts, duped);
            }
        }
    }
}

static struct pl_color_space bgra_overlay_color(struct mppl_video *p,
                                                const struct sub_bitmaps *item,
                                                const struct sub_bitmap *b,
                                                const struct pl_color_space *video_csp,
                                                float ref_luma)
{
    struct pl_color_space color = pl_color_space_srgb;

    if (video_csp && (item->video_color_space || b->bgra.video_color_space)) {
        // Muxed image subtitles and overlays tagged with video_colorspace
        // are in the video's colorspace
        color = *video_csp;
        if (pl_color_transfer_is_hdr(color.transfer)) {
            // Don't apply `image_subs_hdr_peak` for overlays.
            if (!b->bgra.video_color_space) {
                bool use_static = p->next_opts->image_subs_hdr_peak == -2;
                if (use_static || p->next_opts->image_subs_hdr_peak == -3) {
                    float max;
                    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                        .color      = &color,
                        .metadata   = use_static ? PL_HDR_METADATA_HDR10 : PL_HDR_METADATA_ANY,
                        .scaling    = PL_HDR_NITS,
                        .out_max    = &max,
                    ));
                    color.hdr = (struct pl_hdr_metadata) {
                        .max_luma = max,
                    };
                } else if (p->next_opts->image_subs_hdr_peak != -1) {
                    color.hdr = (struct pl_hdr_metadata) {
                        .max_luma = p->next_opts->image_subs_hdr_peak,
                    };
                }
            }
        } else if (ref_luma) {
            color.hdr.max_luma = ref_luma;
        }
    } else {
        // sRGB, unless tagged explicitly
        if (b->bgra.primaries)
            color.primaries = b->bgra.primaries;
        if (b->bgra.transfer)
            color.transfer = b->bgra.transfer;
        if (!pl_color_transfer_is_hdr(color.transfer) && ref_luma)
            color.hdr.max_luma = ref_luma;
    }

    // Explicit luminance peak overrides every other metadata
    if (b->bgra.max_luma) {
        color.hdr = (struct pl_hdr_metadata) {
            .max_luma = b->bgra.max_luma,
        };
    }

    return color;
}

static struct pl_color_space libass_overlay_color(struct mppl_video *p,
                                                  const struct sub_bitmaps *item,
                                                  const struct pl_color_space *video_csp,
                                                  float ref_luma)
{
    struct pl_color_space color = pl_color_space_srgb;

    if (video_csp && item->video_color_space && !pl_color_transfer_is_hdr(video_csp->transfer))
        color = *video_csp;
    if (video_csp && pl_color_transfer_is_hdr(video_csp->transfer) &&
        p->next_opts->sub_hdr_peak)
    {
        color.hdr = (struct pl_hdr_metadata) {
            .max_luma = p->next_opts->sub_hdr_peak,
        };
    } else if (ref_luma && !pl_color_transfer_is_hdr(color.transfer)) {
        color.hdr.max_luma = ref_luma;
    }

    return color;
}

static void add_run_overlay(struct mppl_video *p, struct overlay_state *state,
                            const struct osd_entry *entry,
                            const struct sub_bitmaps *item,
                            const struct pl_color_space *color, int start,
                            enum pl_overlay_coords coords)
{
    MP_TARRAY_GROW(p, state->overlays, state->num_overlays);
    struct pl_overlay *ol = &state->overlays[state->num_overlays++];
    *ol = (struct pl_overlay) {
        .tex = entry->tex,
        .parts = entry->parts + start,
        .num_parts = entry->num_parts - start,
        .color = *color,
        .coords = coords,
    };

    switch (item->format) {
    case SUBBITMAP_BGRA:
        ol->mode = PL_OVERLAY_NORMAL;
        ol->repr.alpha = PL_ALPHA_PREMULTIPLIED;
        break;
    case SUBBITMAP_LIBASS:
        ol->mode = PL_OVERLAY_MONOCHROME;
        ol->repr.alpha = PL_ALPHA_INDEPENDENT;
        break;
    }
}

static void update_overlays(struct mppl_video *p, struct mp_osd_res res,
                            int flags, enum pl_overlay_coords coords,
                            struct overlay_state *state, struct pl_frame *frame,
                            struct mp_image *src, const struct pl_frame *image,
                            int stereo_mode, float ref_luma)
{
    if (!p->osd) {
        frame->num_overlays = 0;
        return;
    }

    double pts = src ? src->pts : 0;
    int div[2];
    mp_get_3d_side_by_side(stereo_mode, div);
    res.w /= div[0];
    res.h /= div[1];
    struct sub_bitmap_list *subs = osd_render(p->osd, res, pts, flags, mp_draw_sub_formats);

    state->num_overlays = 0;

    // Overlays in the color space of the video need the one it is rendered
    // with, which is not always the one of its tags.
    struct pl_color_space csp;
    const struct pl_color_space *video_csp = NULL;
    if (image) {
        csp = get_profile_csp(p, image->color, &image->profile);
        video_csp = &csp;
    }

    for (int n = 0; n < subs->num_items; n++) {
        const struct sub_bitmaps *item = subs->items[n];
        if (!item->num_parts || !item->packed)
            continue;
        struct osd_entry *entry = &state->entries[item->render_index];
        if (!upload_overlay_tex(p, entry, item))
            break;

        MP_TARRAY_GROW(p, entry->parts, item->num_parts * div[0] * div[1]);
        entry->num_parts = 0;
        struct pl_color_space color = {0};
        int start = -1;
        for (int i = 0; i < item->num_parts; i++) {
            const struct sub_bitmap *b = &item->parts[i];
            if (b->dw == 0 || b->dh == 0)
                continue;
            struct pl_color_space part_color = item->format == SUBBITMAP_BGRA
                                    ? bgra_overlay_color(p, item, b, video_csp, ref_luma)
                                    : libass_overlay_color(p, item, video_csp, ref_luma);
            // Emit pl_overlay per each distinct colorspace run
            if (start >= 0 && !pl_color_space_equal(&color, &part_color)) {
                dup_stereo_parts(p, entry, start, res, div);
                add_run_overlay(p, state, entry, item, &color, start, coords);
                start = -1;
            }
            if (start < 0) {
                start = entry->num_parts;
                color = part_color;
            }
            struct pl_overlay_part part = {
                .src = { b->src_x, b->src_y, b->src_x + b->w, b->src_y + b->h },
                .dst = { b->x, b->y, b->x + b->dw, b->y + b->dh },
            };
            if (item->format == SUBBITMAP_LIBASS) {
                uint32_t c = b->libass.color;
                part.color[0] = (c >> 24) / 255.0f;
                part.color[1] = ((c >> 16) & 0xFF) / 255.0f;
                part.color[2] = ((c >> 8) & 0xFF) / 255.0f;
                part.color[3] = (255 - (c & 0xFF)) / 255.0f;
            }
            MP_TARRAY_APPEND(p, entry->parts, entry->num_parts, part);
        }
        if (start >= 0) {
            dup_stereo_parts(p, entry, start, res, div);
            add_run_overlay(p, state, entry, item, &color, start, coords);
        }
    }

    frame->overlays = state->overlays;
    frame->num_overlays = state->num_overlays;

    talloc_free(subs);
}

struct hwdec_snapshot {
    struct mp_image_params params;
    struct pl_frame frame;
    struct ra_hwdec_surface *surface;
    bool mapped_coordinates;
    bool ready;
};

// VO-thread references: the source cache and queue/pending entries own these
// independently. A queue reset must not consume the same decoder output again.
struct source_frame {
    int references;
    uint64_t id;
    struct mp_image *image;
    struct hwdec_snapshot snapshot, el_snapshot;
    // A failed copy may already have consumed the decoder output.
    bool failed;
};

struct frame_priv {
    double queue_pts;
    struct mppl_video *p;
    struct overlay_state subs;
    uint64_t osd_sync;
    struct ra_hwdec *hwdec;
    bool mapped_coordinates;
    struct mp_image_params mapped_params;
    // Optional Dolby Vision FEL.
    struct ra_hwdec *el_hwdec;
    pl_tex el_tex[4];
    struct pl_frame el_frame;
    pl_tex native_tex[4];
    struct pl_frame native_frame, view_frame;
    bool native_ready;
    enum pl_source_peak_status peak_status;
    struct source_frame *source;
    bool reset_preload;
    bool motion_capture;
    pl_tex motion_texture;
    uint64_t motion_id;
    struct mp_motion_frame motion_frame;
};

static int plane_data_from_imgfmt(struct pl_plane_data out_data[4],
                                  struct pl_bit_encoding *out_bits,
                                  enum mp_imgfmt imgfmt, bool use_uint)
{
    struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(imgfmt);
    if (!desc.num_planes || !(desc.flags & MP_IMGFLAG_HAS_COMPS))
        return 0;

    if (desc.flags & MP_IMGFLAG_HWACCEL)
        return 0; // HW-accelerated frames need to be mapped differently

    if (!(desc.flags & MP_IMGFLAG_NE))
        return 0; // GPU endianness follows the host's

    if (desc.flags & MP_IMGFLAG_PAL)
        return 0; // Palette formats (currently) not supported in libplacebo

    if ((desc.flags & MP_IMGFLAG_TYPE_FLOAT) && (desc.flags & MP_IMGFLAG_YUV))
        return 0; // Floating-point YUV (currently) unsupported

    bool has_bits = false;
    bool any_padded = false;

    for (int p = 0; p < desc.num_planes; p++) {
        struct pl_plane_data *data = &out_data[p];
        struct mp_imgfmt_comp_desc sorted[MP_NUM_COMPONENTS];
        int num_comps = 0;
        if (desc.bpp[p] % 8)
            return 0; // Pixel size is not byte-aligned

        for (int c = 0; c < mp_imgfmt_desc_get_num_comps(&desc); c++) {
            if (desc.comps[c].plane != p)
                continue;

            data->component_map[num_comps] = c;
            sorted[num_comps] = desc.comps[c];
            num_comps++;

            // Sort components by offset order, while keeping track of the
            // semantic mapping in `data->component_map`
            for (int i = num_comps - 1; i > 0; i--) {
                if (sorted[i].offset >= sorted[i - 1].offset)
                    break;
                MPSWAP(struct mp_imgfmt_comp_desc, sorted[i], sorted[i - 1]);
                MPSWAP(int, data->component_map[i], data->component_map[i - 1]);
            }
        }

        uint64_t total_bits = 0;

        // Fill in the pl_plane_data fields for each component
        memset(data->component_size, 0, sizeof(data->component_size));
        for (int c = 0; c < num_comps; c++) {
            data->component_size[c] = sorted[c].size;
            data->component_pad[c] = sorted[c].offset - total_bits;
            total_bits += data->component_pad[c] + data->component_size[c];
            any_padded |= sorted[c].pad;

            // Ignore bit encoding of alpha channel
            if (!out_bits || data->component_map[c] == PL_CHANNEL_A)
                continue;

            struct pl_bit_encoding bits = {
                .sample_depth = data->component_size[c],
                .color_depth = sorted[c].size - abs(sorted[c].pad),
                .bit_shift = MPMAX(sorted[c].pad, 0),
            };

            if (!has_bits) {
                *out_bits = bits;
                has_bits = true;
            } else {
                if (!pl_bit_encoding_equal(out_bits, &bits)) {
                    // Bit encoding differs between components/planes,
                    // cannot handle this
                    *out_bits = (struct pl_bit_encoding) {0};
                    out_bits = NULL;
                }
            }
        }

        data->pixel_stride = desc.bpp[p] / 8;
        data->type = (desc.flags & MP_IMGFLAG_TYPE_FLOAT)
                            ? PL_FMT_FLOAT
                            : (use_uint ? PL_FMT_UINT : PL_FMT_UNORM);
    }

    if (any_padded && !out_bits)
        return 0; // can't handle padded components without `pl_bit_encoding`

    return desc.num_planes;
}

static void slot_unmap(struct mppl_video *p, struct hwdec_slot *s)
{
    mp_assert(!s->acquired);
    if (!s->mapper)
        return;
    for (int n = 0; n < MP_ARRAY_SIZE(s->tex); n++)
        gpu_ctx_unwrap_ra_tex(p->gpu, s->mapper->ra, &s->tex[n]);
    ra_hwdec_mapper_unmap(s->mapper);
    s->owner = NULL;
}

static bool slot_reconfig(struct mppl_video *p, struct hwdec_slot *s,
                          struct ra_hwdec *hwdec,
                          const struct mp_image_params *par)
{
    if (s->mapper) {
        // Pixel aspect ratio changes display geometry, not the mapped surface.
        // Keep its owner: a MediaCodec output cannot be released a second time.
        struct mp_image_params src_params = *par;
        src_params.p_w = s->mapper->src_params.p_w;
        src_params.p_h = s->mapper->src_params.p_h;
        if (s->mapper->owner == hwdec &&
            mp_image_params_static_equal(&src_params, &s->mapper->src_params))
        {
            s->mapper->src_params.p_w = s->mapper->dst_params.p_w = par->p_w;
            s->mapper->src_params.p_h = s->mapper->dst_params.p_h = par->p_h;
            s->mapper->src_params.repr.dovi = par->repr.dovi;
            s->mapper->dst_params.repr.dovi = par->repr.dovi;
            s->mapper->src_params.color.hdr = par->color.hdr;
            s->mapper->dst_params.color.hdr = par->color.hdr;
            return true;
        }
        slot_unmap(p, s);
        ra_hwdec_mapper_free(&s->mapper);
        timer_pool_destroy(s->timer);
        s->timer = NULL;
    }

    s->mapper = ra_hwdec_mapper_create(hwdec, par);
    if (!s->mapper) {
        MP_ERR(p, "Initializing texture for hardware decoding failed.\n");
        return false;
    }
    s->timer = timer_pool_create(p->ra_ctx->ra);

    return true;
}

// The queue dropped this entry. Release the mapping if the entry owns it.
static void slot_release_owner(struct mppl_video *p, struct hwdec_slot *s,
                               struct mp_image *owner)
{
    if (s->owner == owner)
        slot_unmap(p, s);
}

static void clear_snapshot_spares(struct mppl_video *p, struct hwdec_slot *s)
{
    for (int n = 0; n < MP_ARRAY_SIZE(s->snapshot_spares); n++)
        pl_tex_destroy(p->gpu, &s->snapshot_spares[n]);
}

static void slot_uninit(struct mppl_video *p, struct hwdec_slot *s)
{
    clear_snapshot_spares(p, s);
    slot_unmap(p, s);
    ra_hwdec_mapper_free(&s->mapper);
    timer_pool_destroy(s->timer);
    s->timer = NULL;
}

static bool hwdec_driver_uses_deferred_dst_params(
    struct mppl_video *p, const struct ra_hwdec_mapper_driver *driver)
{
    return driver && driver->needs_dst_params_probe &&
           driver->needs_dst_params_probe(p->ra_ctx->ra);
}

static bool hwdec_mapper_uses_deferred_dst_params(
    struct mppl_video *p, const struct ra_hwdec_mapper *mapper)
{
    return mapper &&
           hwdec_driver_uses_deferred_dst_params(p, mapper->driver);
}

static bool deferred_hwdec_path_active(struct mppl_video *p)
{
    return hwdec_mapper_uses_deferred_dst_params(p, p->hwdec.mapper) ||
           hwdec_mapper_uses_deferred_dst_params(p, p->el_hwdec.mapper);
}

static void note_hwdec_map_error(struct mppl_video *p, int result,
                                 const char *operation)
{
    bool retry = result == RA_HWDEC_MAP_RETRY;
    p->hwdec_map_retry |= retry;
    p->hwdec_map_failed |= !retry;
    MP_MSG(p, retry ? MSGL_V : MSGL_ERR, "%s %s.\n", operation,
           retry ? "is not ready" : "failed");
}

// Map an external frame before libplacebo starts using the queue entry. The
// official slot remains the owner of the mapping, so acquire() can reuse it.
static int slot_preload(struct mppl_video *p, struct hwdec_slot *s,
                        struct ra_hwdec *hwdec, struct mp_image *owner,
                        struct mp_image *mpi, bool measure)
{
    if (!slot_reconfig(p, s, hwdec, &mpi->params))
        return -1;
    if (s->owner == owner)
        return 1;
    if (s->acquired) {
        MP_ERR(p, "Hardware frame of this role is still in use.\n");
        return -1;
    }

    slot_unmap(p, s);
    if (measure) {
        stats_time_start(p->stats, "hwdec-map");
        timer_pool_start(s->timer);
    }
    int ret = ra_hwdec_mapper_map(s->mapper, mpi);
    if (measure) {
        timer_pool_stop(s->timer);
        stats_time_end(p->stats, "hwdec-map");
    }
    if (ret < 0)
        return ret;

    if (measure)
        s->perf = timer_pool_measure(s->timer);
    s->owner = owner;
    return 1;
}

// Fill `frame->num_planes` and per-plane component_mapping from an
// hwdec-mapped imgfmt description.
static void setup_hwdec_plane_mapping(struct pl_frame *frame,
                                      const struct mp_imgfmt_desc *desc,
                                      const struct ra_hwdec_mapper *mapper)
{
    if (mapper->dst_num_components) {
        struct pl_plane *plane = &frame->planes[0];
        frame->num_planes = 1;
        plane->components = mapper->dst_num_components;
        memcpy(plane->component_mapping, mapper->dst_component_mapping,
               sizeof(plane->component_mapping));
        return;
    }

    frame->num_planes = desc->num_planes;
    for (int n = 0; n < frame->num_planes; n++) {
        struct pl_plane *plane = &frame->planes[n];
        int *map = plane->component_mapping;
        for (int c = 0; c < mp_imgfmt_desc_get_num_comps(desc); c++) {
            if (desc->comps[c].plane != n)
                continue;
            // Sort by component offset
            uint8_t offset = desc->comps[c].offset;
            int index = plane->components++;
            while (index > 0 && desc->comps[map[index - 1]].offset > offset) {
                map[index] = map[index - 1];
                index--;
            }
            map[index] = c;
        }
    }
}

static bool slot_acquire(struct mppl_video *p, struct hwdec_slot *s,
                         struct mp_image *owner, struct mp_image *mpi,
                         struct pl_frame *frame)
{
    if (s->owner != owner) {
        // With one frame per role acquired at a time the previous owner is
        // not in use and can be evicted. Interlaced sources would break this
        // (prev and next are acquired alongside the image), see hwdec_slot.
        if (s->acquired) {
            MP_ERR(p, "Hardware frame of this role is still in use.\n");
            return false;
        }
        slot_unmap(p, s);

        stats_time_start(p->stats, "hwdec-map");
        timer_pool_start(s->timer);
        int ret = ra_hwdec_mapper_map(s->mapper, mpi);
        timer_pool_stop(s->timer);
        stats_time_end(p->stats, "hwdec-map");
        if (ret < 0) {
            note_hwdec_map_error(p, ret,
                                 "Mapping hardware decoded surface");
            return false;
        }
        s->perf = timer_pool_measure(s->timer);
        s->owner = owner;
    }

    if (ra_hwdec_mapper_begin_access(s->mapper) < 0) {
        note_hwdec_map_error(p, -1,
                             "Accessing hardware decoded surface");
        return false;
    }
    // Set before handing out textures so that the release libplacebo issues
    // after a failed acquire ends the access again.
    s->acquired = true;

    for (int n = 0; n < frame->num_planes; n++) {
        if (!s->tex[n])
            s->tex[n] = gpu_ctx_wrap_ra_tex(p->gpu, s->mapper->ra, s->mapper->tex[n]);
        if (!s->tex[n]) {
            MP_ERR(p, "Failed mapping hwdec frame? Open a bug!\n");
            p->hwdec_map_failed = true;
            return false;
        }
        frame->planes[n].texture = s->tex[n];
    }

    return true;
}

static void slot_release(struct hwdec_slot *s)
{
    if (!s->acquired)
        return;
    ra_hwdec_mapper_end_access(s->mapper);
    s->acquired = false;
}

static void destroy_hwdec_snapshot(pl_gpu gpu, struct hwdec_snapshot *snapshot)
{
    for (int n = 0; n < MP_ARRAY_SIZE(snapshot->frame.planes); n++)
        pl_tex_destroy(gpu, &snapshot->frame.planes[n].texture);
    *snapshot = (struct hwdec_snapshot) {0};
}

static void retire_hwdec_snapshot(struct mppl_video *p, struct hwdec_slot *s,
                                  struct hwdec_snapshot *snapshot)
{
    if (snapshot->surface) {
        mp_assert(s->retained_surfaces > 0);
        s->retained_surfaces--;
        snapshot->surface->release(snapshot->surface);
        return;
    }
    if (p->point_hwdec) {
        for (int n = 0; n < snapshot->frame.num_planes; n++) {
            // The source is unreferenced by the queue and the source cache.
            // The next copy records its overwrite on the same GPU.
            if (!s->snapshot_spares[n]) {
                s->snapshot_spares[n] = snapshot->frame.planes[n].texture;
                snapshot->frame.planes[n].texture = NULL;
            }
        }
    }
    destroy_hwdec_snapshot(p->gpu, snapshot);
}

static void unref_source_frame(struct mppl_video *p, struct source_frame *source)
{
    if (!source)
        return;
    mp_assert(source->references > 0);
    if (--source->references)
        return;
    retire_hwdec_snapshot(p, &p->hwdec, &source->snapshot);
    retire_hwdec_snapshot(p, &p->el_hwdec, &source->el_snapshot);
    talloc_free(source->image);
    talloc_free(source);
}

static struct source_frame *get_source_frame(struct mppl_video *p,
                                             struct mp_image *image, uint64_t id)
{
    mp_assert(id);
    for (int i = 0; i < p->num_source_frames; i++) {
        struct source_frame *source = p->source_frames[i];
        if (source->id == id) {
            source->references++;
            return source;
        }
    }

    struct source_frame *source = talloc_zero(p, struct source_frame);
    source->image = mp_image_new_ref(image);
    if (!source->image) {
        talloc_free(source);
        return NULL;
    }
    source->image->priv = NULL;
    source->id = id;
    source->references = 2; // cache and the requesting queue/pending entry
    MP_TARRAY_APPEND(p, p->source_frames, p->num_source_frames, source);
    return source;
}

static bool hwdec_driver_needs_snapshot(
    struct mppl_video *p, const struct ra_hwdec_mapper_driver *driver)
{
    return driver && (driver->consumes_source ||
                      hwdec_driver_uses_deferred_dst_params(p, driver));
}

static bool source_needs_snapshot(struct mppl_video *p, struct mp_image *image)
{
    struct mp_image *layers[] = {image, image->enhancement_layer};
    for (int i = 0; i < MP_ARRAY_SIZE(layers); i++) {
        if (!layers[i])
            continue;
        struct ra_hwdec *hwdec = ra_hwdec_get_for_image(&p->hwdec_ctx, layers[i]);
        const struct ra_hwdec_mapper_driver *driver =
            hwdec ? hwdec->driver->mapper : NULL;
        if (hwdec_driver_needs_snapshot(p, driver))
            return true;
    }
    return false;
}

static bool source_consumes_decoder_output(struct mppl_video *p,
                                           struct mp_image *image)
{
    if (!image)
        return false;
    struct mp_image *layers[] = {image, image->enhancement_layer};
    for (int i = 0; i < MP_ARRAY_SIZE(layers); i++) {
        if (!layers[i])
            continue;
        struct ra_hwdec *hwdec = ra_hwdec_get_for_image(&p->hwdec_ctx, layers[i]);
        if (hwdec && hwdec->driver->mapper &&
            hwdec->driver->mapper->consumes_source)
            return true;
    }
    return false;
}

static void prune_source_frames(struct mppl_video *p, const struct vo_frame *frame)
{
    if (!frame->num_frames)
        return;
    for (int i = 0; i < p->num_source_frames; ) {
        struct source_frame *source = p->source_frames[i];
        // A temporarily smaller lookahead can still contain consumed future
        // frames on the next draw. Retire only sources before the current ID.
        if (source->id < frame->frame_id) {
            MP_TARRAY_REMOVE_AT(p->source_frames, p->num_source_frames, i);
            unref_source_frame(p, source);
        } else {
            i++;
        }
    }
}

static void clear_source_frames(struct mppl_video *p)
{
    for (int i = 0; i < p->num_source_frames; i++)
        unref_source_frame(p, p->source_frames[i]);
    p->num_source_frames = 0;
}

static bool can_blit_hwdec_plane(pl_tex tex)
{
    // External samplers can transform their storage during sampling.
    return tex->params.blit_src && !tex->parent &&
           !tex->params.format->num_planes &&
           tex->sampler_type == PL_SAMPLER_NORMAL && !tex->sampler_signature &&
           tex->params.format->type == PL_FMT_UNORM;
}

static pl_fmt find_unorm_snapshot_format(pl_gpu gpu, int components)
{
    // Preserve the fractional chroma produced by YCbCr reconstruction.
    const enum pl_fmt_caps caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE |
                                  PL_FMT_CAP_LINEAR;
    for (int n = components; n <= 4; n++) {
        pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, n, 16, 0, caps);
        if (fmt)
            return fmt;
    }
    return NULL;
}

// Preserve sampled plane values, not decoded RGB or display color. In
// particular, UINT sampling must use libplacebo's storage-depth normalization.
static bool copy_hwdec_plane(pl_gpu gpu, pl_dispatch dispatch, pl_tex src,
                             int components, bool raw_unorm, pl_tex *out)
{
    if (!src || components < 1 || components > 4 ||
        components > src->params.format->num_components)
        return false;

    pl_fmt source_fmt = src->params.format;
    if (can_blit_hwdec_plane(src)) {
        if (!pl_tex_recreate(gpu, out, pl_tex_params(
                .w = src->params.w,
                .h = src->params.h,
                .format = source_fmt,
                .sampleable = true,
                .blit_dst = true,
                .debug_tag = "hwdec snapshot",
            )))
            return false;

        pl_tex_blit(gpu, pl_tex_blit_params(.src = src, .dst = *out));
        return true;
    }

    if (source_fmt->type == PL_FMT_UINT) {
        int depth = source_fmt->component_depth[0];
        // FP32 cannot preserve all integer values above 24 significant bits.
        if (depth < 1 || depth > 24)
            return false;
        for (int n = 1; n < components; n++) {
            if (source_fmt->component_depth[n] != depth)
                return false;
        }
    } else if (!pl_fmt_is_float(source_fmt)) {
        return false;
    }

    enum pl_fmt_caps caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE;
    pl_fmt fmt = raw_unorm && source_fmt->type == PL_FMT_UNORM
               ? find_unorm_snapshot_format(gpu, components) : NULL;
    for (int n = components; !fmt && n <= 4; n++) {
        fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, n, 32, 0, caps);
    }
    if (!fmt)
        return false;

    if (!pl_tex_recreate(gpu, out, pl_tex_params(
            .w = src->params.w,
            .h = src->params.h,
            .format = fmt,
            .sampleable = true,
            .renderable = true,
        )))
        return false;

    pl_shader shader = pl_dispatch_begin(dispatch);
    if (!pl_shader_sample_direct(shader, pl_sample_src(
            .tex = src,
            .components = components,
            .new_w = src->params.w,
            .new_h = src->params.h,
        )))
    {
        pl_dispatch_abort(dispatch, &shader);
        return false;
    }
    return pl_dispatch_finish(dispatch, pl_dispatch_params(
        .shader = &shader,
        .target = *out,
    ));
}

static void describe_hwdec_frame(const struct ra_hwdec_mapper *mapper,
                                  struct pl_frame *frame)
{
    struct mp_image_params par = mapper->dst_params;
    struct pl_color_repr mapped_repr = par.repr;
    mp_image_params_guess_csp(&par);
    *frame = (struct pl_frame) {
        .color = par.color,
        .repr = mapper->dst_params_preserve_repr ? mapped_repr : par.repr,
    };
    struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(par.imgfmt);
    setup_hwdec_plane_mapping(frame, &desc, mapper);
    pl_frame_set_chroma_location(frame, par.chroma_location);
}

static bool copy_fel_snapshot_planes(struct mppl_video *p,
                                     struct hwdec_slot *slot,
                                     const struct pl_frame *source,
                                     struct pl_frame *out)
{
    const struct pl_plane *plane = &source->planes[0];
    pl_tex src = plane->texture;
    if (source->num_planes != 1 || plane->components != 3 || !src ||
        src->params.format->num_components < 3 ||
        src->params.format->type != PL_FMT_UNORM || can_blit_hwdec_plane(src))
        return false;

    // Only split a padded UNORM16 target. Keep the existing path when it
    // already fits in six bytes per texel or requires a higher precision.
    pl_fmt packed_fmt = find_unorm_snapshot_format(p->gpu, plane->components);
    if (!packed_fmt || packed_fmt->internal_size <= 6)
        return false;

    const enum pl_fmt_caps caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE |
                                  PL_FMT_CAP_LINEAR;
    pl_fmt formats[] = {
        pl_find_fmt(p->gpu, PL_FMT_UNORM, 1, 16, 0, caps),
        pl_find_fmt(p->gpu, PL_FMT_UNORM, 2, 16, 0, caps),
    };
    if (!formats[0] || formats[0]->internal_size != 2 ||
        !formats[1] || formats[1]->internal_size != 4)
        return false;

    const char *names[] = { "snapshot_r", "snapshot_gb" };
    struct pl_shader_desc outputs[MP_ARRAY_SIZE(formats)];
    int w = src->params.w, h = src->params.h;
    for (int n = 0; n < MP_ARRAY_SIZE(formats); n++) {
        pl_tex *tex = &slot->snapshot_spares[n];
        if (!pl_tex_recreate(p->gpu, tex, pl_tex_params(
                .w = w, .h = h, .format = formats[n], .sampleable = true,
                .storable = true, .debug_tag = "split FEL snapshot",
            )))
            return false;
        outputs[n] = (struct pl_shader_desc) {
            .desc = {
                .name = names[n],
                .type = PL_DESC_STORAGE_IMG,
                .access = PL_DESC_ACCESS_WRITEONLY,
            },
            .binding.object = *tex,
        };
    }

    pl_shader shader = pl_dispatch_begin(p->hwdec_dispatch);
    if (!pl_shader_sample_direct(shader, pl_sample_src(
            .tex = src, .components = 3, .new_w = w, .new_h = h,
        )) ||
        !pl_shader_custom(shader, &(struct pl_custom_shader) {
            .description = "Split FEL snapshot",
            .body = "ivec2 pos = ivec2(gl_GlobalInvocationID.xy);\n"
                    "if (all(lessThan(pos, imageSize(snapshot_r)))) {\n"
                    "    imageStore(snapshot_r, pos, vec4(color.r, 0, 0, 1));\n"
                    "    imageStore(snapshot_gb, pos, vec4(color.gb, 0, 1));\n"
                    "}\n",
            .input = PL_SHADER_SIG_COLOR,
            .output = PL_SHADER_SIG_COLOR,
            .descriptors = outputs,
            .num_descriptors = MP_ARRAY_SIZE(outputs),
            .compute = true,
            .compute_group_size = {16, 16},
        }))
    {
        pl_dispatch_abort(p->hwdec_dispatch, &shader);
        return false;
    }
    if (!pl_dispatch_compute(p->hwdec_dispatch, pl_dispatch_compute_params(
            .shader = &shader, .width = w, .height = h,
        )))
        return false;

    // Transfer both textures only after the dispatch has been recorded.
    out->num_planes = MP_ARRAY_SIZE(outputs);
    for (int n = 0; n < out->num_planes; n++) {
        out->planes[n] = *plane;
        out->planes[n].texture = slot->snapshot_spares[n];
        slot->snapshot_spares[n] = NULL;
    }
    out->planes[0].components = 1;
    out->planes[0].component_mapping[1] = -1;
    out->planes[0].component_mapping[2] = -1;
    out->planes[1].components = 2;
    out->planes[1].component_mapping[0] = plane->component_mapping[1];
    out->planes[1].component_mapping[1] = plane->component_mapping[2];
    out->planes[1].component_mapping[2] = -1;
    return true;
}

static int snapshot_hwdec_frame(struct mppl_video *p, struct hwdec_slot *slot,
                                 struct ra_hwdec *hwdec, struct mp_image *owner,
                                 struct mp_image *mpi, bool measure,
                                 struct hwdec_snapshot *out)
{
    if (out->ready)
        return 1;

    int ret = slot_preload(p, slot, hwdec, owner, mpi, measure);
    if (ret < 0)
        return ret;

    struct hwdec_snapshot snapshot = {
        .params = slot->mapper->dst_params,
        .mapped_coordinates = slot->mapper->dst_params_map_coordinates,
    };
    struct pl_frame source;
    describe_hwdec_frame(slot->mapper, &source);
    snapshot.frame = source;
    bool ok = source.num_planes > 0 &&
              source.num_planes <= MP_ARRAY_SIZE(source.planes) &&
              slot_acquire(p, slot, owner, mpi, &source);
    // Point sampling only needs the current and previously displayed sources.
    // Keep a mapper slot free for retries and transitions to multi-frame use.
    struct ra_hwdec_surface *surface = slot->mapper->surface;
    if (ok && surface && !surface->retained && p->point_hwdec &&
        slot->retained_surfaces < RA_HWDEC_MAX_RETAINED_SURFACES &&
        hwdec->role == HWDEC_ROLE_DEFAULT && slot == &p->hwdec &&
        !mpi->enhancement_layer)
    {
        surface->retained = true;
        slot->retained_surfaces++;
        snapshot.surface = surface;
        snapshot.frame = source;
        snapshot.ready = true;
        slot_release(slot);
        slot_release_owner(p, slot, owner);
        *out = snapshot;
        return 1;
    }
    if (ok && !p->hwdec_dispatch)
        p->hwdec_dispatch = pl_dispatch_create(p->pllog, p->gpu);
    ok = ok && p->hwdec_dispatch;
    if (ok)
        pl_dispatch_reset_frame(p->hwdec_dispatch);
    bool fel_p010 = hwdec->role != HWDEC_ROLE_DEFAULT &&
                    slot->mapper->dst_params_preserve_repr &&
                    source.repr.bits.sample_depth == 10 &&
                    source.repr.bits.color_depth == 10;
    // Only an identity sampler guarantees normalized code values. Driver
    // RGB conversion can produce out-of-range values that must stay float.
    bool raw_unorm = fel_p010 ||
        (surface && hwdec->role == HWDEC_ROLE_DEFAULT &&
         slot->mapper->dst_params_preserve_repr &&
         source.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION &&
         (source.repr.bits.sample_depth == 8 ||
          source.repr.bits.sample_depth == 10));
    bool split = ok && fel_p010 &&
                 copy_fel_snapshot_planes(p, slot, &source, &snapshot.frame);
    for (int n = 0; !split && ok && n < source.num_planes; n++) {
        snapshot.frame.planes[n].texture = slot->snapshot_spares[n];
        slot->snapshot_spares[n] = NULL;
        ok = copy_hwdec_plane(p->gpu, p->hwdec_dispatch,
                              source.planes[n].texture,
                              source.planes[n].components,
                              raw_unorm,
                              &snapshot.frame.planes[n].texture);
    }
    // The same GPU records the source reads, so the mapper's eventual release
    // fence covers them. No CPU wait or direct native-image release is needed.
    slot_release(slot);
    slot_release_owner(p, slot, owner);
    if (!ok) {
        destroy_hwdec_snapshot(p->gpu, &snapshot);
        p->hwdec_map_failed = true;
        return -1;
    }
    if (fel_p010 && !p->dovi_fel_rendered) {
        const char *layer = hwdec->role == HWDEC_ROLE_DOVI_EL ? "EL" : "BL";
        if (split) {
            MP_VERBOSE(p, "Profile 7 FEL %s snapshot: R16 + RG16\n", layer);
        } else {
            pl_fmt fmt = snapshot.frame.planes[0].texture->params.format;
            MP_VERBOSE(p, "Profile 7 FEL %s snapshot: %s (%zu bytes/texel)\n",
                       layer, fmt->name, fmt->internal_size);
        }
    }
    snapshot.ready = true;
    *out = snapshot;
    return 1;
}

static bool hwdec_acquire(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    if (!slot_reconfig(p, &p->hwdec, fp->hwdec, &mpi->params)) {
        p->hwdec_map_failed = true;
        return false;
    }
    return slot_acquire(p, &p->hwdec, mpi, mpi, frame);
}

static void hwdec_release(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    slot_release(&p->hwdec);
}

static bool hwdec_acquire_el(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *bl_mpi = frame->user_data;
    struct mp_image *el_mpi = bl_mpi->enhancement_layer;
    struct frame_priv *fp = bl_mpi->priv;
    struct mppl_video *p = fp->p;
    // The EL image belongs to the BL queue entry, which therefore owns the slot.
    if (!slot_reconfig(p, &p->el_hwdec, fp->el_hwdec, &el_mpi->params)) {
        p->hwdec_map_failed = true;
        return false;
    }
    return slot_acquire(p, &p->el_hwdec, bl_mpi, el_mpi, frame);
}

static void hwdec_release_el(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *bl_mpi = frame->user_data;
    struct frame_priv *fp = bl_mpi->priv;
    struct mppl_video *p = fp->p;
    slot_release(&p->el_hwdec);
}

static void source_crop(struct mp_image *mpi, struct pl_frame *frame)
{
    const struct frame_priv *fp = mpi->priv;
    const struct mp_image_params *par = fp->mapped_coordinates
        ? &fp->mapped_params : &mpi->params;
    struct mp_rect crop = mp_image_crop_valid(par) ? par->crop
        : (struct mp_rect) {0, 0, par->w, par->h};
    frame->crop = (struct pl_rect2df) {
        (float) crop.x0, (float) crop.y0, (float) crop.x1, (float) crop.y1,
    };
    if (mpi->fields & MP_IMGFIELD_INTERLACED) {
        frame->field = frame->first_field = mpi->fields & MP_IMGFIELD_TOP_FIRST
            ? PL_FIELD_TOP : PL_FIELD_BOTTOM;
    }
}

static bool source_peak_acquire(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    if (!fp->native_frame.acquire(gpu, frame))
        return false;
    source_crop(mpi, frame);
    return true;
}

static bool view_acquire(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    if (fp->view_frame.acquire && !fp->view_frame.acquire(gpu, frame))
        return false;
    for (int i = 0; i < p->pars->params.num_hooks; i++)
        update_hook_opts_dynamic(p, p->hooks[i], mpi, NULL);
    return true;
}

static void view_release(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    if (fp->view_frame.release)
        fp->view_frame.release(gpu, frame);
}

static bool format_supported(struct mppl_video *p, int format, bool use_uint)
{
    struct pl_bit_encoding bits;
    struct pl_plane_data data[4] = {0};
    int planes = plane_data_from_imgfmt(data, &bits, format, use_uint);
    if (!planes)
        return false;

    for (int i = 0; i < planes; i++) {
        if (!pl_plane_find_fmt(p->gpu, NULL, &data[i]))
            return false;
    }

    return true;
}

// Effective reference white luminance in nits to assume for SDR content.
static float get_ref_luma(struct mppl_video *p)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (opts->hdr_reference_white)
        return opts->hdr_reference_white;

    // auto: follow the system reference white, if available
    return p->display_ref_luma;
}

// The sRGB EOTF is a pure gamma 2.2 function. See reference display in
// IEC 61966-2-1-1999.
static enum pl_color_transfer get_srgb_input_trc(struct mppl_video *p, pl_icc_object icc)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // The display profile delinearizes with its own curve, match it.
    if (opts->treat_srgb_as_power22 & 4 && icc && icc->csp.transfer == PL_COLOR_TRC_SRGB)
        return PL_COLOR_TRC_SRGB;

    return opts->treat_srgb_as_power22 & 1 ? PL_COLOR_TRC_GAMMA22 : PL_COLOR_TRC_SRGB;
}

static bool use_ref_luma(const struct pl_color_space *csp, const struct pl_color_space *target_csp)
{
    if (!pl_color_transfer_is_hdr(csp->transfer))
        return true;
    if (csp->transfer == PL_COLOR_TRC_SCRGB && target_csp && !pl_color_transfer_is_hdr(target_csp->transfer))
        return true;
    return false;
}

static bool upload_planes_sw(struct mppl_video *p, pl_gpu gpu, struct mp_image *mpi,
                             struct pl_frame *frame, pl_tex tex[4])
{
    struct pl_plane_data data[4] = {0};

    // At this point, we know that the format is supported, query_format()
    // makes sure of that. Just check if we should use UINT as a fallback.
    bool use_uint = !format_supported(p, mpi->imgfmt, false);
    int planes = plane_data_from_imgfmt(data, &frame->repr.bits, mpi->imgfmt,
                                        use_uint);
    if (!planes)
        return false;

    frame->num_planes = planes;
    for (int n = 0; n < planes; n++) {
        struct pl_plane *plane = &frame->planes[n];
        data[n].width = mp_image_plane_w(mpi, n);
        data[n].height = mp_image_plane_h(mpi, n);
        if (mpi->stride[n] < 0) {
            data[n].pixels = mpi->planes[n] + (data[n].height - 1) * mpi->stride[n];
            data[n].row_stride = -mpi->stride[n];
            plane->flipped = true;
        } else {
            data[n].pixels = mpi->planes[n];
            data[n].row_stride = mpi->stride[n];
        }

        pl_buf buf = get_dr_buf(p, data[n].pixels);
        if (buf) {
            data[n].buf = buf;
            data[n].buf_offset = (uint8_t *) data[n].pixels - buf->data;
            data[n].pixels = NULL;
        }
        // Keep the image alive until it's fully read.
        if (gpu->limits.callbacks) {
            data[n].callback = talloc_free;
            data[n].priv = mp_image_new_ref(mpi);
        }

        if (!pl_upload_plane(gpu, plane, &tex[n], &data[n])) {
            talloc_free(data[n].priv);
            return false;
        }

        // Without async callback support, we have to poll...
        if (!gpu->limits.callbacks && data[n].buf)
            while (pl_buf_poll(gpu, data[n].buf, UINT64_MAX));
    }

    return true;
}

static struct pl_icc_profile get_image_profile(struct mppl_video *p, const struct mp_image *mpi)
{
    if (!p->use_embedded_icc || !mpi->icc_profile)
        return (struct pl_icc_profile){0};

    struct pl_icc_profile profile = {
        .data = mpi->icc_profile->data,
        .len = mpi->icc_profile->size,
    };

    // Compute a unique signature for any attached ICC profile. Wasteful in
    // theory if the ICC profile is the same for multiple frames, but in
    // practice ICC profiles are overwhelmingly going to be attached to
    // still images so it shouldn't matter.
    pl_icc_profile_compute_signature(&profile);
    return profile;
}

static pl_icc_object get_image_icc(struct mppl_video *p, const struct pl_icc_profile *profile)
{
    if (profile->signature != p->image_icc_signature) {
        pl_icc_update(p->pllog, &p->image_icc, profile, NULL);
        p->image_icc_signature = profile->signature;
    }
    return p->image_icc;
}

static bool image_icc_srgb(struct mppl_video *p, const struct mp_image *mpi)
{
    struct pl_icc_profile profile = get_image_profile(p, mpi);
    pl_icc_object icc = get_image_icc(p, &profile);
    return icc && icc->csp.transfer == PL_COLOR_TRC_SRGB;
}

static struct pl_color_space get_profile_csp(struct mppl_video *p, struct pl_color_space csp,
                                             const struct pl_icc_profile *profile)
{
    pl_icc_object icc = get_image_icc(p, profile);
    if (icc) {
        csp.primaries = icc->containing_primaries;
        if (icc->csp.transfer)
            csp.transfer = icc->csp.transfer;
    }
    return csp;
}

static struct pl_color_space get_image_csp(struct mppl_video *p, const struct mp_image *mpi)
{
    struct pl_icc_profile profile = get_image_profile(p, mpi);
    return get_profile_csp(p, mpi->params.color, &profile);
}

static bool capture_motion_frame(struct mppl_video *p, struct mp_image *mpi,
                                  struct pl_frame *frame)
{
    struct frame_priv *fp = mpi->priv;
    if (!p->motion || !fp->motion_capture)
        return true;
    if ((mpi->fields & MP_IMGFIELD_INTERLACED) ||
        !mp_motion_capture_supported(p->motion, frame))
        goto unsupported;

    struct pl_frame input = *frame;
    const struct mp_image_params *mapped = &fp->mapped_params;
    if (fp->mapped_coordinates && mp_image_crop_valid(mapped)) {
        input.crop = (struct pl_rect2df) {
            (float) mapped->crop.x0, (float) mapped->crop.y0,
            (float) mapped->crop.x1, (float) mapped->crop.y1,
        };
    } else {
        input.crop = (struct pl_rect2df) {
            .x1 = (float) mpi->params.w, .y1 = (float) mpi->params.h,
        };
    }
    pl_tex texture;
    struct pl_color_repr repr = pl_color_repr_rgb;
    struct pl_color_space color = frame->color;
    if (input.color.transfer == PL_COLOR_TRC_PQ ||
        input.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
    {
        enum mp_motion_result result = mp_motion_capture_frame(
            p->motion, &input, mpi->params.w, mpi->params.h, &fp->motion_frame);
        if (result == MP_MOTION_UNSUPPORTED)
            goto unsupported;
        if (result != MP_MOTION_OK)
            goto error;
        texture = fp->motion_frame.texture;
        repr = fp->motion_frame.repr;
        color = fp->motion_frame.color;
    } else {
        if (!mp_motion_capture(p->motion, &input, mpi->params.w, mpi->params.h,
                              &fp->motion_texture))
            goto error;
        texture = fp->motion_texture;
    }
    *frame = (struct pl_frame) {
        .num_planes = 1,
        .planes[0] = {
            .texture = texture, .components = 4,
            .component_mapping = {0, 1, 2, 3},
        },
        .repr = repr,
        .color = color,
        .rotation = frame->rotation,
        .user_data = mpi,
    };
    fp->mapped_coordinates = false;
    p->motion_captured++;
    return true;

unsupported:
    if (!p->motion_bypass_reported) {
        MP_INFO(p, "Passing frames unsupported by motion interpolation "
                    "through without synthesis.\n");
        p->motion_bypass_reported = true;
    }
    return true;

error:
    MP_ERR(p, "Failed capturing GPU frame for motion interpolation.\n");
    p->motion_state = MOTION_ERROR;
    pl_tex_destroy(p->gpu, &fp->motion_texture);
    mp_motion_frame_destroy(&fp->motion_frame);
    return false;
}

static void free_frame(struct mp_image *mpi)
{
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    for (int n = 0; n < MP_ARRAY_SIZE(fp->el_tex); n++)
        pl_tex_destroy(p->gpu, &fp->el_tex[n]);
    for (int n = 0; n < MP_ARRAY_SIZE(fp->native_tex); n++)
        pl_tex_destroy(p->gpu, &fp->native_tex[n]);
    pl_tex_destroy(p->gpu, &fp->motion_texture);
    mp_motion_frame_destroy(&fp->motion_frame);
    slot_release_owner(p, &p->hwdec, mpi);
    slot_release_owner(p, &p->el_hwdec, mpi);
    unref_source_frame(p, fp->source);
    talloc_free(mpi);
}

static bool prepare_native_frame(struct mp_image *mpi)
{
    struct mp_image_params par = mpi->params;
    struct frame_priv *fp = mpi->priv;
    if (fp->native_ready)
        return true;
    struct mppl_video *p = fp->p;
    pl_gpu gpu = p->gpu;
    struct pl_frame *frame = &fp->native_frame;

    fp->hwdec = ra_hwdec_get_for_image(&p->hwdec_ctx, mpi);
    if (fp->source && fp->source->snapshot.ready) {
        par = fp->source->snapshot.params;
        fp->mapped_coordinates = fp->source->snapshot.mapped_coordinates;
        fp->mapped_params = par;
    } else if (fp->hwdec) {
        if (!slot_reconfig(p, &p->hwdec, fp->hwdec, &mpi->params)) {
            p->hwdec_map_failed = true;
            goto error;
        }

        // Most mappers expose dst_params during init. A mapper backed by an
        // opaque external image may need to map the first frame first.
        if (!p->hwdec.mapper->dst_params_ready) {
            int ret = slot_preload(p, &p->hwdec, fp->hwdec, mpi, mpi, true);
            if (ret < 0) {
                note_hwdec_map_error(
                    p, ret, "Mapping initial hardware decoded texture");
                goto error;
            }
        }

        par = p->hwdec.mapper->dst_params;
        fp->mapped_coordinates =
            p->hwdec.mapper->dst_params_map_coordinates;
        fp->mapped_params = par;
    }

    struct pl_color_repr mapped_repr = par.repr;
    mp_image_params_guess_csp(&par);
    if (fp->source && fp->source->snapshot.ready)
        par.repr = fp->source->snapshot.frame.repr;
    else if (fp->hwdec && p->hwdec.mapper->dst_params_preserve_repr)
        par.repr = mapped_repr;

    *frame = (struct pl_frame) {
        .color = par.color,
        .repr = par.repr,
        .profile = get_image_profile(p, mpi),
        .rotation = par.rotate / 90,
        .user_data = mpi,
    };

    float ref_luma;
    if (!pl_color_transfer_is_hdr(frame->color.transfer) && (ref_luma = get_ref_luma(p)))
        frame->color.hdr.max_luma = ref_luma;

    if (frame->color.transfer == PL_COLOR_TRC_SRGB && p->source_srgb_power22)
        frame->color.transfer = PL_COLOR_TRC_GAMMA22;

    if (fp->source && fp->source->snapshot.ready) {
        p->sw_upload_perf.count = 0;
        frame->num_planes = fp->source->snapshot.frame.num_planes;
        memcpy(frame->planes, fp->source->snapshot.frame.planes,
               sizeof(frame->planes));
    } else if (fp->hwdec) {
        p->sw_upload_perf.count = 0;

        struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(par.imgfmt);
        frame->acquire = hwdec_acquire;
        frame->release = hwdec_release;
        setup_hwdec_plane_mapping(frame, &desc, p->hwdec.mapper);
    } else { // swdec
        p->hwdec.perf.count = 0;

        if (!p->sw_upload_timer)
            p->sw_upload_timer = timer_pool_create(p->ra_ctx->ra);

        stats_time_start(p->stats, "swdec-upload");
        timer_pool_start(p->sw_upload_timer);
        bool ok = upload_planes_sw(p, gpu, mpi, frame, fp->native_tex);
        timer_pool_stop(p->sw_upload_timer);
        stats_time_end(p->stats, "swdec-upload");
        if (!ok) {
            MP_ERR(p, "Failed uploading frame!\n");
            goto error;
        }
        p->sw_upload_perf = timer_pool_measure(p->sw_upload_timer);
    }

    // Update chroma location, must be done after initializing planes
    pl_frame_set_chroma_location(frame, par.chroma_location);

    if (mpi->enhancement_layer) {
        struct mp_image *el = mpi->enhancement_layer;
        fp->el_hwdec = ra_hwdec_get_for_image(&p->hwdec_ctx, el);

        struct mp_image_params el_par = el->params;
        bool el_ok = true;
        if (fp->source && fp->source->el_snapshot.ready) {
            el_par = fp->source->el_snapshot.params;
        } else if (fp->el_hwdec) {
            if (slot_reconfig(p, &p->el_hwdec, fp->el_hwdec, &el->params)) {
                if (!p->el_hwdec.mapper->dst_params_ready) {
                    int ret = slot_preload(p, &p->el_hwdec, fp->el_hwdec,
                                           mpi, el, false);
                    if (ret < 0) {
                        note_hwdec_map_error(
                            p, ret,
                            "Mapping initial enhancement-layer texture");
                        goto error;
                    }
                }
                el_par = p->el_hwdec.mapper->dst_params;
            } else {
                p->hwdec_map_failed = true;
                fp->el_hwdec = NULL;
                el_ok = false;
            }
        }
        struct pl_color_repr mapped_el_repr = el_par.repr;
        mp_image_params_guess_csp(&el_par);
        if (fp->source && fp->source->el_snapshot.ready)
            el_par.repr = fp->source->el_snapshot.frame.repr;
        else if (fp->el_hwdec &&
            p->el_hwdec.mapper->dst_params_preserve_repr)
            el_par.repr = mapped_el_repr;

        fp->el_frame = (struct pl_frame) {
            .color = el_par.color,
            .repr  = el_par.repr,
            .user_data = mpi, // BL mpi
        };

        if (fp->source && fp->source->el_snapshot.ready) {
            fp->el_frame.num_planes = fp->source->el_snapshot.frame.num_planes;
            memcpy(fp->el_frame.planes, fp->source->el_snapshot.frame.planes,
                   sizeof(fp->el_frame.planes));
        } else if (el_ok && fp->el_hwdec) {
            struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(el_par.imgfmt);
            fp->el_frame.acquire = hwdec_acquire_el;
            fp->el_frame.release = hwdec_release_el;
            setup_hwdec_plane_mapping(&fp->el_frame, &desc,
                                      p->el_hwdec.mapper);
        } else if (el_ok) {
            el_ok = upload_planes_sw(p, gpu, el, &fp->el_frame, fp->el_tex);
        }

        if (el_ok) {
            pl_frame_set_chroma_location(&fp->el_frame, el_par.chroma_location);
            frame->enhancement_layer = &fp->el_frame;
        } else {
            MP_WARN(p, "Failed setting up enhancement layer; "
                    "rendering base layer only.\n");
        }
    }

#ifdef PL_HAVE_DOVI
    if (frame->repr.sys == PL_COLOR_SYSTEM_DOLBYVISION && frame->repr.dovi &&
        frame->repr.dovi->nlq_active && !frame->enhancement_layer)
    {
        MP_ERR(p, "Required Dolby Vision enhancement layer is unavailable.\n");
        goto error;
    }
#endif

    if (mpi->film_grain)
        pl_film_grain_from_av(&frame->film_grain, (AVFilmGrainParams *) mpi->film_grain->data);

    // Update LUT attached to this frame
    update_lut(p, &p->next_opts->image_lut);
    frame->lut = p->next_opts->image_lut.lut;
    frame->lut_type = p->next_opts->image_lut.type;
    fp->native_ready = true;
    return true;

error:
    return false;
}

static bool map_frame(pl_gpu gpu, pl_tex *tex, const struct pl_source_frame *src,
                      struct pl_frame *frame)
{
    struct mp_image *mpi = src->frame_data;
    struct frame_priv *fp = mpi->priv;
    if (!prepare_native_frame(mpi))
        goto error;
    fp->view_frame = fp->native_frame;
    struct mppl_video *p = fp->p;
    if (!capture_motion_frame(p, mpi, &fp->view_frame)) {
        p->source_capture_failed = true;
        goto error;
    }
    *frame = fp->view_frame;
    frame->acquire = view_acquire;
    frame->release = view_release;
    return true;

error:
    free_frame(mpi);
    return false;
}

static void unmap_frame(pl_gpu gpu, struct pl_frame *frame,
                        const struct pl_source_frame *src)
{
    struct mp_image *mpi = src->frame_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    for (int i = 0; i < MP_ARRAY_SIZE(fp->subs.entries); i++) {
        pl_tex tex = fp->subs.entries[i].tex;
        if (tex)
            MP_TARRAY_APPEND(p, p->sub_tex, p->num_sub_tex, tex);
    }
    free_frame(mpi);
}

static void discard_frame(const struct pl_source_frame *src)
{
    free_frame(src->frame_data);
}

static void info_callback(void *priv, const struct pl_render_info *info)
{
    struct mppl_video *p = priv;
    if (info->index >= VO_PASS_PERF_MAX)
        return; // silently ignore clipped passes, whatever

    struct frame_info *frame;
    switch (info->stage) {
    case PL_RENDER_STAGE_FRAME: frame = &p->perf_fresh; break;
    case PL_RENDER_STAGE_BLEND: frame = &p->perf_redraw; break;
#if PL_API_VER >= 391
    case PL_RENDER_STAGE_MOTION: frame = &p->perf_motion; break;
#endif
    default: return;
    }

    // The motion estimation of a frame runs after its own passes.
    if (frame == &p->perf_fresh && !info->index)
        p->perf_motion.count = 0;

    frame->count = info->index + 1;
    pl_dispatch_info_move(&frame->info[info->index], info->pass);
}

static void update_options(struct mppl_video *p)
{
    pl_options pars = p->pars;
    bool changed = m_config_cache_update(p->opts_cache);
    changed = m_config_cache_update(p->next_opts_cache) || changed;
    if (changed)
        update_render_options(p);

    update_lut(p, &p->next_opts->lut);
    pars->params.lut = p->next_opts->lut.lut;
    pars->params.lut_type = p->next_opts->lut.type;

    // Update equalizer state
    struct mp_csp_params cparams = MP_CSP_PARAMS_DEFAULTS;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    mp_csp_equalizer_state_get(p->video_eq, &cparams);
    pars->color_adjustment.brightness = cparams.brightness;
    pars->color_adjustment.contrast = cparams.contrast;
    pars->color_adjustment.hue = cparams.hue;
    pars->color_adjustment.saturation = cparams.saturation;
    pars->color_adjustment.gamma = cparams.gamma * opts->gamma;
    p->output_levels = cparams.levels_out;

    for (char **kv = p->next_opts->raw_opts; kv && kv[0]; kv += 2)
        pl_options_set_str(pars, kv[0], kv[1]);
}

static void apply_target_contrast(struct mppl_video *p, struct pl_color_space *color,
                                  float min_luma)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;

    // Auto mode, use target value if available
    if (!opts->target_contrast) {
        color->hdr.min_luma = min_luma;
        return;
    }

    // Infinite contrast
    if (opts->target_contrast == -1) {
        color->hdr.min_luma = 1e-7;
        mp_assert(color->hdr.min_luma > 0);
        return;
    }

    // Infer max_luma for current pl_color_space
    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
        .color = color,
        // with HDR10 meta to respect value if already set
        .metadata = PL_HDR_METADATA_HDR10,
        .scaling = PL_HDR_NITS,
        .out_max = &color->hdr.max_luma
    ));

    color->hdr.min_luma = color->hdr.max_luma / opts->target_contrast;
}

static void apply_target_options(struct mppl_video *p, struct pl_frame *target,
                                 float min_luma, bool hint, float target_ref_luma,
                                 const struct pl_color_space *target_csp)
{
    update_lut(p, &p->next_opts->target_lut);
    target->lut = p->next_opts->target_lut.lut;
    target->lut_type = p->next_opts->target_lut.type;

    // Colorspace overrides
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // If swapchain returned a value use this, override is used in hint
    if (p->output_levels)
        target->repr.levels = p->output_levels;
    if (opts->target_prim && (!target->color.primaries || !hint))
        target->color.primaries = opts->target_prim;
    if (opts->target_trc && (!target->color.transfer || !hint))
        target->color.transfer = opts->target_trc;
    if (opts->target_peak && (!target->color.hdr.max_luma || !hint))
        target->color.hdr.max_luma = opts->target_peak;
    if (target_ref_luma && (!target->color.hdr.max_luma || !hint) &&
        use_ref_luma(&target->color, target_csp)) {
        target->color.hdr.max_luma = target_ref_luma;
    }
    if ((!target->color.hdr.min_luma || !hint))
        apply_target_contrast(p, &target->color, min_luma);
    if (opts->target_gamut)
        mp_parse_raw_primaries(mp_null_log, opts->target_gamut, &target->color.hdr.prim);
    int dither_depth = opts->dither_depth;
    if (dither_depth == 0)
        dither_depth = p->fb_depth;
    // Don't dither scRGB, assume downstream will handle quantization properly.
    if (target->color.transfer == PL_COLOR_TRC_SCRGB)
        dither_depth = -1;
    if (dither_depth > 0) {
        struct pl_bit_encoding *tbits = &target->repr.bits;
        tbits->color_depth += dither_depth - tbits->sample_depth;
        tbits->sample_depth = dither_depth;
    }

    if (opts->icc_opts->icc_use_luma) {
        p->icc_params.max_luma = 0.0f;
    } else {
        pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
            .color    = &target->color,
            .metadata = PL_HDR_METADATA_HDR10, // use only static HDR nits
            .scaling  = PL_HDR_NITS,
            .out_max  = &p->icc_params.max_luma,
        ));
    }

    pl_icc_update(p->pllog, &p->icc_profile, NULL, &p->icc_params);
    target->icc = p->icc_profile;
}

static void apply_crop_rect(struct pl_frame *frame, struct pl_rect2df crop,
                            int width, int height)
{
    frame->crop = crop;

    // mpv gives us rotated/flipped rects, libplacebo expects unrotated
    pl_rect2df_rotate(&frame->crop, -frame->rotation);
    if (frame->crop.x1 < frame->crop.x0) {
        frame->crop.x0 = width - frame->crop.x0;
        frame->crop.x1 = width - frame->crop.x1;
    }

    if (frame->crop.y1 < frame->crop.y0) {
        frame->crop.y0 = height - frame->crop.y0;
        frame->crop.y1 = height - frame->crop.y1;
    }
}

enum pl_color_levels mppl_video_get_output_levels(struct mppl_video *p)
{
    return p->output_levels ? p->output_levels : PL_COLOR_LEVELS_FULL;
}

static void apply_crop(struct pl_frame *frame, struct mp_rect crop,
                       int width, int height)
{
    apply_crop_rect(frame, (struct pl_rect2df) {
        .x0 = crop.x0,
        .y0 = crop.y0,
        .x1 = crop.x1,
        .y1 = crop.y1,
    }, width, height);
}

static struct pl_rect2df map_source_rect(struct pl_frame *frame,
                                         struct mp_rect rect,
                                         int width, int height,
                                         const struct frame_priv *fp)
{
    struct pl_rect2df mapped = {
        .x0 = rect.x0,
        .y0 = rect.y0,
        .x1 = rect.x1,
        .y1 = rect.y1,
    };
    int mapped_width = width;
    int mapped_height = height;
    if (fp->mapped_coordinates && width > 0 && height > 0) {
        const struct mp_image_params *params = &fp->mapped_params;
        struct mp_rect bounds = params->crop;
        if (!mp_image_crop_valid(params))
            bounds = (struct mp_rect) {0, 0, params->w, params->h};
        float sx = mp_rect_w(bounds) / (float) width;
        float sy = mp_rect_h(bounds) / (float) height;
        mapped = (struct pl_rect2df) {
            bounds.x0 + rect.x0 * sx,
            bounds.y0 + rect.y0 * sy,
            bounds.x0 + rect.x1 * sx,
            bounds.y0 + rect.y1 * sy,
        };
        mapped_width = params->w;
        mapped_height = params->h;
    }

    struct pl_frame rotated = *frame;
    apply_crop_rect(&rotated, mapped, mapped_width, mapped_height);
    return rotated.crop;
}

static struct pl_rect2df apply_source_crop(struct pl_frame *frame,
                                           struct mp_rect crop,
                                           int width, int height,
                                           const struct frame_priv *fp)
{
    frame->crop = map_source_rect(frame, crop, width, height, fp);
    if (!fp->mapped_coordinates) {
        return (struct pl_rect2df) {
            .x1 = width,
            .y1 = height,
        };
    }
    return map_source_rect(frame, (struct mp_rect) {0, 0, width, height},
                           width, height, fp);
}

static void update_tm_viz(struct pl_color_map_params *params,
                          const struct pl_frame *target)
{
    if (!params->visualize_lut)
        return;

    // Use right half of screen for TM visualization, constrain to 1:1 AR
    const float out_w = fabsf(pl_rect_w(target->crop));
    const float out_h = fabsf(pl_rect_h(target->crop));
    const float size = MPMIN(out_w / 2.0f, out_h);
    params->visualize_rect = (pl_rect2df) {
        .x0 = 1.0f - size / out_w,
        .x1 = 1.0f,
        .y0 = 0.0f,
        .y1 = size / out_h,
    };

    // Visualize red-blue plane
    params->visualize_hue = M_PI / 4.0;
}


// Render parameters and timing of a frame
static void clear_pending_frame(struct mppl_video *p)
{
    if (p->pending_frame) {
        free_frame(p->pending_frame);
        p->pending_frame = NULL;
    }
}

static void reset_queue(struct mppl_video *p)
{
    clear_pending_frame(p);
    pl_queue_reset(p->queue);
    mp_motion_reset(p->motion);
    p->motion_clock = (struct mp_motion_clock) {0};
    p->last_pts = 0.0;
    p->last_id = 0;
    p->queue_pts_offset = 0;
    p->want_reset = false;
    p->reset_map_failed_id = 0;
    p->flush_cache = true;
}

bool mppl_video_prepare_decoder_flush(struct mppl_video *p, const struct vo_frame *frame)
{
    bool consumed = source_consumes_decoder_output(p, p->pending_frame);
    for (int i = 0; frame && i < frame->num_frames; i++)
        consumed |= source_consumes_decoder_output(p, frame->frames[i]);
    for (int i = 0; i < p->num_source_frames; i++)
        consumed |= source_consumes_decoder_output(p, p->source_frames[i]->image);
    struct hwdec_slot *slots[] = {&p->hwdec, &p->el_hwdec};
    for (int i = 0; i < MP_ARRAY_SIZE(slots); i++) {
        consumed |= slots[i]->mapper && slots[i]->mapper->driver->consumes_source;
    }
    if (!consumed)
        return false;

    reset_queue(p);
    clear_source_frames(p);
    for (int i = 0; i < MP_ARRAY_SIZE(slots); i++)
        slot_uninit(p, slots[i]);
    return true;
}

static void reset_source_peak(struct mppl_video *p)
{
    mp_require(p->source_epoch < UINT64_MAX);
    p->source_epoch++;
    bool reset = pl_source_peak_state_reset(p->source_peak, p->source_epoch);
    mp_require(reset);
}

static void update_source_policy(struct mppl_video *p, float ref_luma,
                                 const char *lut_path, int lut_type,
                                 int srgb_power22)
{
    if (lut_path && !lut_path[0])
        lut_path = NULL;
    bool path_changed = !!p->source_lut_path != !!lut_path ||
        (lut_path && p->source_lut_path && strcmp(lut_path, p->source_lut_path));
    bool changed = path_changed ||
        (lut_path && p->source_lut_type != lut_type) ||
        p->last_ref_luma != ref_luma ||
        ((p->source_srgb_power22 ^ srgb_power22) & 1);
    if (path_changed)
        talloc_replace(p, p->source_lut_path, lut_path);
    p->source_lut_type = lut_type;
    p->last_ref_luma = ref_luma;
    p->source_srgb_power22 = srgb_power22;
    if (changed) {
        reset_source_peak(p);
        p->want_reset = true;
    }
}

static bool submit_source_frames(struct mppl_video *p)
{
    const struct pl_peak_detect_params *peak = p->pars->params.peak_detect_params;
    struct pl_source_frame source;
    for (int i = 0; pl_queue_peek(p->queue, i, &source); i++) {
        struct mp_image *mpi = source.frame_data;
        struct frame_priv *fp = mpi->priv;
        struct pl_frame native;
        if (peak) {
            if (!prepare_native_frame(mpi))
                return false;
            native = fp->native_frame;
            source_crop(mpi, &native);
            if (native.acquire)
                native.acquire = source_peak_acquire;
        }
        fp->peak_status = pl_source_peak_submit(p->rr, p->source_peak,
            p->source_epoch, fp->motion_id, peak ? &native : NULL, peak);
        if (fp->peak_status == PL_SOURCE_PEAK_ERROR) {
            MP_ERR(p, "Failed measuring native source %llu.\n",
                   (unsigned long long) fp->motion_id);
            p->hwdec_map_failed = true;
            p->hwdec_map_retry = false;
            return false;
        }
    }
    return true;
}

static void update_seek_reset(struct mppl_video *p, const struct vo_frame *frame)
{
    if (!frame->num_frames)
        return;
    // Queue/FPS resets must not turn a pre-seek redraw into a new source.
    if (p->want_seek_reset && frame->frame_id > p->last_source_id) {
        p->want_seek_reset = false;
        p->want_reset = true;
    }
    uint64_t last = frame->frame_id + frame->num_frames - 1;
    if (last > p->last_source_id)
        p->last_source_id = last;
}

static int preload_deferred_hwdec_frame(struct mppl_video *p,
                                        struct frame_priv *fp,
                                        struct mp_image *mpi)
{
    if (!fp->source && source_needs_snapshot(p, mpi)) {
        fp->source = get_source_frame(p, mpi, fp->motion_id);
        if (!fp->source)
            return -1;
    }
    struct mp_image *source = fp->source ? fp->source->image : mpi;
    if (fp->source && fp->source->failed)
        return -1;
    fp->hwdec = ra_hwdec_get_for_image(&p->hwdec_ctx, source);
    if (source->hw_device_ref &&
        (!fp->hwdec || fp->hwdec->role != HWDEC_ROLE_DOVI_BL)) {
        MP_ERR(p, "Profile 7 FEL BL endpoint is unavailable.\n");
        return -1;
    }
    const struct ra_hwdec_mapper_driver *driver =
        fp->hwdec ? fp->hwdec->driver->mapper : NULL;
    if (hwdec_driver_needs_snapshot(p, driver)) {
        // A MediaCodec output is consumable once. Materialize it before a
        // later preload can replace the shared mapper's current image.
        int ret = snapshot_hwdec_frame(p, &p->hwdec, fp->hwdec, mpi, source,
                                       true, &fp->source->snapshot);
        if (ret < 0) {
            fp->source->failed = ret != RA_HWDEC_MAP_RETRY;
            return ret;
        }
    } else if (fp->reset_preload && driver && driver->map_on_reset)
    {
        int ret = slot_preload(p, &p->hwdec, fp->hwdec, mpi, mpi, true);
        if (ret < 0)
            return ret;
    }
    fp->reset_preload = false;

#if PL_API_VER >= 367
    struct mp_image *el = source->enhancement_layer;
    if (el) {
        fp->el_hwdec = ra_hwdec_get_for_image(&p->hwdec_ctx, el);
        if (source->hw_device_ref && (!fp->el_hwdec || !el->hw_device_ref ||
            fp->el_hwdec->role != HWDEC_ROLE_DOVI_EL)) {
            MP_ERR(p, "Profile 7 FEL EL endpoint is unavailable.\n");
            return -1;
        }
        const struct ra_hwdec_mapper_driver *el_driver =
            fp->el_hwdec ? fp->el_hwdec->driver->mapper : NULL;
        if (hwdec_driver_needs_snapshot(p, el_driver)) {
            int ret = snapshot_hwdec_frame(
                p, &p->el_hwdec, fp->el_hwdec, mpi, el, false,
                &fp->source->el_snapshot);
            if (ret < 0) {
                fp->source->failed = ret != RA_HWDEC_MAP_RETRY;
                return ret;
            }
        }
    }
#endif

    return 1;
}

static void prune_pending_frame(struct mppl_video *p, const struct vo_frame *frame)
{
    if (!p->pending_frame)
        return;
    struct frame_priv *fp = p->pending_frame->priv;
    // VO frame IDs are unique and stable across redraws and reconfigs.
    if (!frame->num_frames || fp->motion_id < frame->frame_id ||
        fp->motion_id - frame->frame_id >= frame->num_frames)
        clear_pending_frame(p);
}

static bool queue_fields_enabled(const struct pl_render_params *params)
{
#ifdef PL_HAVE_PREPARED_FIELD_MIXER
    const struct pl_deinterlace_params *deint = params->deinterlace_params;
    return !params->disable_fbos && deint && deint->algo > PL_DEINTERLACE_WEAVE &&
           deint->algo < PL_DEINTERLACE_ALGORITHM_COUNT;
#else
    return false;
#endif
}

static enum pl_field source_first_field(const struct mp_image *mpi)
{
    if (!(mpi->fields & MP_IMGFIELD_INTERLACED) || mpi->enhancement_layer ||
        IMGFMT_IS_HWACCEL(mpi->imgfmt))
        return PL_FIELD_NONE;
    return mpi->fields & MP_IMGFIELD_TOP_FIRST ? PL_FIELD_TOP : PL_FIELD_BOTTOM;
}

static double field_source_duration(const struct vo_frame *frame, int n)
{
    const struct mp_image *mpi = frame->frames[n];
    if (n + 1 < frame->num_frames) {
        double duration = frame->frames[n + 1]->pts - mpi->pts;
        if (isfinite(duration) && duration > 0)
            return duration;
    }
    return isfinite(mpi->pkt_duration) && mpi->pkt_duration > 0 ? mpi->pkt_duration : 0;
}

// PTS of the current frame in the queue. A frame that was not pushed yet is
// assumed to have the same offset as the last pushed one.
static double frame_queue_pts(const struct mppl_video *p, const struct vo_frame *frame)
{
    if (frame->frame_id > p->last_id)
        return frame->current->pts + p->queue_pts_offset;
    return p->queue_pts[frame->frame_id % VO_MAX_REQ_FRAMES];
}

static int queue_frame(struct mppl_video *p, const struct vo_frame *frame, int n,
                        bool motion, bool interpolate, bool reset)
{
    uint64_t id = frame->frame_id + n;
    if (!p->pending_frame) {
        struct mp_image *mpi = mp_image_new_ref(frame->frames[n]);
        struct frame_priv *fp = talloc_zero(mpi, struct frame_priv);
        mpi->priv = fp;
        fp->p = p;
        fp->motion_id = id;
        fp->reset_preload = reset;
        p->pending_frame = mpi;
    }

    struct mp_image *mpi = p->pending_frame;
    struct frame_priv *fp = mpi->priv;
    mp_assert(fp->motion_id == id);
    fp->motion_capture = motion && !p->motion_views;
    int ret = preload_deferred_hwdec_frame(p, fp, mpi);
    if (ret < 0)
        return ret;

    enum pl_field first = p->queue_fields ? source_first_field(mpi) : PL_FIELD_NONE;
    double duration = interpolate ? frame->approx_duration : 0;
    if (first)
        duration = field_source_duration(frame, n);
    // Un-round the PTS relative to the last pushed frame, which may be
    // more than one frame back. Keep the last offset if that fails.
    double pts = mpi->pts;
    double prev = p->queue_pts[p->last_id % VO_MAX_REQ_FRAMES];
    if (p->last_id &&
        !mp_pts_unround(prev, frame->approx_duration * (id - p->last_id), &pts))
        pts += p->queue_pts_offset;
    p->queue_pts_offset = pts - mpi->pts;
    p->queue_pts[id % VO_MAX_REQ_FRAMES] = pts;
    fp->queue_pts = pts;

    pl_queue_push(p->queue, &(struct pl_source_frame) {
        .pts = pts,
        .duration = duration,
        .first_field = first,
        .frame_data = mpi,
        .map = map_frame,
        .unmap = unmap_frame,
        .discard = discard_frame,
    });
    p->pending_frame = NULL; // ownership transferred to the queue
    p->last_id = id;
    return 1;
}

static int prepare_motion_frame(struct mppl_video *p, const struct pl_frame_mix *mix,
                                 struct pl_frame *output)
{
    int before = -1;
    int after = -1;
    for (int n = 0; n < mix->num_frames && mix->timestamps; n++) {
        if (mix->timestamps[n] == 0)
            return 0;
        if (mix->timestamps[n] < 0)
            before = n;
        if (mix->timestamps[n] > 0 && after < 0)
            after = n;
    }
    if (before < 0 || after < 0)
        return 0;
    const struct pl_frame *first = mix->frames[before];
    const struct pl_frame *second = mix->frames[after];
    const struct mp_image *mpi0 = first->user_data;
    const struct mp_image *mpi1 = second->user_data;
    const struct frame_priv *fp0 = mpi0->priv;
    const struct frame_priv *fp1 = mpi1->priv;
    bool described = fp0->motion_frame.id && fp1->motion_frame.id;
    if ((!described && (!fp0->motion_texture || !fp1->motion_texture)) ||
        first->rotation != second->rotation ||
        first->crop.x0 != second->crop.x0 || first->crop.y0 != second->crop.y0 ||
        first->crop.x1 != second->crop.x1 || first->crop.y1 != second->crop.y1 ||
        !(described ? mp_image_params_static_equal(&mpi0->params, &mpi1->params)
                    : mp_image_params_equal(&mpi0->params, &mpi1->params)))
        return 0;
    float t0 = (float) mix->timestamps[before];
    float t1 = (float) mix->timestamps[after];
    float interval = t1 - t0;
    float alpha = -t0 / interval;
    // Finite timestamp arithmetic can round to a source endpoint.
    if (isfinite(interval) && (alpha == 0.0f || alpha == 1.0f))
        return 0;
    const struct pl_frame *nearest = alpha < 0.5f ? first : second;
    bool ok;
    if (described) {
        enum mp_motion_result result = mp_motion_render_frames(
            p->motion, &fp0->motion_frame, &fp1->motion_frame, alpha, output);
        if (result == MP_MOTION_UNSUPPORTED)
            return 0;
        ok = result == MP_MOTION_OK;
        if (ok) {
            // These coordinates already refer to the captured texture.
            output->crop = nearest->crop;
            output->rotation = nearest->rotation;
            output->pixel_aspect_ratio = nearest->pixel_aspect_ratio;
            output->overlays = nearest->overlays;
            output->num_overlays = nearest->num_overlays;
            output->user_data = nearest->user_data;
        }
    } else {
        pl_tex texture;
        ok = mp_motion_render(p->motion, fp0->motion_texture, fp1->motion_texture,
                              fp0->motion_id, fp1->motion_id, alpha, &texture);
        if (ok) {
            *output = *nearest;
            output->planes[0].texture = texture;
        }
    }
    if (!ok) {
        MP_ERR(p, "GPU motion estimation or synthesis failed "
                   "(t0=%a, t1=%a, alpha=%a).\n", t0, t1, alpha);
        return -1;
    }
    return 1;
}

static int select_motion_pair(const struct pl_frame_mix *mix, int pair[2],
                               float *alpha)
{
    if (!mix->timestamps)
        return 0;
    pair[0] = pair[1] = -1;
    for (int i = 0; i < mix->num_frames; i++) {
        double t = mix->timestamps[i];
        if (!isfinite(t) || (i && t <= mix->timestamps[i - 1]))
            return -1;
        if (t < 0)
            pair[0] = i;
        else if (t > 0 && pair[1] < 0)
            pair[1] = i;
    }
    if (pair[0] < 0 || pair[1] < 0 || pair[1] != pair[0] + 1)
        return 0;
    double t0 = mix->timestamps[pair[0]], t1 = mix->timestamps[pair[1]];
    double interval = t1 - t0;
    if (!isfinite(interval) || interval <= 0)
        return -1;
    *alpha = (float) (-t0 / interval);
    // Float conversion may round a finite interior phase to a source endpoint.
    return *alpha > 0 && *alpha < 1;
}

static bool motion_views_supported(struct mppl_video *p, const struct pl_frame_mix *mix,
                                    const int pair[2],
                                    const struct pl_frame *target,
                                    const struct pl_render_params *params)
{
    if (params->disable_fbos || params->force_low_bit_depth_fbos ||
        (params->lut && params->lut_type == PL_LUT_CONVERSION) ||
        target->icc || target->profile.data || target->lut ||
        target->repr.sys == PL_COLOR_SYSTEM_XYZ)
        return false;
    const struct pl_frame *first = mix->frames[pair[0]];
    const struct pl_frame *second = mix->frames[pair[1]];
    if (pl_rotation_normalize(first->rotation - second->rotation))
        return false;
    for (int i = 0; i < 2; i++) {
        struct pl_frame image = *mix->frames[pair[i]], dst = *target;
        const struct mp_image *mpi = image.user_data;
        const struct frame_priv *fp = mpi->priv;
        if (image.field != PL_FIELD_NONE || (mpi->fields & MP_IMGFIELD_INTERLACED)) {
            enum pl_field first_field = source_first_field(mpi);
            if (!queue_fields_enabled(params) || !first_field ||
                image.first_field != first_field ||
                (image.field != first_field && image.field != pl_field_other(first_field)))
                return false;
        }
        pl_frames_infer(p->rr, &image, &dst);
        // HDR output gives HLG its display-relative peak, so a native peak
        // snapshot is not needed for this prepared view.
        if (fp->peak_status == PL_SOURCE_PEAK_UNSUPPORTED &&
            !(image.color.transfer == PL_COLOR_TRC_HLG &&
              pl_color_space_is_hdr(&dst.color)))
            return false;
        if ((image.profile.len && !image.icc) || dst.icc ||
            dst.profile.data || dst.lut || dst.repr.sys == PL_COLOR_SYSTEM_XYZ ||
            fabsf(dst.crop.x1 - dst.crop.x0) < 8 ||
            fabsf(dst.crop.y1 - dst.crop.y0) < 8)
            return false;
    }
    return true;
}

struct motion_mix {
    bool prepare_only;
    struct mp_motion *motion;
    float alpha;
    bool synthesized;
    int num_frames;
    enum mp_motion_result result;
};

static pl_tex mix_motion_views(void *priv, const struct pl_rendered_mix *images)
{
    struct motion_mix *mix = priv;
    mix->num_frames = images->num_frames;
    if (mix->prepare_only) {
        if (images->num_frames != 1)
            return NULL;
        mix->result = mp_motion_prepare_view(mix->motion, &images->frames[0]);
        return mix->result == MP_MOTION_OK ? images->frames[0].texture : NULL;
    }
    if (images->num_frames != 2)
        return NULL;
    pl_tex output;
    mix->result = mp_motion_render_views(mix->motion, &images->frames[0],
                                         &images->frames[1], mix->alpha, &output);
    if (mix->result != MP_MOTION_OK)
        return NULL;
    mix->synthesized = true;
    return output;
}

static bool mix_motion_shader(void *priv, const struct pl_rendered_mix *images,
                              pl_shader shader)
{
    struct motion_mix *mix = priv;
    mix->num_frames = images->num_frames;
    if (mix->prepare_only) {
        if (images->num_frames != 1)
            return false;
        mix->result = mp_motion_append_single_view_shader(
            mix->motion, &images->frames[0], shader);
        return mix->result == MP_MOTION_OK;
    }
    if (images->num_frames != 2)
        return false;
    mix->result = mp_motion_append_view_shader(
        mix->motion, &images->frames[0], &images->frames[1],
        mix->alpha, shader);
    mix->synthesized = mix->result == MP_MOTION_OK;
    return mix->synthesized;
}

static bool motion_quantizes_output(const struct mppl_video *p, const struct vo_frame *frame)
{
    return !(p->motion_fps * frame->display_vsync_interval >= 1.0 - 1e-6);
}

static struct pl_source_peak_context source_context(struct mppl_video *p,
                                                     const struct vo_frame *frame,
                                                     const struct pl_frame_mix *mix)
{
    uint64_t floor = frame->frame_id;
    for (int i = 0; i < mix->num_frames; i++) {
        const struct mp_image *mpi = mix->frames[i]->user_data;
        const struct frame_priv *fp = mpi->priv;
        MP_TARRAY_GROW(p, p->source_ids, i);
        p->source_ids[i] = fp->motion_id;
        floor = MPMIN(floor, fp->motion_id);
    }
    struct pl_source_frame queued;
    if (pl_queue_peek(p->queue, 0, &queued)) {
        const struct mp_image *mpi = queued.frame_data;
        const struct frame_priv *fp = mpi->priv;
        floor = MPMIN(floor, fp->motion_id);
    }
    return (struct pl_source_peak_context) {
        .state = p->source_peak,
        .epoch = p->source_epoch,
        .ids = p->source_ids,
        .current_id = frame->frame_id,
        .retire_before_id = floor,
    };
}

static bool render_source_mix(struct mppl_video *p, const struct vo_frame *frame,
                               const struct pl_frame_mix *mix,
                               const uint64_t *view_signatures,
                               const struct pl_frame *target,
                               const struct pl_render_params *params,
                               bool can_interpolate, int *motion_result)
{
    *motion_result = 0;
    // A pre-seek redraw may still use the old queue, but must not populate the
    // new epoch or run motion work before the new source crosses the barrier.
    if (p->want_seek_reset)
        return pl_render_image_mix(p->rr, mix, target, params);

    struct pl_source_peak_context source = source_context(p, frame, mix);
    const int single[2] = {0, 0};
    if (p->motion && p->motion_views && mix->num_frames == 1 &&
        !pl_renderer_get_errors(p->rr).errors &&
        motion_views_supported(p, mix, single, target, params))
    {
        struct motion_mix motion = {
            .motion = p->motion, .num_frames = -1, .prepare_only = true,
        };
        struct pl_frame_mix view = *mix;
        view.signatures = view_signatures;
        bool ok;
        if (mp_motion_shader_supported(p->motion)) {
            const struct pl_frame_shader_mixer mixer = {
                .priv = &motion, .mix = mix_motion_shader,
            };
            ok = pl_render_image_mix_source_shader(p->rr, &view, target, params,
                                                    &source, &mixer);
        } else {
            const struct pl_custom_frame_mixer mixer = {
                .priv = &motion, .mix = mix_motion_views,
            };
            ok = pl_render_image_mix_source(p->rr, &view, target, params,
                                            &source, &mixer);
        }
        if (!ok || motion.num_frames != 1 || motion.result != MP_MOTION_OK) {
            MP_ERR(p, "Prepared motion resource initialization failed "
                       "(errors=0x%x, views=%d, result=%d).\n",
                   (unsigned) pl_renderer_get_errors(p->rr).errors,
                   motion.num_frames, motion.result);
            *motion_result = -1;
            return false;
        }
        return true;
    }
    if (p->motion && can_interpolate && p->motion_views) {
        int pair[2];
        struct motion_mix motion = {.motion = p->motion, .num_frames = -1};
        int selected = select_motion_pair(mix, pair, &motion.alpha);
        if (selected < 0) {
            MP_ERR(p, "Invalid motion pair timestamps (%d frames).\n", mix->num_frames);
            *motion_result = -1;
            return false;
        }
        if (selected && motion_views_supported(p, mix, pair, target, params)) {
            const struct pl_frame *images[] = {
                mix->frames[pair[0]], mix->frames[pair[1]],
            };
            uint64_t ids[] = {source.ids[pair[0]], source.ids[pair[1]]};
            uint64_t signatures[] = {view_signatures[pair[0]], view_signatures[pair[1]]};
            double timestamps[] = {mix->timestamps[pair[0]], mix->timestamps[pair[1]]};
            struct pl_frame_mix views = *mix;
            views.num_frames = 2;
            views.frames = images;
            // The queue identifies each field and its temporal references.
            // Overlays are composed after the callback.
            views.signatures = signatures;
            views.timestamps = timestamps;
            source.ids = ids;
            // Quantized phases can be drawn more than once. Retain the mixed
            // texture for these phases and for explicit redraws.
            bool direct = frame->display_vsync_interval > 0 && !frame->redraw &&
                          !motion_quantizes_output(p, frame) &&
                          mp_motion_shader_supported(p->motion);
            bool ok;
            if (direct) {
                const struct pl_frame_shader_mixer mixer = {
                    .priv = &motion, .mix = mix_motion_shader,
                };
                ok = pl_render_image_mix_source_shader(p->rr, &views, target,
                                                        params, &source, &mixer);
                if (ok && motion.synthesized)
                    mp_motion_record_shader_output(p->motion);
            } else {
                const struct pl_custom_frame_mixer mixer = {
                    .priv = &motion, .mix = mix_motion_views,
                };
                ok = pl_render_image_mix_source(p->rr, &views, target, params,
                                                &source, &mixer);
            }
            if (!ok || !motion.synthesized) {
                const char *stage = motion.num_frames < 0 ? "callback not invoked"
                    : motion.num_frames != 2 ? "invalid callback frame count"
                    : motion.result == MP_MOTION_UNSUPPORTED ? "motion unsupported"
                    : motion.result == MP_MOTION_ERROR ? "motion error"
                    : "libplacebo output";
                MP_ERR(p, "Prepared motion %s failed: %s "
                           "(errors=0x%x, views=%d, t0=%a, t1=%a, alpha=%a).\n",
                       direct ? "shader" : "texture", stage,
                       (unsigned) pl_renderer_get_errors(p->rr).errors, motion.num_frames,
                       timestamps[0], timestamps[1], motion.alpha);
            }
            *motion_result = ok && motion.synthesized ? 1 : -1;
            return ok && motion.synthesized;
        }
    } else if (p->motion && can_interpolate) {
        struct pl_frame output;
        *motion_result = prepare_motion_frame(p, mix, &output);
        if (*motion_result < 0)
            return false;
        if (*motion_result > 0) {
            const struct mp_image *mpi = output.user_data;
            const struct frame_priv *fp = mpi->priv;
            uint64_t id = fp->motion_id;
            source.ids = &id;
            bool ok = pl_render_image_source(p->rr, &output, target, params, &source);
            if (!ok)
                *motion_result = -1;
            return ok;
        }
    }
    return pl_render_image_mix_source(p->rr, mix, target, params, &source, NULL);
}

static bool motion_interpolation_needed(const struct mppl_video *p,
                                        const struct vo_frame *frame)
{
    double source_duration = frame->ideal_frame_duration;
    if (p->queue_fields && frame->current && source_first_field(frame->current))
        source_duration *= 0.5;
    return p->motion && frame->display_vsync_interval > 0 &&
           p->motion_fps * source_duration > 1.0 + 1e-6 &&
           source_duration > frame->display_vsync_interval * (1.0 + 1e-6);
}

static double queue_interpolation_threshold(bool motion, double threshold)
{
    // Motion uses the display cadence to decide when to request a pair.
    // Skipped draws must not turn that request into nearest-frame sampling.
    return motion ? -1.0 : threshold;
}

static double motion_output_pts(struct mppl_video *p, const struct vo_frame *frame,
                                 double pts, double queue_pts)
{
    if (!p->motion || frame->ideal_frame_duration <= 0 ||
        frame->display_vsync_interval <= 0)
        return pts;
    double speed = frame->approx_duration / frame->ideal_frame_duration;
    if (!motion_quantizes_output(p, frame)) {
        p->motion_clock = (struct mp_motion_clock) {0};
        // Use the decoded source for its nearest display slot. The display
        // clock's phase error otherwise turns even that slot into a synthesis.
        if (frame->current && !frame->repeat && !frame->redraw &&
            !(frame->current->fields & MP_IMGFIELD_INTERLACED) &&
            queue_pts >= p->last_pts &&
            fabs(pts - frame->current->pts) <=
                frame->ideal_frame_vsync_duration / 2)
            return frame->current->pts;
        return pts;
    }
    return mp_motion_clock_sample(&p->motion_clock, pts, speed, p->motion_fps);
}

static bool motion_backend_failed(const struct mppl_video *p)
{
    return p->motion_fps && !p->motion && p->motion_state != MOTION_UNSUPPORTED;
}

static bool dovi_fel_render_options_ok(struct mppl_video *p)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    const struct user_lut *image_lut = &p->next_opts->image_lut;
    if (opts->interpolation || p->motion_fps || p->pars->params.num_hooks ||
        opts->scaler[SCALER_CSCALE].kernel.function != SCALER_INHERIT) {
        MP_ERR(p, "Profile 7 FEL requires default chroma scaling and "
                  "interpolation, FRC, and shaders disabled.\n");
        return false;
    }
    if (image_lut->opt && image_lut->opt[0] &&
        image_lut->type == PL_LUT_CONVERSION) {
        MP_ERR(p, "A conversion image LUT replaces Profile 7 FEL decoding.\n");
        return false;
    }
    return true;
}

bool mppl_video_begin_frame(struct mppl_video *p, struct vo_frame *frame,
                            struct pl_color_space display_csp, float display_ref_luma,
                            bool *backend_error)
{
    *backend_error = false;
    p->source_capture_failed = false;
    pl_options pars = p->pars;
    update_options(p);
    p->display_csp = display_csp;
    p->display_ref_luma = display_ref_luma;
    if ((frame->current && frame->current->hw_device_ref &&
         !dovi_fel_render_options_ok(p)) || motion_backend_failed(p)) {
        *backend_error = true;
        return false;
    }
    if (p->motion)
        p->motion_state = frame->current ? MOTION_SOURCE : MOTION_IDLE;

    struct pl_render_params params = pars->params;
    params.source_parameters = NULL;
    params.num_source_parameters = 0;
    bool queue_fields = queue_fields_enabled(&params);
    if (p->queue_fields != queue_fields) {
        p->queue_fields = queue_fields;
        p->want_reset = true;
    }
    const struct gl_video_opts *opts = p->opts_cache->opts;
    bool srgb_power22 = get_srgb_input_trc(p, p->icc_profile) == PL_COLOR_TRC_GAMMA22;
    update_source_policy(p, get_ref_luma(p), p->next_opts->image_lut.opt,
                         p->next_opts->image_lut.type, srgb_power22);
    bool will_redraw = frame->display_synced && frame->num_vsyncs > 1;
    bool cache_frame = will_redraw || frame->still || p->paused;
    bool motion = motion_interpolation_needed(p, frame);
    bool can_interpolate = (p->motion_fps ? motion : opts->interpolation) &&
                           frame->display_synced &&
                           !frame->still && frame->num_frames > 1 && !p->paused;
    if (!can_interpolate)
        p->motion_clock = (struct mp_motion_clock) {0};
    bool time_fields = queue_fields && frame->current && source_first_field(frame->current) &&
                       frame->display_synced && !frame->still && !p->paused;
    double pts_offset = can_interpolate || time_fields ? frame->ideal_frame_vsync : 0;
    params.info_callback = info_callback;
    params.info_priv = p;
    params.skip_caching_single_frame = !cache_frame;
    if (p->motion_fps)
        params.frame_mixer = NULL;
    if (p->motion)
        params.skip_caching_single_frame = true;
    params.preserve_mixing_cache = p->next_opts->inter_preserve && !frame->still;
    if (frame->still || p->paused)
        params.frame_mixer = NULL;
#if PL_API_VER >= 418
    if (!can_interpolate)
        params.frame_interp_params = NULL;
#endif

    if (frame->current && frame->current->params.vflip) {
        pl_matrix2x2 m = { .m = {{1, 0}, {0, -1}}, };
        pars->distort_params.transform.mat = m;
        params.distort_params = &pars->distort_params;
    } else {
        params.distort_params = NULL;
    }

    update_seek_reset(p, frame);

    // pl_queue advances its internal virtual PTS and culls available frames
    // based on this value and the VPS/FPS ratio. Requesting a non-monotonic PTS
    // is an invalid use of pl_queue. Reset it if this happens in an attempt to
    // recover as much as possible. Ideally, this should never occur, and if it
    // does, it should be corrected. The ideal_frame_vsync may be negative if
    // the last draw did not align perfectly with the vsync. In this case, we
    // should have the previous frame available in pl_queue, or a reset is
    // already requested. Clamp the check to 0, as we don't have the previous
    // frame in vo_frame anyway.
    struct pl_source_frame vpts;
    if (frame->current && !p->want_reset && !p->want_seek_reset &&
        pl_queue_peek(p->queue, 0, &vpts))
    {
        // The first queued field can be later than its decoded frame.
        const struct mp_image *queued = vpts.frame_data;
        const struct frame_priv *fp = queued->priv;
        double pts = frame_queue_pts(p, frame);
        if (pts + MPMAX(0, pts_offset) < fp->queue_pts) {
            MP_VERBOSE(p, "Forcing queue refill, PTS(%f + %f | %f) < VPTS(%f)\n",
                       pts, pts_offset, frame->ideal_frame_vsync_duration,
                       fp->queue_pts);
            p->want_reset = true;
        }
    }

    p->point_hwdec = frame->current && !motion && !can_interpolate &&
                     !pars->params.frame_mixer && !queue_fields &&
                     source_consumes_decoder_output(p, frame->current);
    if (!p->point_hwdec) {
        clear_snapshot_spares(p, &p->hwdec);
        clear_snapshot_spares(p, &p->el_hwdec);
    }
    prune_source_frames(p, frame);
    prune_pending_frame(p, frame);

    // Point sampling uses only the current source. Keep lookahead with the VO
    // until it is needed so the last rendered source can remain in the queue.
    int num_frames = p->point_hwdec ? 1 : frame->num_frames;
    for (int n = 0; n < num_frames; n++) {
        uint64_t id = frame->frame_id + n;
        bool reset = p->want_reset;
        if (reset) {
            if (id == p->reset_map_failed_id)
                return false;
            reset_queue(p);
        }

        if (p->flush_cache) {
            pl_renderer_flush_cache(p->rr);
            p->flush_cache = false;
        }

        if (id <= p->last_id)
            continue; // ignore already seen frames

        int ret = queue_frame(p, frame, n, motion, can_interpolate, reset);
        if (ret < 0) {
            if (ret == RA_HWDEC_MAP_RETRY) {
                MP_VERBOSE(p, "Deferring queued frame until the hardware "
                               "surface is ready.\n");
            } else {
                clear_pending_frame(p);
                if (reset)
                    p->reset_map_failed_id = id;
                MP_ERR(p, "Mapping queued hardware surface failed.\n");
                *backend_error = true;
            }
            return false;
        }
    }

    if (!p->want_seek_reset) {
        p->hwdec_map_retry = p->hwdec_map_failed = false;
        if (!submit_source_frames(p)) {
            if (!p->hwdec_map_retry)
                *backend_error = true;
            return false;
        }
    }

    p->frame_params = (struct frame_params) {
        .params = params,
        .motion = motion,
        .can_interpolate = can_interpolate,
        .time_fields = time_fields,
        .pts_offset = pts_offset,
    };
    return true;
}

static struct pl_color_space get_target_csp(struct mppl_video *p, bool *unknown, float *ref_luma)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    struct pl_color_space target_csp = p->display_csp;
    if (target_csp.primaries == PL_COLOR_PRIM_UNKNOWN)
        target_csp.primaries = mp_get_best_prim_container(&target_csp.hdr.prim);
    if (!pl_color_transfer_is_hdr(target_csp.transfer)) {
        // limit min_luma to 1000:1 contrast ratio in SDR mode
        if (target_csp.hdr.min_luma > PL_COLOR_SDR_WHITE / PL_COLOR_SDR_CONTRAST)
            target_csp.hdr.min_luma = 0;
    }
    // maxFALL in display metadata is in fact MaxFullFrameLuminance. Wayland
    // reports it as maxFALL directly, but this doesn't mean the same thing.
    target_csp.hdr.max_fall = 0;

    // Assume HDR is supported, if target_csp() is not available
    // TODO: Remove this fallback when all backends support target_csp()
    bool target_unknown = target_csp.transfer == PL_COLOR_TRC_UNKNOWN;
    float target_ref_luma = 0;
    if (target_unknown) {
        target_csp = (struct pl_color_space){
            .transfer = opts->target_trc ? opts->target_trc : pl_color_space_hdr10.transfer };
    } else {
        target_ref_luma = get_ref_luma(p);
    }

    *unknown = target_unknown;
    *ref_luma = target_ref_luma;
    return target_csp;
}

enum mppl_video_hint mppl_video_get_target_hint(struct mppl_video *p, struct vo_frame *frame,
                                                struct pl_color_space *out_hint)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    struct pl_color_space target_csp = p->display_csp;
    float target_ref_luma = target_csp.transfer == PL_COLOR_TRC_UNKNOWN
                          ? 0 : get_ref_luma(p);
    struct pl_color_space image_csp;
    const struct pl_color_space *source = NULL;
    if (frame->current) {
        image_csp = get_image_csp(p, frame->current);
        source = &image_csp;
    }
    struct pl_color_space hint = {0};
    bool min_luma_known = false;
    enum gl_target_hint_status hint_status = gl_video_prepare_target_hint(
        opts, source, &target_csp, p->ra_ctx->supports_auto_colorspace_hint,
        &hint, &min_luma_known);
    if (hint_status == GL_TARGET_HINT_VALID) {
        if (opts->target_gamut)
            mp_parse_raw_primaries(mp_null_log, opts->target_gamut, &hint.hdr.prim);
        if (target_ref_luma && use_ref_luma(&hint, &target_csp))
            hint.hdr.max_luma = target_ref_luma;
        // The SDR black point was inferred from the peak known before the
        // overrides above, keep the assumed contrast relative to the final
        // peak instead of the one it was inferred from.
        if (!min_luma_known && !pl_color_transfer_is_hdr(hint.transfer))
            hint.hdr.min_luma = hint.hdr.max_luma / PL_COLOR_SDR_CONTRAST;
        // Always set maxCLL, display uses this metadata and we shouldn't let it
        // fallback to default value.
        if (!hint.hdr.max_cll)
            hint.hdr.max_cll = hint.hdr.max_luma;
        // If tone mapping is required, adjust maxCLL and maxFALL
        if (source->hdr.max_luma > hint.hdr.max_luma || opts->tone_map.inverse) {
            // Set maxCLL to the target luminance if it's not already lower
            if (!hint.hdr.max_cll || hint.hdr.max_luma < hint.hdr.max_cll || opts->tone_map.inverse)
                hint.hdr.max_cll = hint.hdr.max_luma;
            // There's no reliable way to estimate maxFALL here
            hint.hdr.max_fall = 0;
        }
        if (hint.hdr.max_cll && hint.hdr.max_fall > hint.hdr.max_cll)
            hint.hdr.max_fall = 0;
        apply_target_contrast(p, &hint, hint.hdr.min_luma);
        if (p->icc_profile)
            hint = p->icc_profile->csp;
        if (opts->icc_opts->icc_use_luma) {
            p->icc_params.max_luma = 0.0f;
        } else {
            pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                .color    = &hint,
                .metadata = PL_HDR_METADATA_HDR10, // use only static HDR nits
                .scaling  = PL_HDR_NITS,
                .out_max  = &p->icc_params.max_luma,
            ));
        }
        pl_icc_update(p->pllog, &p->icc_profile, NULL, &p->icc_params);
        // Update again after possible max_luma change
        if (p->icc_profile)
            hint = p->icc_profile->csp;
        *out_hint = hint;
        return MPPL_VIDEO_HINT_SET;
    }

    return hint_status == GL_TARGET_HINT_NO_SOURCE
           ? MPPL_VIDEO_HINT_KEEP : MPPL_VIDEO_HINT_NONE;
}

bool mppl_video_get_hdr_metadata(struct mppl_video *p, struct pl_hdr_metadata *out)
{
    return pl_renderer_get_hdr_metadata(p->rr, out);
}

bool mppl_video_take_source_capture_error(struct mppl_video *p)
{
    bool failed = p->source_capture_failed;
    p->source_capture_failed = false;
    return failed;
}

void mppl_video_skip_frame(struct mppl_video *p, struct vo_frame *frame)
{
    struct frame_params fpar = p->frame_params;
    if (frame->current) {
        // Advance the queue state to the current PTS to discard unused frames
        struct pl_queue_params qparams = *pl_queue_params(
            .pts = frame_queue_pts(p, frame) + fpar.pts_offset,
            .radius = fpar.motion ? 1.0 : pl_frame_mix_radius(&fpar.params),
            .vsync_duration = fpar.can_interpolate ? frame->ideal_frame_vsync_duration : 0,
            .drift_compensation = 0,
        );
        pl_queue_update(p->queue, NULL, &qparams);
    }
}

// Render a frame to a target. hint is the color space requested for the
// target when hinting is in use, NULL otherwise.
bool mppl_video_render_frame(struct mppl_video *p, struct vo_frame *frame,
                             const struct pl_swapchain_frame *swframe, int fb_depth,
                             const struct pl_color_space *hint,
                             bool external_osd,
                             struct mp_image_params *target_params,
                             bool *rendered_video, bool *backend_error)
{
    *rendered_video = false;
    *backend_error = false;
    p->fb_depth = fb_depth;
    pl_options pars = p->pars;
    pl_gpu gpu = p->gpu;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    struct frame_params fpar = p->frame_params;
    struct pl_render_params params = fpar.params;
    bool can_interpolate = fpar.can_interpolate;
    double pts_offset = fpar.pts_offset;

    bool target_unknown;
    float target_ref_luma;
    struct pl_color_space target_csp = get_target_csp(p, &target_unknown, &target_ref_luma);

    bool valid = false;
    p->is_interpolated = false;

    // Calculate target
    struct pl_frame target;
    pl_frame_from_swapchain(&target, swframe);
    bool strict_sw_params = hint && opts->target_hint_strict;
    apply_target_options(p, &target, hint ? hint->hdr.min_luma : target_csp.hdr.min_luma,
                         strict_sw_params, target_ref_luma, &target_csp);
    // Use display luminance only for an actual HDR surface. A fallback SDR
    // swapchain must keep its own white point, even for PQ source material.
    if (p->next_opts->android_dovi_peak >= PL_COLOR_SDR_WHITE &&
        !opts->target_peak && p->ra_ctx->vo->extra.android_dovi_p5 &&
        pl_color_transfer_is_hdr(target.color.transfer))
    {
        target.color.hdr.max_luma = p->next_opts->android_dovi_peak;
    }
    bool clip_gamut = pl_primaries_valid(&target.color.hdr.prim);
    clip_gamut = clip_gamut && target.color.transfer != PL_COLOR_TRC_SCRGB;
    if (clip_gamut) {
        // Ensure resulting gamut still fits inside container
        target.color.hdr.prim = pl_primaries_clip(&target.color.hdr.prim,
                                    pl_raw_primaries_get(target.color.primaries));
    }
    if (target.color.transfer == PL_COLOR_TRC_SRGB && frame->current &&
        ((opts->sdr_adjust_gamma == 0 && opts->target_trc == PL_COLOR_TRC_UNKNOWN) ||
         opts->sdr_adjust_gamma == -1))
    {
        enum pl_color_transfer image_trc = get_image_csp(p, frame->current).transfer;
        switch (image_trc) {
        case PL_COLOR_TRC_BT_1886:
        case PL_COLOR_TRC_GAMMA22:
        case PL_COLOR_TRC_SRGB:
            target.color.transfer = image_trc;
        }
    }
    if (target.color.transfer == PL_COLOR_TRC_SRGB) {
        // sRGB reference display is pure 2.2 power function, see IEC 61966-2-1-1999.
        if (opts->treat_srgb_as_power22 & 2)
            target.color.transfer = PL_COLOR_TRC_GAMMA22;
        if (opts->treat_srgb_as_power22 & 4 && frame->current && image_icc_srgb(p, frame->current))
            target.color.transfer = PL_COLOR_TRC_SRGB;

        // TODO: Vulkan on Wayland currently interprets VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
        // in ambiguous way, depending if compositor advertises sRGB support.
        // There is currently no clear path forward to resolve this ambiguity.
        // Depending how it's resolved in Wayland Protocol, Mesa, things will
        // change.
        // See: <https://gitlab.freedesktop.org/wayland/wayland-protocols/-/merge_requests/456>
#ifdef _WIN32
        // Windows uses the sRGB piecewise function. Send piecewise sRGB to
        // Windows in HDR mode so that it can be converted to PQ, the same way
        // as mpv does internally. Note that in SDR mode, even with ACM enabled,
        // Windows assumes the display is sRGB. It doesn't perform gamma
        // conversion, or any conversions would roundtrip back to sRGB.
        // In which case the EOTF depends on the display.
        // Ideally, compositors would agree on how to handle sRGB, but I’ll
        // leave that part of the story for the reader to explore.
        // Note: Older Windows versions, without ACM, were not able to convert
        // sRGB to PQ output. We are not concerned about this case, as it would
        // look wrong anyway.
        bool target_pq = !target_unknown && target_csp.transfer == PL_COLOR_TRC_PQ;
        if (opts->treat_srgb_as_power22 & 4 && target_pq)
            target.color.transfer = PL_COLOR_TRC_SRGB;
#endif
    }
    apply_crop(&target, p->dst, swframe->fbo->params.w, swframe->fbo->params.h);
    update_tm_viz(&pars->color_map_params, &target);

    struct pl_frame_mix mix = {0};
    const uint64_t *view_signatures = NULL;
    if (frame->current) {
        // Update queue state
        double pts = frame_queue_pts(p, frame);
        double output_pts = frame->current->pts + pts_offset;
        if (can_interpolate)
            output_pts = motion_output_pts(p, frame, output_pts, pts);
        // The motion clock runs on source time. Translate its result to queue PTS.
        output_pts += pts - frame->current->pts;
        struct pl_queue_params qparams = *pl_queue_params(
            .pts = output_pts,
            .radius = fpar.motion ? 1.0 : pl_frame_mix_radius(&params),
            .vsync_duration = can_interpolate || fpar.time_fields
                ? frame->ideal_frame_vsync_duration : 0,
            .interpolation_threshold = queue_interpolation_threshold(
                fpar.motion && can_interpolate, opts->interpolation_threshold),
            .drift_compensation = 0,
        );

        // Depending on the vsync ratio, we may be up to half of the vsync
        // duration before the current frame time. This works fine because
        // pl_queue will have this frame, unless it's after a reset event. In
        // this case, start from the first available frame.
        struct pl_source_frame first;
        if (pl_queue_peek(p->queue, 0, &first) && qparams.pts < first.pts) {
            if (first.pts != pts)
                MP_VERBOSE(p, "Current PTS(%f) != VPTS(%f)\n", pts, first.pts);
            MP_VERBOSE(p, "Clamping first frame PTS from %f to %f\n", qparams.pts, first.pts);
            qparams.pts = first.pts;
        }
        p->last_pts = qparams.pts;

        p->hwdec_map_retry = false;
        p->hwdec_map_failed = false;
        switch (pl_queue_update(p->queue, &mix, &qparams)) {
        case PL_QUEUE_ERR:
            if (p->hwdec_map_retry) {
                MP_VERBOSE(p, "Deferring render queue update until the "
                               "hardware surface is ready.\n");
            } else {
                MP_ERR(p, "Failed updating frames!\n");
                if (p->hwdec_map_failed &&
                    deferred_hwdec_path_active(p))
                    *backend_error = true;
            }
            goto done;
        case PL_QUEUE_EOF:
            abort(); // we never signal EOF
        case PL_QUEUE_MORE:
            // This is expected to happen semi-frequently near the start and
            // end of a file, so only log it at high verbosity and move on.
            if (!frame->still)
                MP_DBG(p, "Render queue underrun.\n");
            break;
        case PL_QUEUE_OK:
            break;
        }

        // Update source crop and overlays on all existing frames. We
        // technically own the `pl_frame` struct so this is kosher. This could
        // be partially avoided by instead flushing the queue on resizes, but
        // doing it this way avoids unnecessarily re-uploading frames.
        view_signatures = mix.signatures;
        if (frame->redraw && opts->blend_subs && !external_osd)
            p->osd_sync++;
        for (int i = 0; i < mix.num_frames; i++) {
            struct pl_frame *image = (struct pl_frame *) mix.frames[i];
            struct mp_image *mpi = image->user_data;
            struct frame_priv *fp = mpi->priv;
            struct pl_rect2df source_bounds =
                apply_source_crop(image, p->src, p->image_params.w,
                                  p->image_params.h, fp);
            if (opts->blend_subs && !external_osd) {
                if (fp->osd_sync < p->osd_sync) {
                    float w = pl_rect_w(opts->blend_subs == BLEND_SUBS_VIDEO ? image->crop : target.crop);
                    float h = pl_rect_h(opts->blend_subs == BLEND_SUBS_VIDEO ? image->crop : target.crop);
                    float rx = w / pl_rect_w(image->crop);
                    float ry = h / pl_rect_h(image->crop);
                    struct mp_osd_res res = {
                        .w = w,
                        .h = h,
                        .ml = (source_bounds.x0 - image->crop.x0) * rx,
                        .mr = (image->crop.x1 - source_bounds.x1) * rx,
                        .mt = (source_bounds.y0 - image->crop.y0) * ry,
                        .mb = (image->crop.y1 - source_bounds.y1) * ry,
                        .display_par = 1.0,
                    };
                    enum pl_overlay_coords rel = opts->blend_subs == BLEND_SUBS_VIDEO
                        ? PL_OVERLAY_COORDS_SRC_CROP : PL_OVERLAY_COORDS_DST_CROP;
                    stats_time_start(p->stats, "osd-blend-update");
                    update_overlays(p, res, OSD_DRAW_SUB_ONLY,
                                    rel, &fp->subs, image, mpi, image,
                                    mpi->params.stereo3d, get_ref_luma(p));
                    stats_time_end(p->stats, "osd-blend-update");
                    fp->osd_sync = p->osd_sync;
                }
                image->overlays = fp->subs.overlays;
                image->num_overlays = fp->subs.num_overlays;
            } else {
                // Clear cached subtitles when they are rendered separately.
                image->num_overlays = 0;
                fp->osd_sync = 0;
            }

            // Update the frame signature to include the current OSD sync
            // value, in order to disambiguate between identical frames with
            // modified OSD. Shift the OSD sync value by a lot to avoid
            // collisions with low signature values.
            MP_TARRAY_GROW(p, p->render_signatures, i);
            p->render_signatures[i] = view_signatures[i] ^ (fp->osd_sync << 48);
        }
        mix.signatures = p->render_signatures;

        // Update dynamic hook parameters
        for (int i = 0; i < pars->params.num_hooks; i++)
            update_hook_opts_dynamic(p, p->hooks[i], frame->current, &params);
    }

    if (!external_osd) {
        // The overlays of the target are rendered with the nearest frame as reference.
        stats_time_start(p->stats, "osd-update");
        update_overlays(p, p->osd_res,
                        (frame->current && opts->blend_subs) ? OSD_DRAW_OSD_ONLY : 0,
                        PL_OVERLAY_COORDS_DST_FRAME, &p->osd_state, &target, frame->current,
                        pl_frame_mix_nearest(&mix),
                        frame->current ? frame->current->params.stereo3d : 0, get_ref_luma(p));
        stats_time_end(p->stats, "osd-update");
    }

    // Render frame
    stats_time_start(p->stats, "render");
    int motion_result;
    bool render_ok = render_source_mix(p, frame, &mix, view_signatures, &target, &params,
                                       can_interpolate, &motion_result);
    stats_time_end(p->stats, "render");
    bool require_fel = frame->current && frame->current->hw_device_ref;
    bool require_mapping = require_fel ||
                           (frame->current && frame->current->params.dovi_mapping_required);
    if (require_mapping && render_ok &&
        (pl_renderer_get_errors(p->rr).errors &
         (PL_RENDER_ERR_SAMPLING | PL_RENDER_ERR_FBO)))
        render_ok = false;
    if (!render_ok) {
        if (p->motion)
            p->motion_state = MOTION_ERROR;
        MP_ERR(p, "Failed rendering frame!\n");
        if (require_mapping || motion_result < 0 || deferred_hwdec_path_active(p))
            *backend_error = true;
        goto done;
    }
    if (p->motion && motion_result > 0)
        p->motion_state = MOTION_ACTIVE;

    struct pl_frame ref_frame;
    pl_frames_infer_mix(p->rr, &mix, &target, &ref_frame);

    *target_params = (struct mp_image_params){
        .imgfmt_name = swframe->fbo->params.format
                        ? swframe->fbo->params.format->name : NULL,
        .w = mp_rect_w(p->dst),
        .h = mp_rect_h(p->dst),
        .color = target.color,
        .repr = target.repr,
        .rotate = target.rotation,
    };

#if PL_API_VER >= 367
    if (require_fel && ref_frame.enhancement_layer &&
        (++p->dovi_fel_rendered - 1) % 128 == 0) {
        MP_VERBOSE(p, "Profile 7 FEL rendered=%" PRIu64 " pts=%.6f\n",
                   p->dovi_fel_rendered, frame->current->pts);
    }
#endif
    p->is_interpolated = p->motion ? motion_result > 0
                                 : pts_offset != 0 && mix.num_frames > 1;
    valid = true;
    *rendered_video = mix.num_frames > 0;
    // fall through

done:
    if (!valid)
        pl_tex_clear(gpu, swframe->fbo, (float[4]){0.0, 0.0, 0.0, 1.0});

    pl_gpu_flush(gpu);
    *backend_error |= mppl_video_take_source_capture_error(p);
    return valid;
}

bool mppl_video_check_format(struct mppl_video *p, int format)
{
    struct ra_hwdec *hwdec = ra_hwdec_get(&p->hwdec_ctx, format);
    if (hwdec) {
        const struct ra_hwdec_mapper_driver *mapper = hwdec->driver->mapper;
        bool direct_external =
            hwdec_driver_uses_deferred_dst_params(p, mapper);
        const struct gl_video_opts *opts = p->opts_cache->opts;
        if (direct_external && opts->interpolation && !p->motion_fps) {
            MP_WARN(p, "Vulkan external-format MediaCodec frames do not "
                        "support interpolation; using a copy path.\n");
            return false;
        }
        if (direct_external &&
            opts->scaler[SCALER_CSCALE].kernel.function != SCALER_INHERIT) {
            MP_WARN(p, "Vulkan external-format MediaCodec frames use the "
                        "device YCbCr sampler; using a copy path for --cscale.\n");
            return false;
        }
        if (direct_external) {
            const enum pl_hook_stage plane_hooks =
                PL_HOOK_LUMA_INPUT |
                PL_HOOK_CHROMA_INPUT |
                PL_HOOK_CHROMA_SCALED;
            for (int n = 0; n < p->pars->params.num_hooks; n++) {
                if (p->pars->params.hooks[n]->stages & plane_hooks) {
                    MP_WARN(p, "Vulkan external-format MediaCodec frames do "
                                "not expose separate luma/chroma planes; using "
                                "a copy path for the configured shader.\n");
                    return false;
                }
            }
        }
        return true;
    }
    for (int n = 0; n < p->hwdec_ctx.num_hwdecs; n++) {
        struct ra_hwdec *endpoint = p->hwdec_ctx.hwdecs[n];
        if (endpoint->role == HWDEC_ROLE_DOVI_BL &&
            ra_hwdec_test_format(endpoint, format))
            return dovi_fel_render_options_ok(p);
    }

    bool supported = format_supported(p, format, false);
    if (!supported)
        supported = format_supported(p, format, true);

    return supported;
}

void mppl_video_resize(struct mppl_video *p, struct mp_rect src, struct mp_rect dst,
                       struct mp_osd_res osd)
{
    if (mp_rect_equals(&p->src, &src) &&
        mp_rect_equals(&p->dst, &dst) &&
        osd_res_equals(p->osd_res, osd))
        return;

    p->osd_sync++;
    p->osd_res = osd;
    p->src = src;
    p->dst = dst;
}

void mppl_video_config(struct mppl_video *p, struct mp_image_params *params)
{
    p->image_params = *params;
}

// Takes over ownership of `icc`. Can be used to unload profile (icc.len == 0)
bool mppl_video_set_icc_profile(struct mppl_video *p, struct bstr icc)
{
    struct pl_icc_profile profile = {
        .data = icc.start,
        .len  = icc.len,
    };

    pl_icc_profile_compute_signature(&profile);

    bool ok = pl_icc_update(p->pllog, &p->icc_profile, &profile, &p->icc_params);
    talloc_free(icc.start);
    return ok;
}

bool mppl_video_icc_auto_enabled(struct mppl_video *p)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    return opts->icc_opts && opts->icc_opts->profile_auto && !p->icc_path;
}

void mppl_video_screenshot(struct mppl_video *p, struct voctrl_screenshot *args)
{
    pl_options pars = p->pars;
    pl_gpu gpu = p->gpu;
    pl_tex fbo = NULL;
    args->res = NULL;

    update_options(p);
    struct pl_render_params params = pars->params;
    params.info_callback = NULL;
    params.skip_caching_single_frame = true;
    params.preserve_mixing_cache = false;
    params.frame_mixer = NULL;

    struct pl_peak_detect_params peak_params;
    if (params.peak_detect_params) {
        peak_params = *params.peak_detect_params;
        params.peak_detect_params = &peak_params;
        peak_params.allow_delayed = false;
    }

    // Retrieve the current frame from the frame queue
    struct pl_frame_mix mix;
    enum pl_queue_status status;
    struct pl_queue_params qparams = *pl_queue_params(
        .pts = p->last_pts,
        .drift_compensation = 0,
    );
    status = pl_queue_update(p->queue, &mix, &qparams);
    mp_assert(status != PL_QUEUE_EOF);
    if (status == PL_QUEUE_ERR) {
        MP_ERR(p, "Unknown error occurred while trying to take screenshot!\n");
        return;
    }
    if (!mix.num_frames) {
        MP_ERR(p, "No frames available to take screenshot of, is a file loaded?\n");
        return;
    }

    // Passing an interpolation radius of 0 guarantees that the first frame in
    // the resulting mix is the correct frame for this PTS
    struct pl_frame image = *(struct pl_frame *) mix.frames[0];
    struct mp_image *mpi = image.user_data;

    // Clear reference luminance before taking a screenshot, we want screenshot
    // to be independent of the system reference luminance.
    if (!pl_color_transfer_is_hdr(image.color.transfer))
        image.color.hdr.max_luma = 0;

    // The display profile does not apply to video screenshots either.
    if (!args->scaled && image.color.transfer == PL_COLOR_TRC_SRGB)
        image.color.transfer = get_srgb_input_trc(p, NULL);

    struct mp_rect src = p->src, dst = p->dst;
    struct mp_osd_res osd = p->osd_res;
    if (!args->scaled) {
        int w, h;
        mp_image_params_get_dsize(&mpi->params, &w, &h);
        if (w < 1 || h < 1)
            return;

        int src_w = mpi->params.w;
        int src_h = mpi->params.h;
        src = (struct mp_rect) {0, 0, src_w, src_h};
        dst = (struct mp_rect) {0, 0, w, h};

        if (mp_image_crop_valid(&mpi->params))
            src = mpi->params.crop;

        if (mpi->params.rotate % 180 == 90) {
            MPSWAP(int, w, h);
            MPSWAP(int, src_w, src_h);
        }
        mp_rect_rotate(&src, src_w, src_h, mpi->params.rotate);
        mp_rect_rotate(&dst, w, h, mpi->params.rotate);

        osd = (struct mp_osd_res) {
            .display_par = 1.0,
            .w = mp_rect_w(dst),
            .h = mp_rect_h(dst),
        };
    }

    // Create target FBO, try high bit depth first
    int mpfmt;
    for (int depth = args->high_bit_depth ? 16 : 8; depth; depth -= 8) {
        if (depth == 16) {
            mpfmt = IMGFMT_RGBA64;
        } else {
            mpfmt = p->ra_ctx->opts.want_alpha ? IMGFMT_RGBA : IMGFMT_RGB0;
        }
        pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, depth, depth,
                                 PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
        if (!fmt)
            continue;

        fbo = pl_tex_create(gpu, pl_tex_params(
            .w = osd.w,
            .h = osd.h,
            .format = fmt,
            .blit_dst = true,
            .renderable = true,
            .host_readable = true,
            .storable = fmt->caps & PL_FMT_CAP_STORABLE,
        ));
        if (fbo)
            break;
    }

    if (!fbo) {
        MP_ERR(p, "Failed creating target FBO for screenshot!\n");
        return;
    }

    struct pl_frame target = {
        .repr = pl_color_repr_rgb,
        .num_planes = 1,
        .planes[0] = {
            .texture = fbo,
            .components = 4,
            .component_mapping = {0, 1, 2, 3},
        },
    };

    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (args->scaled) {
        // Apply target LUT, ICC profile and CSP override only in window mode
        apply_target_options(p, &target, 0, false, 0, NULL);
    } else if (args->native_csp) {
        target.color = image.color;
    } else {
        target.color = pl_color_space_srgb;
    }

    // sRGB reference display is pure 2.2 power function, see IEC 61966-2-1-1999.
    // Round-trip back to sRGB if the source is also sRGB. In other cases, we
    // use piecewise sRGB transfer function, as this is likely the be expected
    // for file encoding.
    if (opts->treat_srgb_as_power22 & 1 &&
        target.color.transfer == PL_COLOR_TRC_SRGB &&
        mpi->params.color.transfer == PL_COLOR_TRC_SRGB)
    {
        target.color.transfer = PL_COLOR_TRC_GAMMA22;
    }

    struct frame_priv *fp = mpi->priv;
    struct pl_rect2df source_bounds =
        apply_source_crop(&image, src, mpi->params.w, mpi->params.h, fp);
    apply_crop(&target, dst, fbo->params.w, fbo->params.h);
    update_tm_viz(&pars->color_map_params, &target);

    int osd_flags = 0;
    if (!args->subs)
        osd_flags |= OSD_DRAW_OSD_ONLY;
    if (!args->osd)
        osd_flags |= OSD_DRAW_SUB_ONLY;

    if (opts->blend_subs) {
        float w = pl_rect_w(opts->blend_subs == BLEND_SUBS_VIDEO ? image.crop : target.crop);
        float h = pl_rect_h(opts->blend_subs == BLEND_SUBS_VIDEO ? image.crop : target.crop);
        float rx = w / pl_rect_w(image.crop);
        float ry = h / pl_rect_h(image.crop);
        struct mp_osd_res res = {
            .w = w,
            .h = h,
            .ml = (source_bounds.x0 - image.crop.x0) * rx,
            .mr = (image.crop.x1 - source_bounds.x1) * rx,
            .mt = (source_bounds.y0 - image.crop.y0) * ry,
            .mb = (image.crop.y1 - source_bounds.y1) * ry,
            .display_par = 1.0,
        };
        enum pl_overlay_coords rel = opts->blend_subs == BLEND_SUBS_VIDEO
            ? PL_OVERLAY_COORDS_SRC_CROP : PL_OVERLAY_COORDS_DST_CROP;
        update_overlays(p, res, osd_flags,
                        rel, &fp->subs, &image, mpi, &image,
                        mpi->params.stereo3d, 0);
        fp->osd_sync = 0;
    } else {
        // Disable overlays when blend_subs is disabled
        update_overlays(p, osd, osd_flags, PL_OVERLAY_COORDS_DST_FRAME,
                        &p->osd_state, &target, mpi, &image,
                        mpi->params.stereo3d, 0);
        image.num_overlays = 0;
    }

    if (!pl_render_image(p->rr, &image, &target, &params)) {
        MP_ERR(p, "Failed rendering frame!\n");
        goto done;
    }

    args->res = mp_image_alloc(mpfmt, fbo->params.w, fbo->params.h);
    if (!args->res)
        goto done;

    args->res->params.color.primaries = target.color.primaries;
    args->res->params.color.transfer = target.color.transfer;
    args->res->params.repr.levels = target.repr.levels;
    args->res->params.color.hdr = target.color.hdr;
    if (args->scaled)
        args->res->params.p_w = args->res->params.p_h = 1;

    bool ok = pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = fbo,
        .ptr = args->res->planes[0],
        .row_pitch = args->res->stride[0],
    ));

    if (!ok)
        TA_FREEP(&args->res);

    // fall through
done:
    pl_tex_destroy(gpu, &fbo);
}

static inline void copy_frame_info_to_mp(struct frame_info *pl,
                                         struct mp_frame_perf *mp,
                                         struct mp_pass_perf *hwdec_perf,
                                         struct mp_pass_perf *sw_upload_perf)
{
    static_assert(MP_ARRAY_SIZE(pl->info) == MP_ARRAY_SIZE(mp->perf), "");
    mp_assert(pl->count <= VO_PASS_PERF_MAX);

    struct mp_pass_perf *perf = mp->perf;
    char (*desc)[VO_PASS_DESC_MAX_LEN] = mp->desc;
    struct mp_pass_perf *perf_end = perf + VO_PASS_PERF_MAX;

    if (hwdec_perf && hwdec_perf->count > 0) {
        *perf++ = *hwdec_perf;
        snprintf(*desc, sizeof(*desc), "map frame (hwdec)");
        desc++;
    }

    if (sw_upload_perf && sw_upload_perf->count > 0) {
        *perf++ = *sw_upload_perf;
        snprintf(*desc, sizeof(*desc), "upload frame");
        desc++;
    }

    for (int i = 0; i < pl->count && perf < perf_end; ++i) {
        const struct pl_dispatch_info *pass = &pl->info[i];

        static_assert(VO_PERF_SAMPLE_COUNT >= MP_ARRAY_SIZE(pass->samples), "");
        mp_assert(pass->num_samples <= MP_ARRAY_SIZE(pass->samples));

        perf->count = MPMIN(pass->num_samples, VO_PERF_SAMPLE_COUNT);
        memcpy(perf->samples, pass->samples, perf->count * sizeof(pass->samples[0]));
        perf->last = pass->last;
        perf->peak = pass->peak;
        perf->avg = pass->average;

        strncpy(*desc, pass->shader->description, sizeof(*desc) - 1);
        (*desc)[sizeof(*desc) - 1] = '\0';
        perf++;
        desc++;
    }

    mp->count = perf - mp->perf;
}

static bool want_alpha(const struct gl_video_opts *gl_opts, const struct gl_next_opts *next_opts)
{
    bool border_alpha = (next_opts->border_background == BACKGROUND_COLOR &&
                         gl_opts->background_color.a != 255) ||
                         next_opts->border_background == BACKGROUND_NONE;
    return (gl_opts->background == BACKGROUND_COLOR &&
            gl_opts->background_color.a != 255) ||
            gl_opts->background == BACKGROUND_NONE ||
            border_alpha;
}

bool mppl_video_want_alpha(struct mppl_video *p)
{
    return want_alpha(p->opts_cache->opts, p->next_opts);
}

// For the context, which is created before the renderer and its option cache
bool mppl_video_opts_want_alpha(struct mpv_global *global)
{
    void *tmp = talloc_new(NULL);
    bool res = want_alpha(mp_get_config_group(tmp, global, &gl_video_conf),
                          mp_get_config_group(tmp, global, &gl_next_conf));
    talloc_free(tmp);
    return res;
}

void mppl_video_reload_options(struct mppl_video *p)
{
    update_options(p);
}

void mppl_video_configure_queue(struct mppl_video *p, struct vo *vo)
{
    // pl_queue also retains past frames for the symmetric mixing window,
    vo_set_queue_params(vo, 0, p->req_frames, 2 * p->req_frames - 1);
}

void mppl_video_report_motion_stats(struct mppl_video *p, bool submitted)
{
    if (!p->motion_fps)
        return;
    p->motion_submitted += submitted;
    if (!p->motion)
        return;
    int64_t now = mp_time_ns();
    double elapsed = (now - p->motion_stats_time) / 1e9;
    if (elapsed < 5)
        return;
    struct mp_motion_stats stats = mp_motion_get_stats(p->motion);
    MP_INFO(p, "Motion interpolation: target=%d source_captures=%.2f/s "
                "synthesis_submits=%.2f/s swapchain_submits=%.2f/s "
                "analyzed_pairs=%"PRIu64" repeated_outputs=%"PRIu64"\n",
            p->motion_fps,
            (p->motion_captured - p->motion_last_captured) / elapsed,
            (stats.generated_frames - p->motion_last_generated) / elapsed,
            (p->motion_submitted - p->motion_last_submitted) / elapsed,
            stats.analyzed_pairs, stats.repeated_frames);
    MP_INFO(p, "Motion GPU means: capture=%.3f coarse-pass=%.3f refinement-pass=%.3f "
                "evidence-pass=%.3f reconstruction-pass=%.3f "
                "warp-pass=%.3f synthesis=%.3f translation-cost=%.3f "
                "translation-select=%.3f ms (-1=unavailable)\n",
            stats.capture_ns ? stats.capture_ns / 1e6 : -1.0,
            stats.coarse_ns ? stats.coarse_ns / 1e6 : -1.0,
            stats.refinement_ns ? stats.refinement_ns / 1e6 : -1.0,
            stats.evidence_ns ? stats.evidence_ns / 1e6 : -1.0,
            stats.reconstruction_ns ? stats.reconstruction_ns / 1e6 : -1.0,
            stats.warp_ns ? stats.warp_ns / 1e6 : -1.0,
            stats.synthesis_ns ? stats.synthesis_ns / 1e6 : -1.0,
            stats.translation_cost_ns ? stats.translation_cost_ns / 1e6 : -1.0,
            stats.translation_select_ns ? stats.translation_select_ns / 1e6 : -1.0);
    p->motion_stats_time = now;
    p->motion_last_captured = p->motion_captured;
    p->motion_last_submitted = p->motion_submitted;
    p->motion_last_generated = stats.generated_frames;
}

static const char *motion_state_name(enum motion_state state)
{
    static const char *const names[] = {
        [MOTION_DISABLED] = "disabled",
        [MOTION_READY] = "ready",
        [MOTION_UNSUPPORTED] = "unsupported",
        [MOTION_SOURCE] = "source",
        [MOTION_IDLE] = "idle",
        [MOTION_ACTIVE] = "active",
        [MOTION_ERROR] = "error",
    };
    mp_assert((unsigned)state < MP_ARRAY_SIZE(names));
    return names[state];
}

void mppl_video_get_motion_info(struct mppl_video *p, struct voctrl_motion_info *info)
{
    struct mp_motion_stats stats = mp_motion_get_stats(p->motion);
    *info = (struct voctrl_motion_info) {
        .supported = mp_motion_supported(p->gpu),
        .target_fps = p->motion_fps,
        .state = p->motion && p->paused ? "paused"
               : motion_state_name(p->motion_state),
        .epoch_ns = p->motion_epoch,
        .timestamp_ns = mp_time_ns(),
        .captured = p->motion_captured,
        .analyzed = stats.analyzed_pairs,
        .synthesized = stats.generated_frames,
        .repeated = stats.repeated_frames,
        .submitted = p->motion_submitted,
        .capture_ns = stats.capture_ns,
        .translation_cost_ns = stats.translation_cost_ns,
        .translation_select_ns = stats.translation_select_ns,
        .coarse_ns = stats.coarse_ns,
        .refinement_ns = stats.refinement_ns,
        .evidence_ns = stats.evidence_ns,
        .reconstruction_ns = stats.reconstruction_ns,
        .warp_ns = stats.warp_ns,
        .synthesis_ns = stats.synthesis_ns,
        .analysis_width = stats.analysis_width,
        .analysis_height = stats.analysis_height,
        .synthesis_width = stats.synthesis_width,
        .synthesis_height = stats.synthesis_height,
    };
}

struct stats_ctx *mppl_video_stats(struct mppl_video *p)
{
    return p->stats;
}

void mppl_video_set_paused(struct mppl_video *p, bool paused)
{
    p->paused = paused;
}

bool mppl_video_showing_interpolated_frame(struct mppl_video *p)
{
    return p->is_interpolated;
}

uint64_t mppl_video_get_dovi_fel_rendered(struct mppl_video *p)
{
    return p->dovi_fel_rendered;
}

void mppl_video_reset(struct mppl_video *p)
{
    // Defer until the first new frame (unique ID) actually arrives
    clear_pending_frame(p);
    reset_source_peak(p);
    p->want_seek_reset = true;
    p->reset_map_failed_id = 0;
}

// Drop the queued frames and what was mapped for them.
void mppl_video_flush(struct mppl_video *p)
{
    reset_queue(p);
    clear_source_frames(p);
    reset_source_peak(p);
    slot_uninit(p, &p->hwdec);
    slot_uninit(p, &p->el_hwdec);
}

void mppl_video_perfdata(struct mppl_video *p, struct voctrl_performance_data *perf)
{
    copy_frame_info_to_mp(&p->perf_fresh, &perf->fresh, &p->hwdec.perf, &p->sw_upload_perf);
    copy_frame_info_to_mp(&p->perf_redraw, &perf->redraw, NULL, NULL);
    copy_frame_info_to_mp(&p->perf_motion, &perf->motion, NULL, NULL);
}

void mppl_video_load_hwdecs(struct mppl_video *p, struct mp_hwdec_devices *devs,
                            struct hwdec_imgfmt_request *params)
{
    if (params->role != HWDEC_ROLE_DEFAULT) {
#if !defined(PL_HAVE_DOVI) || PL_API_VER < 367
        MP_ERR(p, "Profile 7 FEL requires libplacebo enhancement-layer support.\n");
        return;
#endif
        if (!dovi_fel_render_options_ok(p))
            return;
    }
    ra_hwdec_ctx_load_fmt(&p->hwdec_ctx, devs, params);
}

static char *cache_filepath(void *ta_ctx, char *dir, const char *prefix, uint64_t key)
{
    bstr filename = {0};
    bstr_xappend_asprintf(ta_ctx, &filename, "%s_%016" PRIx64, prefix, key);
    return mp_path_join_bstr(ta_ctx, bstr0(dir), filename);
}

static pl_cache_obj cache_load_obj(void *p, uint64_t key)
{
    struct cache *c = p;
    void *ta_ctx = talloc_new(NULL);
    pl_cache_obj obj = {0};

    if (!c->dir)
        goto done;

    char *filepath = cache_filepath(ta_ctx, c->dir, c->name, key);
    if (!filepath)
        goto done;

    if (stat(filepath, &(struct stat){0}))
        goto done;

    int64_t load_start = mp_time_ns();
    struct bstr data = stream_read_file(filepath, ta_ctx, c->global, STREAM_MAX_READ_SIZE);
    int64_t load_end = mp_time_ns();
    MP_DBG(c, "%s: key(%" PRIx64 "), size(%zu), load time(%.3f ms)\n",
           __func__, key, data.len,
           MP_TIME_NS_TO_MS(load_end - load_start));

    obj = (pl_cache_obj){
        .key = key,
        .data = talloc_steal(NULL, data.start),
        .size = data.len,
        .free = talloc_free,
    };

done:
    talloc_free(ta_ctx);
    return obj;
}

static void cache_save_obj(void *p, pl_cache_obj obj)
{
    const struct cache *c = p;
    void *ta_ctx = talloc_new(NULL);

    if (!c->dir)
        goto done;

    char *filepath = cache_filepath(ta_ctx, c->dir, c->name, obj.key);
    if (!filepath)
        goto done;

    if (!obj.data || !obj.size) {
        unlink(filepath);
        goto done;
    }

    // Don't save if already exists
    struct stat st;
    if (!stat(filepath, &st) && st.st_size == obj.size) {
        MP_DBG(c, "%s: key(%"PRIx64"), size(%zu)\n", __func__, obj.key, obj.size);
        goto done;
    }

    int64_t save_start = mp_time_ns();
    mp_save_to_file(filepath, obj.data, obj.size);
    int64_t save_end = mp_time_ns();
    MP_DBG(c, "%s: key(%" PRIx64 "), size(%zu), save time(%.3f ms)\n",
           __func__, obj.key, obj.size,
           MP_TIME_NS_TO_MS(save_end - save_start));

done:
    talloc_free(ta_ctx);
}

static void cache_init(struct mppl_video *p, struct cache *cache, size_t max_size,
                       const char *dir_opt)
{
    const char *name = cache == &p->shader_cache ? "shader" : "icc";
    const size_t limit = cache == &p->shader_cache ? 128 << 20 : 1536 << 20;

    char *dir;
    if (dir_opt && dir_opt[0]) {
        dir = mp_get_user_path(p, p->global, dir_opt);
    } else {
        dir = mp_find_user_file(p, p->global, "cache", "");
    }
    if (!dir || !dir[0])
        return;

    mp_mkdirp(dir);
    *cache = (struct cache){
        .log        = p->log,
        .global     = p->global,
        .dir        = dir,
        .name       = name,
        .size_limit = limit,
        .cache = pl_cache_create(pl_cache_params(
            .log = p->pllog,
            .get = cache_load_obj,
            .set = cache_save_obj,
            .priv = cache
        )),
    };
}

struct file_entry {
    char *filepath;
    size_t size;
    time_t atime;
};

static int compare_atime(const void *a, const void *b)
{
    return (((struct file_entry *)b)->atime - ((struct file_entry *)a)->atime);
}

static void cache_uninit(struct mppl_video *p, struct cache *cache)
{
    if (!cache->cache)
        return;

    void *ta_ctx = talloc_new(NULL);
    struct file_entry *files = NULL;
    size_t num_files = 0;
    mp_assert(cache->dir);
    mp_assert(cache->name);

    DIR *d = opendir(cache->dir);
    if (!d)
        goto done;

    struct dirent *dir;
    while ((dir = readdir(d)) != NULL) {
        char *filepath = mp_path_join(ta_ctx, cache->dir, dir->d_name);
        if (!filepath)
            continue;
        struct stat filestat;
        if (stat(filepath, &filestat))
            continue;
        if (!S_ISREG(filestat.st_mode))
            continue;
        bstr fname = bstr0(dir->d_name);
        if (!bstr_eatstart0(&fname, cache->name))
            continue;
        if (!bstr_eatstart0(&fname, "_"))
            continue;
        if (fname.len != 16) // %016x
            continue;
        MP_TARRAY_APPEND(ta_ctx, files, num_files,
                         (struct file_entry){
                             .filepath = filepath,
                             .size     = filestat.st_size,
                             .atime    = filestat.st_atime,
                         });
    }
    closedir(d);

    if (!num_files)
        goto done;

    qsort(files, num_files, sizeof(struct file_entry), compare_atime);

    time_t t = time(NULL);
    size_t cache_size = 0;
    size_t cache_limit = cache->size_limit ? cache->size_limit : SIZE_MAX;
    for (int i = 0; i < num_files; i++) {
        // Remove files that exceed the size limit but are older than one day.
        // This allows for temporary maintaining a larger cache size while
        // adjusting the configuration. The cache will be cleared the next day
        // for unused entries. We don't need to be overly aggressive with cache
        // cleaning; in most cases, it will not grow much, and in others, it may
        // actually be useful to cache more.
        cache_size += files[i].size;
        double rel_use = difftime(t, files[i].atime);
        if (cache_size > cache_limit && rel_use > 60 * 60 * 24) {
            MP_VERBOSE(p, "Removing %s | size: %9zu bytes | last used: %9d seconds ago\n",
                       files[i].filepath, files[i].size, (int)rel_use);
            unlink(files[i].filepath);
        }
    }

done:
    talloc_free(ta_ctx);
    pl_cache_destroy(&cache->cache);
}

void mppl_video_uninit(struct mppl_video *p)
{
    // Drain any in-flight uploads.
    pl_gpu_finish(p->gpu);

    pl_queue_destroy(&p->queue); // destroy this first
    clear_pending_frame(p);
    clear_source_frames(p);
    mp_motion_destroy(&p->motion);
    for (int i = 0; i < MP_ARRAY_SIZE(p->osd_state.entries); i++)
        pl_tex_destroy(p->gpu, &p->osd_state.entries[i].tex);
    for (int i = 0; i < p->num_sub_tex; i++)
        pl_tex_destroy(p->gpu, &p->sub_tex[i]);
    for (int i = 0; i < p->num_user_hooks; i++)
        pl_mpv_user_shader_destroy(&p->user_hooks[i].hook);

    timer_pool_destroy(p->sw_upload_timer);

    slot_uninit(p, &p->hwdec);
    slot_uninit(p, &p->el_hwdec);
    ra_hwdec_ctx_uninit(&p->hwdec_ctx);

    mp_assert(p->num_dr_buffers == 0);
    mp_mutex_destroy(&p->dr_lock);

    cache_uninit(p, &p->shader_cache);
    cache_uninit(p, &p->icc_cache);

    pl_lut_free(&p->next_opts->image_lut.lut);
    pl_lut_free(&p->next_opts->lut.lut);
    pl_lut_free(&p->next_opts->target_lut.lut);

    pl_icc_close(&p->icc_profile);
    pl_icc_close(&p->image_icc);
    pl_renderer_destroy(&p->rr);
    pl_source_peak_state_destroy(&p->source_peak);
    pl_dispatch_destroy(&p->hwdec_dispatch);

    for (int i = 0; i < VO_PASS_PERF_MAX; ++i) {
        pl_shader_info_deref(&p->perf_fresh.info[i].shader);
        pl_shader_info_deref(&p->perf_redraw.info[i].shader);
        pl_shader_info_deref(&p->perf_motion.info[i].shader);
    }

    pl_options_free(&p->pars);
    talloc_free(p);
}

struct mppl_video *mppl_video_init(struct mp_log *log, struct mpv_global *global,
                                   struct gpu_ctx *ctx)
{
    struct mppl_video *p = talloc_zero(NULL, struct mppl_video);
    p->opts_cache = m_config_cache_alloc(p, global, &gl_video_conf);
    p->next_opts_cache = m_config_cache_alloc(p, global, &gl_next_conf);
    p->next_opts = p->next_opts_cache->opts;
    p->video_eq = mp_csp_equalizer_create(p, global);
    p->global = global;
    p->log = log;
    p->stats = stats_ctx_create(p, global, "vo/gpu-next");
    p->ra_ctx = ctx->ra_ctx;
    p->pllog = ctx->pllog;
    p->gpu = ctx->gpu;
    mp_mutex_init(&p->dr_lock);

    struct gl_video_opts *gl_opts = p->opts_cache->opts;
    if (gl_opts->shader_cache)
        cache_init(p, &p->shader_cache, 10 << 20, gl_opts->shader_cache_dir);
    if (gl_opts->icc_opts->cache)
        cache_init(p, &p->icc_cache, 20 << 20, gl_opts->icc_opts->cache_dir);

    pl_gpu_set_cache(p->gpu, p->shader_cache.cache);
    p->rr = pl_renderer_create(p->pllog, p->gpu);
    p->source_peak = pl_source_peak_state_create(p->pllog, p->gpu);
    p->source_epoch = 1;
    p->motion_views = mp_motion_hdr_supported(p->gpu);
    p->queue = pl_queue_create(p->gpu);
    p->osd_fmt[SUBBITMAP_LIBASS] = pl_find_named_fmt(p->gpu, "r8");
    p->osd_fmt[SUBBITMAP_BGRA] = pl_find_named_fmt(p->gpu, "bgra8");
    p->osd_sync = 1;

    p->pars = pl_options_alloc(p->pllog);
    update_render_options(p);
    if (!p->source_peak || motion_backend_failed(p)) {
        mppl_video_uninit(p);
        return NULL;
    }
    return p;
}

void mppl_video_init_hwdecs(struct mppl_video *p, struct mp_hwdec_devices *devs,
                            bool load_all_by_default)
{
    struct gl_video_opts *gl_opts = p->opts_cache->opts;
    p->hwdec_ctx = (struct ra_hwdec_ctx) {
        .log = p->log,
        .global = p->global,
        .ra_ctx = p->ra_ctx,
    };
    ra_hwdec_ctx_init(&p->hwdec_ctx, devs, gl_opts->hwdec_interop, load_all_by_default);
}

void mppl_video_set_osd_source(struct mppl_video *p, struct osd_state *osd)
{
    p->osd = osd;
}

static const struct pl_filter_config *map_scaler(struct mppl_video *p,
                                                 enum scaler_unit unit)
{
    const struct pl_filter_preset fixed_scalers[] = {
        { "bilinear",       &pl_filter_bilinear },
        { "bicubic_fast",   &pl_filter_bicubic },
        { "nearest",        &pl_filter_nearest },
        { "oversample",     &pl_filter_oversample },
        {0},
    };

    const struct pl_filter_preset fixed_frame_mixers[] = {
        { "linear",         &pl_filter_bilinear },
        { "oversample",     &pl_filter_oversample },
        {0},
    };

    const struct pl_filter_preset *fixed_presets =
        unit == SCALER_TSCALE ? fixed_frame_mixers : fixed_scalers;

    const struct gl_video_opts *opts = p->opts_cache->opts;
    const struct scaler_config *cfg = &opts->scaler[unit];
    struct scaler_config tmp;
    if (cfg->kernel.function == SCALER_INHERIT) {
        tmp = *cfg;
        scaler_conf_merge(&tmp, &opts->scaler[SCALER_SCALE], unit);
        cfg = &tmp;
    }

    const char *kernel_name = m_opt_choice_str(cfg->kernel.functions,
                                               cfg->kernel.function);

    for (int i = 0; fixed_presets[i].name; i++) {
        if (strcmp(kernel_name, fixed_presets[i].name) == 0)
            return fixed_presets[i].filter;
    }

    // Attempt loading filter preset first, fall back to raw filter function
    struct scaler_params *par = &p->scalers[unit];
    const struct pl_filter_preset *preset;
    const struct pl_filter_function_preset *fpreset;
    if ((preset = pl_find_filter_preset(kernel_name))) {
        par->config = *preset->filter;
    } else if ((fpreset = pl_find_filter_function_preset(kernel_name))) {
        par->config = (struct pl_filter_config) {
            .kernel = fpreset->function,
            .params[0] = fpreset->function->params[0],
            .params[1] = fpreset->function->params[1],
        };
    } else {
        MP_ERR(p, "Failed mapping filter function '%s', no libplacebo analog?\n",
               kernel_name);
        return &pl_filter_bilinear;
    }

    const struct pl_filter_function_preset *wpreset;
    if ((wpreset = pl_find_filter_function_preset(
             m_opt_choice_str(cfg->window.functions, cfg->window.function)))) {
        par->config.window = wpreset->function;
        par->config.wparams[0] = wpreset->function->params[0];
        par->config.wparams[1] = wpreset->function->params[1];
    }

    for (int i = 0; i < 2; i++) {
        if (!isnan(cfg->kernel.params[i]))
            par->config.params[i] = cfg->kernel.params[i];
        if (!isnan(cfg->window.params[i]))
            par->config.wparams[i] = cfg->window.params[i];
    }

    par->config.clamp = cfg->clamp;
    if (cfg->antiring > 0.0)
        par->config.antiring = cfg->antiring;
    if (cfg->kernel.blur > 0.0)
        par->config.blur = cfg->kernel.blur;
    if (cfg->kernel.taper > 0.0)
        par->config.taper = cfg->kernel.taper;
    if (cfg->radius > 0.0) {
        if (par->config.kernel->resizable) {
            par->config.radius = cfg->radius;
        } else {
            MP_WARN(p, "Filter radius specified but filter '%s' is not "
                    "resizable, ignoring\n", kernel_name);
        }
    }

    return &par->config;
}

static const struct pl_hook *load_hook(struct mppl_video *p, const char *path)
{
    if (!path || !path[0])
        return NULL;

    for (int i = 0; i < p->num_user_hooks; i++) {
        if (strcmp(p->user_hooks[i].path, path) == 0)
            return p->user_hooks[i].hook;
    }

    char *fname = mp_get_user_path(NULL, p->global, path);
    bstr shader = stream_read_file(fname, p, p->global, 1000000000); // 1GB
    talloc_free(fname);

    const struct pl_hook *hook = NULL;
    if (shader.len)
        hook = pl_mpv_user_shader_parse(p->gpu, shader.start, shader.len);

    MP_TARRAY_APPEND(p, p->user_hooks, p->num_user_hooks, (struct user_hook) {
        .path = talloc_strdup(p, path),
        .hook = hook,
    });

    return hook;
}

static void update_icc_opts(struct mppl_video *p, const struct mp_icc_opts *opts)
{
    if (!opts)
        return;

    if (p->use_embedded_icc != opts->use_embedded) {
        p->use_embedded_icc = opts->use_embedded;
        if (p->source_peak)
            reset_source_peak(p);
        p->want_reset = true;
    }

    if (!opts->profile_auto && !p->icc_path) {
        // Un-set any auto-loaded profiles if icc-profile-auto was disabled
        mppl_video_set_icc_profile(p, (bstr) {0});
    }

    int s_r = 0, s_g = 0, s_b = 0;
    gl_parse_3dlut_size(opts->size_str, &s_r, &s_g, &s_b);
    p->icc_params = pl_icc_default_params;
    p->icc_params.intent = opts->intent;
    p->icc_params.size_r = s_r;
    p->icc_params.size_g = s_g;
    p->icc_params.size_b = s_b;
    p->icc_params.cache = p->icc_cache.cache;

    if (!opts->profile || !opts->profile[0]) {
        // No profile enabled, un-load any existing profiles
        mppl_video_set_icc_profile(p, (bstr) {0});
        TA_FREEP(&p->icc_path);
        return;
    }

    if (p->icc_path && strcmp(opts->profile, p->icc_path) == 0)
        return; // ICC profile hasn't changed

    char *fname = mp_get_user_path(NULL, p->global, opts->profile);
    MP_VERBOSE(p, "Opening ICC profile '%s'\n", fname);
    struct bstr icc = stream_read_file(fname, p, p->global, 100000000); // 100 MB
    talloc_free(fname);
    mppl_video_set_icc_profile(p, icc);

    // Update cached path
    talloc_replace(p, p->icc_path, opts->profile);
}

static void update_lut(struct mppl_video *p, struct user_lut *lut)
{
    if (!lut->opt || !lut->opt[0]) {
        pl_lut_free(&lut->lut);
        TA_FREEP(&lut->path);
        return;
    }

    if (lut->path && strcmp(lut->path, lut->opt) == 0)
        return; // no change

    // Update cached path
    pl_lut_free(&lut->lut);
    talloc_replace(p, lut->path, lut->opt);

    // Load LUT file
    char *fname = mp_get_user_path(NULL, p->global, lut->path);
    MP_VERBOSE(p, "Loading custom LUT '%s'\n", fname);
    const int lut_max_size = 1536 << 20; // 1.5 GiB, matches lut cache limit
    struct bstr lutdata = stream_read_file(fname, NULL, p->global, lut_max_size);
    if (!lutdata.len) {
        MP_ERR(p, "Failed to read LUT data from %s, make sure it's a valid file "
                  "and smaller or equal to %d bytes\n", fname, lut_max_size);
    } else {
        lut->lut = pl_lut_parse_cube(p->pllog, lutdata.start, lutdata.len);
    }
    talloc_free(fname);
    talloc_free(lutdata.start);
}

static void update_hook_opts_dynamic(struct mppl_video *p, const struct pl_hook *hook,
                                     const struct mp_image *mpi,
                                     struct pl_render_params *params)
{
    for (int i = 0; i < hook->num_parameters; i++) {
        double val;
        const struct pl_hook_par *hp = &hook->parameters[i];
        if (!gpu_get_auto_param(mpi, bstr0(hp->name), &val))
            continue;

        if (params) {
            MP_TARRAY_APPEND(p, p->source_parameters,
                             params->num_source_parameters, hp);
            params->source_parameters = p->source_parameters;
        }
        switch (hp->type) {
        case PL_VAR_FLOAT: hp->data->f = (float) val; break;
        case PL_VAR_SINT:  hp->data->i = (int) lrint(val); break;
        case PL_VAR_UINT:  hp->data->u = (unsigned) lrint(val); break;
        }
    }
}

static void update_hook_opts(struct mppl_video *p, char **opts, const char *shaderpath,
                             const struct pl_hook *hook)
{
    for (int i = 0; i < hook->num_parameters; i++) {
        const struct pl_hook_par *hp = &hook->parameters[i];
        memcpy(hp->data, &hp->initial, sizeof(*hp->data));
    }

    if (!opts)
        return;

    struct bstr shadername = mp_strip_ext(mp_basename_bstr(bstr0(shaderpath)));

    for (int n = 0; opts[n * 2]; n++) {
        struct bstr k = bstr0(opts[n * 2 + 0]);
        struct bstr v = bstr0(opts[n * 2 + 1]);
        int pos;
        if ((pos = bstrchr(k, '/')) >= 0) {
            if (!bstr_equals(bstr_splice(k, 0, pos), shadername))
                continue;
            k = bstr_cut(k, pos + 1);
        }

        for (int i = 0; i < hook->num_parameters; i++) {
            const struct pl_hook_par *hp = &hook->parameters[i];
            if (!bstr_equals0(k, hp->name) != 0)
                continue;

            m_option_t opt = {
                .name = hp->name,
            };

            if (hp->names) {
                for (int j = hp->minimum.i; j <= hp->maximum.i; j++) {
                    if (bstr_equals0(v, hp->names[j])) {
                        hp->data->i = j;
                        goto next_hook;
                    }
                }
            }

            switch (hp->type) {
            case PL_VAR_FLOAT:
                opt.type = &m_option_type_float;
                opt.min = hp->minimum.f;
                opt.max = hp->maximum.f;
                break;
            case PL_VAR_SINT:
                opt.type = &m_option_type_int;
                opt.min = hp->minimum.i;
                opt.max = hp->maximum.i;
                break;
            case PL_VAR_UINT:
                opt.type = &m_option_type_int;
                opt.min = MPMIN(hp->minimum.u, INT_MAX);
                opt.max = MPMIN(hp->maximum.u, INT_MAX);
                break;
            }

            if (!opt.type)
                goto next_hook;

            opt.type->parse(p->log, &opt, k, v, hp->data);
            goto next_hook;
        }

    next_hook:;
    }
}

static void update_motion_options(struct mppl_video *p)
{
    int fps = p->next_opts->motion_fps;
#if PL_API_VER >= 418
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // An explicit selection of libplacebo motion takes precedence.
    if (opts->interpolation == INTERPOLATION_MOTION)
        fps = 0;
#endif
    if (p->motion_fps == fps)
        return;
    reset_queue(p);
    mp_motion_destroy(&p->motion);
    p->motion_fps = fps;
    p->motion_state = fps ? MOTION_READY : MOTION_DISABLED;
    p->motion_bypass_reported = false;
    p->motion_captured = p->motion_submitted = 0;
    p->motion_last_captured = p->motion_last_submitted = 0;
    p->motion_last_generated = 0;
    p->motion_epoch = p->motion_stats_time = mp_time_ns();
    if (fps) {
        if (!mp_motion_supported(p->gpu)) {
            p->motion_state = MOTION_UNSUPPORTED;
            MP_INFO(p, "GPU motion interpolation is unsupported on this "
                        "context; passing source frames through.\n");
            return;
        }
        p->motion = mp_motion_create(p->gpu, 480);
        if (!p->motion) {
            p->motion_state = MOTION_ERROR;
            MP_ERR(p, "Failed initializing GPU motion interpolation.\n");
        } else {
            MP_INFO(p, "GPU motion interpolation enabled: target=%d fps, "
                        "analysis<=480 pixels, synthesis=source resolution.\n", fps);
        }
    }
}

static void update_render_options(struct mppl_video *p)
{
    update_motion_options(p);
    pl_options pars = p->pars;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    pars->params.background_color[0] = opts->background_color.r / 255.0;
    pars->params.background_color[1] = opts->background_color.g / 255.0;
    pars->params.background_color[2] = opts->background_color.b / 255.0;
    pars->params.background_transparency = 1 - opts->background_color.a / 255.0;
    pars->params.skip_anti_aliasing = !opts->correct_downscaling;
    pars->params.disable_linear_scaling = !opts->linear_downscaling && !opts->linear_upscaling;
    pars->params.disable_fbos = opts->dumb_mode == 1;

    static const int map_background_types[] = {
        [BACKGROUND_NONE]  = PL_CLEAR_SKIP,
        [BACKGROUND_COLOR] = PL_CLEAR_COLOR,
        [BACKGROUND_TILES] = PL_CLEAR_TILES,
        [BACKGROUND_BLUR]  = PL_CLEAR_BLUR,
    };
    pars->params.background = map_background_types[opts->background];
    pars->params.border = map_background_types[p->next_opts->border_background];
    pars->params.blur_radius = p->next_opts->background_blur_radius;
    pars->params.tile_size = opts->background_tile_size * 2;
    for (int i = 0; i < 2; ++i) {
        pars->params.tile_colors[i][0] = opts->background_tile_color[i].r / 255.0f;
        pars->params.tile_colors[i][1] = opts->background_tile_color[i].g / 255.0f;
        pars->params.tile_colors[i][2] = opts->background_tile_color[i].b / 255.0f;
    }

    pars->params.corner_rounding = p->next_opts->corner_rounding;
    pars->params.correct_subpixel_offsets = !opts->scaler_resizes_only;

    // Map scaler options as best we can
    pars->params.upscaler = map_scaler(p, SCALER_SCALE);
    pars->params.downscaler = map_scaler(p, SCALER_DSCALE);
    pars->params.plane_upscaler = map_scaler(p, SCALER_CSCALE);
    pars->params.frame_mixer = p->motion || (!p->motion_fps && opts->interpolation)
                            ? map_scaler(p, SCALER_TSCALE) : NULL;
#if PL_API_VER >= 418
    pars->params.frame_interp_params =
        opts->interpolation == INTERPOLATION_MOTION ? &pars->frame_interp_params : NULL;
    pars->frame_interp_params = p->next_opts->frame_interp_params;
    pars->frame_interp_params.algo = p->next_opts->frame_interp_algo;
    pars->frame_interp_params.visualize = p->next_opts->frame_interp_visualize;
    // Reset frame interpolation errors before applying new settings.
    pl_renderer_reset_errors(p->rr, &(struct pl_render_errors){
        .errors = PL_RENDER_ERR_FRAME_INTERPOLATION,
    });
#endif

    // Request as many frames as required from the decoder, depending on the
    // speed VPS/FPS ratio libplacebo may need more frames. Request frames up to
    // ratio of 1/2, but only if anti aliasing is enabled.
    int req_frames = 2;
    if (pars->params.frame_mixer) {
        req_frames += ceilf(pl_frame_mix_radius(&pars->params)) *
                      (pars->params.skip_anti_aliasing ? 1 : 2);
    }
    req_frames = MPMIN(VO_MAX_REQ_FRAMES, req_frames);
    p->req_frames = req_frames;

    pars->params.deband_params = opts->deband ? &pars->deband_params : NULL;
    pars->deband_params.iterations = opts->deband_opts->iterations;
    pars->deband_params.radius = opts->deband_opts->range;
    pars->deband_params.threshold = opts->deband_opts->threshold / 16.384;
    pars->deband_params.grain = opts->deband_opts->grain / 8.192;

    pars->params.sigmoid_params = opts->sigmoid_upscaling ? &pars->sigmoid_params : NULL;
    pars->sigmoid_params.center = opts->sigmoid_center;
    pars->sigmoid_params.slope = opts->sigmoid_slope;

    pars->params.peak_detect_params = opts->tone_map.compute_peak >= 0 ? &pars->peak_detect_params : NULL;
    pars->peak_detect_params.smoothing_period = opts->tone_map.decay_rate;
    pars->peak_detect_params.scene_threshold_low = opts->tone_map.scene_threshold_low;
    pars->peak_detect_params.scene_threshold_high = opts->tone_map.scene_threshold_high;
    pars->peak_detect_params.percentile = opts->tone_map.peak_percentile;
    pars->peak_detect_params.allow_delayed = p->next_opts->delayed_peak;

    const struct pl_tone_map_function * const tone_map_funs[] = {
        [TONE_MAPPING_AUTO]     = &pl_tone_map_auto,
        [TONE_MAPPING_CLIP]     = &pl_tone_map_clip,
        [TONE_MAPPING_MOBIUS]   = &pl_tone_map_mobius,
        [TONE_MAPPING_REINHARD] = &pl_tone_map_reinhard,
        [TONE_MAPPING_HABLE]    = &pl_tone_map_hable,
        [TONE_MAPPING_GAMMA]    = &pl_tone_map_gamma,
        [TONE_MAPPING_LINEAR]   = &pl_tone_map_linear,
        [TONE_MAPPING_SPLINE]   = &pl_tone_map_spline,
        [TONE_MAPPING_BT_2390]  = &pl_tone_map_bt2390,
        [TONE_MAPPING_BT_2446A] = &pl_tone_map_bt2446a,
        [TONE_MAPPING_ST2094_40] = &pl_tone_map_st2094_40,
        [TONE_MAPPING_ST2094_10] = &pl_tone_map_st2094_10,
    };

    const struct pl_gamut_map_function * const gamut_modes[] = {
        [GAMUT_AUTO]            = pl_color_map_default_params.gamut_mapping,
        [GAMUT_CLIP]            = &pl_gamut_map_clip,
        [GAMUT_PERCEPTUAL]      = &pl_gamut_map_perceptual,
        [GAMUT_RELATIVE]        = &pl_gamut_map_relative,
        [GAMUT_SATURATION]      = &pl_gamut_map_saturation,
        [GAMUT_ABSOLUTE]        = &pl_gamut_map_absolute,
        [GAMUT_DESATURATE]      = &pl_gamut_map_desaturate,
        [GAMUT_DARKEN]          = &pl_gamut_map_darken,
        [GAMUT_WARN]            = &pl_gamut_map_highlight,
        [GAMUT_LINEAR]          = &pl_gamut_map_linear,
    };

    pars->color_map_params.tone_mapping_function = tone_map_funs[opts->tone_map.curve];
    pars->color_map_params.tone_constants = p->next_opts->tone_constants;

    pars->color_map_params.inverse_tone_mapping = opts->tone_map.inverse;
    pars->color_map_params.contrast_recovery = opts->tone_map.contrast_recovery;
    pars->color_map_params.visualize_lut = opts->tone_map.visualize;
    pars->color_map_params.contrast_smoothness = opts->tone_map.contrast_smoothness;
    pars->color_map_params.gamut_mapping = gamut_modes[opts->tone_map.gamut_mode];
    pars->color_map_params.mastering_clip = opts->tone_map.mastering_clip;
    pars->color_map_params.film_strength = opts->tone_map.film_strength;

    pars->params.dither_params = NULL;
    pars->params.error_diffusion = NULL;

    switch (opts->dither_algo) {
    case DITHER_ERROR_DIFFUSION:
        pars->params.error_diffusion = pl_find_error_diffusion_kernel(opts->error_diffusion);
        if (!pars->params.error_diffusion) {
            MP_WARN(p, "Could not find error diffusion kernel '%s', falling "
                    "back to fruit.\n", opts->error_diffusion);
        }
        MP_FALLTHROUGH;
    case DITHER_ORDERED:
    case DITHER_FRUIT:
        pars->params.dither_params = &pars->dither_params;
        pars->dither_params.method = opts->dither_algo == DITHER_ORDERED
                                ? PL_DITHER_ORDERED_FIXED
                                : PL_DITHER_BLUE_NOISE;
        pars->dither_params.lut_size = opts->dither_size;
        pars->dither_params.temporal = opts->temporal_dither;
        break;
    }

    if (opts->dither_depth < 0) {
        pars->params.dither_params = NULL;
        pars->params.error_diffusion = NULL;
    }

    update_icc_opts(p, opts->icc_opts);

    pars->params.num_hooks = 0;
    const struct pl_hook *hook;
    for (int i = 0; opts->user_shaders && opts->user_shaders[i]; i++) {
        if ((hook = load_hook(p, opts->user_shaders[i]))) {
            MP_TARRAY_APPEND(p, p->hooks, pars->params.num_hooks, hook);
            update_hook_opts(p, opts->user_shader_opts, opts->user_shaders[i], hook);
        }
    }

    pars->params.hooks = p->hooks;

    MP_DBG(p, "Render options updated, flushing renderer cache.\n");
    p->flush_cache = p->paused || !p->next_opts->inter_preserve;
}
