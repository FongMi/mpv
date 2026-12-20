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

#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <stdbool.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/version.h>
#include <libavutil/common.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/pixdesc.h>

#include "mpv_talloc.h"
#include "common/msg.h"
#include "options/m_config.h"
#include "options/options.h"
#include "osdep/threads.h"
#include "misc/bstr.h"
#if HAVE_ANDROID
#include "misc/jni.h"
#endif
#include "common/av_common.h"
#include "common/codecs.h"

#include "video/fmt-conversion.h"

#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "video/hwdec.h"
#include "video/decode/vd_lavc.h"
#include "video/img_format.h"
#include "video/mp_image.h"
#include "video/mp_image_pool.h"
#include "demux/demux.h"
#include "demux/stheader.h"
#include "demux/packet.h"
#include "demux/packet_pool.h"
#include "video/csputils.h"
#include "video/sws_utils.h"
#include "video/out/vo.h"

#include "options/m_option.h"

static void init_avctx(struct mp_filter *vd);
static void uninit_avctx(struct mp_filter *vd);

static int get_buffer2_direct(AVCodecContext *avctx, AVFrame *pic, int flags);
static enum AVPixelFormat get_format_hwdec(struct AVCodecContext *avctx,
                                           const enum AVPixelFormat *pix_fmt);
static int hwdec_opt_help(struct mp_log *log, const m_option_t *opt,
                          struct bstr name);

#define HWDEC_DELAY_QUEUE_COUNT 4
#define HWDEC_WAIT_KEYFRAME_COUNT 96

// Fallback number of extra surfaces for fixed-size hw frame pools, if the
// actual requirement cannot be determined.
#define HWDEC_EXTRA_FRAMES 6

// Surfaces referenced outside of libavcodec on top of what the VO declares
#define HWDEC_EXTRA_INFLIGHT_FRAMES 3

static void set_decoder_avopts(struct mp_log *log, AVCodecContext *avctx,
                               char **kv, bool native_dovi_sink,
                               bool gpu_dovi_mapping)
{
    for (int n = 0; kv && kv[n * 2]; n++) {
        char *option[] = {kv[n * 2], kv[n * 2 + 1], NULL};
        // The active VO, rather than a user avopt or the decoder default,
        // determines whether MediaCodec has a native Dolby Vision sink.
        if (strcmp(option[0], "dovi_sink_support") == 0) {
            mp_verbose(log, "Ignoring user dovi_sink_support=%s; the active "
                            "video output requires %d.\n",
                       option[1], native_dovi_sink);
            continue;
        }
        // Raw Dolby Vision is safe only when both the hardware mapper and the
        // renderer preserve its representation for libplacebo.
        if (strcmp(option[0], "dovi_gpu_mapping_support") == 0) {
            mp_verbose(log, "Ignoring user dovi_gpu_mapping_support=%s; the "
                            "active video output requires %d.\n",
                       option[1], gpu_dovi_mapping);
            continue;
        }
        if (strcmp(option[0], "dovi_fel_layer") == 0) {
            mp_verbose(log, "Ignoring user dovi_fel_layer=%s; "
                            "the active decoder role sets it.\n", option[1]);
            continue;
        }
        mp_set_avopts(log, avctx, option);
    }

    if (av_opt_find(avctx, "dovi_sink_support", NULL, 0,
                    AV_OPT_SEARCH_CHILDREN))
    {
        char *sink_option[] = {
            "dovi_sink_support", native_dovi_sink ? "1" : "0", NULL
        };
        mp_set_avopts(log, avctx, sink_option);
    }
    if (av_opt_find(avctx, "dovi_gpu_mapping_support", NULL, 0,
                    AV_OPT_SEARCH_CHILDREN))
    {
        char *mapping_option[] = {
            "dovi_gpu_mapping_support", gpu_dovi_mapping ? "1" : "0", NULL
        };
        mp_set_avopts(log, avctx, mapping_option);
    }
}

#define OPT_BASE_STRUCT struct vd_lavc_params

struct vd_lavc_params {
    bool fast;
    int film_grain;
    bool show_all;
    int skip_loop_filter;
    int skip_idct;
    int skip_frame;
    int framedrop;
    int threads;
    bool bitexact;
    bool old_x264;
    bool apply_cropping;
    bool check_hw_profile;
    char **avopts;
    char **mediacodec_names;
    int mediacodec_mode;
    bool software_only;
    int dr;
};

static const struct m_opt_choice_alternatives discard_names[] = {
    {"none",        AVDISCARD_NONE},
    {"default",     AVDISCARD_DEFAULT},
    {"nonref",      AVDISCARD_NONREF},
    {"bidir",       AVDISCARD_BIDIR},
    {"nonkey",      AVDISCARD_NONKEY},
    {"all",         AVDISCARD_ALL},
    {0}
};
#define OPT_DISCARD(field) OPT_CHOICE_C(field, discard_names)

const struct m_sub_options vd_lavc_conf = {
    .opts = (const m_option_t[]){
        {"vd-lavc-fast", OPT_BOOL(fast)},
        {"vd-lavc-film-grain", OPT_CHOICE(film_grain,
            {"auto", -1}, {"cpu", 0}, {"gpu", 1})},
        {"vd-lavc-show-all", OPT_BOOL(show_all)},
        {"vd-lavc-skiploopfilter", OPT_DISCARD(skip_loop_filter)},
        {"vd-lavc-skipidct", OPT_DISCARD(skip_idct)},
        {"vd-lavc-skipframe", OPT_DISCARD(skip_frame)},
        {"vd-lavc-framedrop", OPT_DISCARD(framedrop)},
        {"vd-lavc-threads", OPT_INT(threads), M_RANGE(0, DBL_MAX)},
        {"vd-lavc-bitexact", OPT_BOOL(bitexact)},
        {"vd-lavc-assume-old-x264", OPT_BOOL(old_x264)},
        {"vd-lavc-check-hw-profile", OPT_BOOL(check_hw_profile)},
        {"vd-lavc-o", OPT_KEYVALUELIST(avopts)},
        {"vd-mediacodec", OPT_KEYVALUELIST(mediacodec_names)},
        {"vd-mediacodec-mode", OPT_CHOICE(mediacodec_mode,
            {"auto", MP_DECODER_MODE_AUTO}, {"hardware", MP_DECODER_MODE_HARDWARE},
            {"software", MP_DECODER_MODE_SOFTWARE})},
        {"video-software-only", OPT_BOOL(software_only)},
        {"vd-lavc-dr", OPT_CHOICE(dr,
            {"auto", -1}, {"no", 0}, {"yes", 1})},
        {"vd-apply-cropping", OPT_BOOL(apply_cropping)},
        {0}
    },
    .change_flags = UPDATE_VD,
    .size = sizeof(struct vd_lavc_params),
    .defaults = &(const struct vd_lavc_params){
        .film_grain = -1 /*auto*/,
        .check_hw_profile = true,
        .skip_loop_filter = AVDISCARD_DEFAULT,
        .skip_idct = AVDISCARD_DEFAULT,
        .skip_frame = AVDISCARD_DEFAULT,
        .framedrop = AVDISCARD_NONREF,
        .dr = -1,
        .apply_cropping = true,
    },
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct hwdec_opts

struct hwdec_opts {
    int software_fallback;
    char **hwdec_api;
    char *hwdec_codecs;
    int hwdec_image_format;
    int hwdec_extra_frames;
    int hwdec_threads;
};

const struct m_sub_options hwdec_conf = {
    .opts = (const m_option_t[]){
        {"hwdec", OPT_STRINGLIST(hwdec_api),
            .help = hwdec_opt_help,
            .flags = M_OPT_OPTIONAL_PARAM | M_OPT_ALLOW_NO | UPDATE_HWDEC},
        {"hwdec-codecs", OPT_STRING(hwdec_codecs),
            .flags = UPDATE_HWDEC},
        {"hwdec-extra-frames", OPT_CHOICE(hwdec_extra_frames, {"auto", -1}),
            M_RANGE(0, 256), .flags = UPDATE_VD},
        {"hwdec-image-format", OPT_IMAGEFORMAT(hwdec_image_format),
            .flags = UPDATE_VO},
        {"hwdec-software-fallback", OPT_CHOICE(software_fallback,
            {"no", INT_MAX}, {"yes", 1}), M_RANGE(1, INT_MAX),
            .flags = UPDATE_HWDEC},
        {"hwdec-threads", OPT_INT(hwdec_threads), M_RANGE(0, DBL_MAX)},
        {"vd-lavc-software-fallback", OPT_REPLACED("hwdec-software-fallback")},
        {0}
    },
    .size = sizeof(struct hwdec_opts),
    .defaults = &(const struct hwdec_opts){
        .software_fallback = 3,
        .hwdec_api = (char *[]){"no", NULL,},
        .hwdec_codecs = "h264,vc1,hevc,vp8,vp9,av1,prores,prores_raw,ffv1,dpx,apv",
        .hwdec_extra_frames = -1,
        .hwdec_threads = 4,
    },
};

static bool hwdec_codec_allowed_by_options(const char *allowed_codecs,
                                           const char *codec)
{
    if (!codec)
        return false;

    bstr codecs = bstr0(allowed_codecs);
    while (codecs.len) {
        bstr item;
        bstr_split_tok(codecs, ",", &item, &codecs);
        if (bstr_equals0(item, "all") || bstr_equals0(item, codec))
            return true;
    }
    return false;
}

struct hwdec_info {
    char name[64];
    char method_name[24]; // non-unique name describing the hwdec method
    const AVCodec *codec; // implemented by this codec
    enum AVHWDeviceType lavc_device; // if not NONE, get a hwdevice
    bool copying; // if true, outputs sw frames, or copy to sw ourselves
    enum AVPixelFormat pix_fmt; // if not NONE, select in get_format
    bool use_hw_frames; // set AVCodecContext.hw_frames_ctx
    bool use_hw_device; // set AVCodecContext.hw_device_ctx
    unsigned int flags; // HWDEC_FLAG_*

    // for internal sorting
    int auto_pos;
    int rank;
};

typedef struct lavc_ctx {
    struct mp_log *log;
    struct m_config_cache *opts_cache;
    struct vd_lavc_params *opts;
    struct m_config_cache *hwdec_opts_cache;
    struct hwdec_opts *hwdec_opts;
    struct mp_codec_params *codec;
    AVCodecContext *avctx;
    AVFrame *pic;
    AVPacket *avpkt;
    bool use_hwdec;
    struct hwdec_info hwdec; // valid only if use_hwdec==true
    bstr *attempted_hwdecs;
    int num_attempted_hwdecs;
    AVRational codec_timebase;
    enum AVDiscard skip_frame;
    bool flushing;
    bool deferred_eof_reset;
    unsigned int packets_without_output;
    struct lavc_state state;
    const char *decoder;
    bool hwdec_failed;
    bool hwdec_notified;
    bool force_eof;
    bool hdr10plus_failed;
    bool hdr10plus_authored_only;
    bool hdr10plus_can_synthesize;
    bool dovi_mapping_required;
    int64_t hdr10plus_recovery_pts;
    AVBSFContext *hdr10plus_bsf;
    AVPacket *hdr10plus_packet;
    const struct demux_packet *hdr10plus_input;
    int wait_for_keyframe;

    bool intra_only;
    int framedrop_flags;
    int extra_hw_frames_hint; // VDCTRL_SET_EXTRA_HW_FRAMES

    bool hw_probing;
    struct demux_packet **sent_packets;
    int num_sent_packets;

    struct demux_packet **requeue_packets;
    int num_requeue_packets;

    struct mp_image **delay_queue;
    int num_delay_queue;
    int max_delay_queue;

    // From VO
    struct vo *vo;
    struct mp_hwdec_devices *hwdec_devs;
    bool force_swdec;
    enum mp_hwdec_role hwdec_role;
    bool hwdec_gpu_dovi_mapping;

    // Wrapped AVHWDeviceContext* used for decoding.
    AVBufferRef *hwdec_dev;

    bool hwdec_request_reinit;
    int hwdec_fail_count;

    struct mp_image_pool *hwdec_swpool;

    AVBufferRef *cached_hw_frames_ctx;

    // --- The following fields are protected by dr_lock.
    mp_mutex dr_lock;
    bool dr_failed;
    struct mp_image_pool *dr_pool;
    int dr_imgfmt, dr_w, dr_h, dr_stride_align;

    struct mp_decoder public;
} vd_ffmpeg_ctx;

enum {
    HWDEC_FLAG_AUTO         = (1 << 0), // prioritize in autoprobe order
    HWDEC_FLAG_WHITELIST    = (1 << 1), // whitelist for auto
};

struct hwdec_request {
    bool enabled;
    bool auto_probe;
    bool safe;
    bool require_copy;
};

static struct hwdec_request parse_hwdec_request(bstr opt)
{
    bool safe = bstr_equals0(opt, "auto") ||
                bstr_equals0(opt, "auto-safe") ||
                bstr_equals0(opt, "auto-copy") ||
                bstr_equals0(opt, "auto-copy-safe") ||
                bstr_equals0(opt, "yes") ||
                bstr_equals0(opt, "");
    bool require_copy = bstr_equals0(opt, "auto-copy") ||
                        bstr_equals0(opt, "auto-copy-safe") ||
                        bstr_equals0(opt, "auto-copy-unsafe");
    return (struct hwdec_request) {
        .enabled = !bstr_equals0(opt, "no"),
        .auto_probe = safe || require_copy ||
                      bstr_equals0(opt, "auto-unsafe"),
        .safe = safe,
        .require_copy = require_copy,
    };
}

struct autoprobe_info {
    const char *method_name;
    unsigned int flags;         // HWDEC_FLAG_*
};

// Things not included in this list will be tried last, in random order.
const struct autoprobe_info hwdec_autoprobe_info[] = {
    {"d3d11va",         HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"vulkan",          HWDEC_FLAG_AUTO},
    {"dxva2",           HWDEC_FLAG_AUTO},
    {"nvdec",           HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"vaapi",           HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"vdpau",           HWDEC_FLAG_AUTO},
    {"drm",             HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"mediacodec",      HWDEC_FLAG_AUTO},
    {"videotoolbox",    HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"d3d11va-copy",    HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"vulkan-copy",     HWDEC_FLAG_AUTO},
    {"dxva2-copy",      HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"nvdec-copy",      HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"vaapi-copy",      HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"vdpau-copy",      HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"drm-copy",        HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"mediacodec-copy", HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {"videotoolbox-copy", HWDEC_FLAG_AUTO | HWDEC_FLAG_WHITELIST},
    {0}
};

static int hwdec_compare(const void *p1, const void *p2)
{
    struct hwdec_info *h1 = (void *)p1;
    struct hwdec_info *h2 = (void *)p2;

    if (h1 == h2)
        return 0;

    // Strictly put non-preferred hwdecs to the end of the list.
    if ((h1->auto_pos == INT_MAX) != (h2->auto_pos == INT_MAX))
        return h1->auto_pos == INT_MAX ? 1 : -1;
    // List non-copying entries first, so --hwdec=auto takes them.
    if (h1->copying != h2->copying)
        return h1->copying ? 1 : -1;
    // Order by autoprobe preference order.
    if (h1->auto_pos != h2->auto_pos)
        return h1->auto_pos > h2->auto_pos ? 1 : -1;
    // Put hwdecs without hw_device_ctx last
    if ((!!h1->lavc_device) != (!!h2->lavc_device))
        return h1->lavc_device ? -1 : 1;
    // Fallback sort order to make sorting stable.
    return h1->rank > h2->rank ? 1 :-1;
}

// (This takes care of some bookkeeping too, like setting info.name)
static void add_hwdec_item(struct hwdec_info **infos, int *num_infos,
                           struct hwdec_info info)
{
    if (info.copying)
        mp_snprintf_cat(info.method_name, sizeof(info.method_name), "-copy");

    // (Including the codec name in case this is a wrapper looks pretty dumb,
    // but better not have them clash with hwaccels and others.)
    snprintf(info.name, sizeof(info.name), "%s-%s",
             info.codec->name, info.method_name);

    info.rank = *num_infos;
    info.auto_pos = INT_MAX;

    for (int x = 0; hwdec_autoprobe_info[x].method_name; x++) {
        const struct autoprobe_info *entry = &hwdec_autoprobe_info[x];
        if (strcmp(entry->method_name, info.method_name) == 0) {
            info.flags |= entry->flags;
            if (info.flags & HWDEC_FLAG_AUTO)
                info.auto_pos = x;
        }
    }

    MP_TARRAY_APPEND(NULL, *infos, *num_infos, info);
}

static void add_all_hwdec_methods(struct hwdec_info **infos, int *num_infos)
{
    const AVCodec *codec = NULL;
    void *iter = NULL;
    while (1) {
        codec = av_codec_iterate(&iter);
        if (!codec)
            break;
        if (codec->type != AVMEDIA_TYPE_VIDEO || !av_codec_is_decoder(codec))
            continue;

        struct hwdec_info info_template = {
            .pix_fmt = AV_PIX_FMT_NONE,
            .codec = codec,
        };

        const char *wrapper = NULL;
        if (codec->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID))
            wrapper = codec->wrapper_name;

        // A decoder can provide multiple methods. In particular, hwaccels
        // provide various methods (e.g. native h264 with vaapi & d3d11), but
        // even wrapper decoders could provide multiple methods.
        bool found_any = false;
        for (int n = 0; ; n++) {
            const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, n);
            if (!cfg)
                break;

            if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX) ||
                (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
            {
                struct hwdec_info info = info_template;
                info.lavc_device = cfg->device_type;
                info.pix_fmt = cfg->pix_fmt;

                const char *name = av_hwdevice_get_type_name(cfg->device_type);
                mp_assert(name); // API violation by libavcodec

                // nvdec hwaccels and the cuvid full decoder clash with their
                // naming, so fix it here; we also prefer nvdec for the hwaccel.
                if (strcmp(name, "cuda") == 0 && !wrapper)
                    name = "nvdec";

                snprintf(info.method_name, sizeof(info.method_name), "%s", name);

                // Usually we want to prefer using hw_frames_ctx for true
                // hwaccels only, but we actually don't have any way to detect
                // those, so always use hw_frames_ctx if offered.
                if (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX) {
                    info.use_hw_frames = true;
                } else {
                    info.use_hw_device = true;
                }

                // Direct variant.
                add_hwdec_item(infos, num_infos, info);

                // Copy variant.
                info.copying = true;
                if (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) {
                    info.use_hw_frames = false;
                    info.use_hw_device = true;
                }
                add_hwdec_item(infos, num_infos, info);

                found_any = true;
            } else if (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_INTERNAL) {
                struct hwdec_info info = info_template;
                info.pix_fmt = cfg->pix_fmt;

                const char *name = wrapper;
                if (!name)
                    name = av_get_pix_fmt_name(info.pix_fmt);
                mp_assert(name); // API violation by libavcodec

                snprintf(info.method_name, sizeof(info.method_name), "%s", name);

                // Direct variant.
                add_hwdec_item(infos, num_infos, info);

                // Copy variant.
                info.copying = true;
                info.pix_fmt = AV_PIX_FMT_NONE; // trust it can do sw output
                add_hwdec_item(infos, num_infos, info);

                found_any = true;
            }
        }

        if (!found_any && wrapper) {
            // We _know_ there's something supported here, usually outputting
            // sw surfaces. E.g. mediacodec (before hw_device_ctx support).

            struct hwdec_info info = info_template;
            info.copying = true; // probably

            snprintf(info.method_name, sizeof(info.method_name), "%s", wrapper);
            add_hwdec_item(infos, num_infos, info);
        }
    }

    qsort(*infos, *num_infos, sizeof(struct hwdec_info), hwdec_compare);
}

bool vd_lavc_hwdec_selection_changed(const struct MPOpts *opts,
                                     const void *opt)
{
    return opt == &opts->hwdec_opts->hwdec_api ||
           opt == &opts->vd_lavc_params->mediacodec_names ||
           opt == &opts->vd_lavc_params->mediacodec_mode ||
           (HAVE_ANDROID && opt == &opts->vd_lavc_params->software_only);
}

bool vd_lavc_mediacodec_software_requested(const struct MPOpts *opts)
{
    return opts->vd_lavc_params->mediacodec_mode == MP_DECODER_MODE_SOFTWARE;
}

bool vd_lavc_default_mediacodec_requested(const struct MPOpts *opts,
                                         const char *codec)
{
    const struct vd_lavc_params *params = opts->vd_lavc_params;
    return params->mediacodec_mode == MP_DECODER_MODE_AUTO &&
           !mp_get_mediacodec_name(params->mediacodec_names, codec) &&
           !(params->avopts && params->avopts[0]);
}

bool vd_lavc_hwdec_api_preferred(const struct MPOpts *opts, const char *api,
                                 const char *codec)
{
    if (!api || opts->vd_lavc_params->software_only ||
        !hwdec_codec_allowed_by_options(opts->hwdec_opts->hwdec_codecs, codec))
        return false;

    struct hwdec_info *hwdecs = NULL;
    int num_hwdecs = 0;
    add_all_hwdec_methods(&hwdecs, &num_hwdecs);

    bool preferred = false;
    char **hwdec_api = opts->hwdec_opts->hwdec_api;
    for (int i = 0; hwdec_api && hwdec_api[i]; i++) {
        bstr opt = bstr0(hwdec_api[i]);
        struct hwdec_request request = parse_hwdec_request(opt);
        if (!request.enabled)
            break;

        for (int n = 0; n < num_hwdecs; n++) {
            struct hwdec_info *hwdec = &hwdecs[n];
            if (!request.auto_probe &&
                !bstr_equals0(opt, hwdec->method_name) &&
                !bstr_equals0(opt, hwdec->name))
                continue;

            const char *hw_codec = mp_codec_from_av_codec_id(hwdec->codec->id);
            if (!hw_codec || strcmp(hw_codec, codec) != 0)
                continue;
            if (request.safe && !(hwdec->flags & HWDEC_FLAG_WHITELIST))
                continue;
            if (request.require_copy && !hwdec->copying)
                continue;

            preferred = !hwdec->copying &&
                        strcmp(hwdec->method_name, api) == 0;
            goto done;
        }
    }

done:
    talloc_free(hwdecs);
    return preferred;
}

static bool hwdec_codec_allowed(struct mp_filter *vd, const char *codec)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    return hwdec_codec_allowed_by_options(ctx->hwdec_opts->hwdec_codecs,
                                          codec);
}

static AVBufferRef *hwdec_create_dev(struct mp_filter *vd,
                                     struct hwdec_info *hwdec,
                                     bool autoprobe)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    mp_assert(hwdec->lavc_device);

    if (hwdec->copying) {
        const struct hwcontext_fns *fns =
            hwdec_get_hwcontext_fns(hwdec->lavc_device);
        if (fns && fns->create_dev) {
            struct hwcontext_create_dev_params params = {
                .probing = autoprobe,
            };
            return fns->create_dev(vd->global, vd->log, &params);
        } else {
            AVBufferRef* ref = NULL;
            av_hwdevice_ctx_create(&ref, hwdec->lavc_device, NULL, NULL, 0);
            return ref;
        }
    } else if (ctx->hwdec_devs) {
        int imgfmt = pixfmt2imgfmt(hwdec->pix_fmt);
        struct hwdec_imgfmt_request params = {
            .imgfmt = imgfmt,
            .role = ctx->hwdec_role,
            .probing = autoprobe,
        };
        hwdec_devices_request_for_img_fmt(ctx->hwdec_devs, &params);

        const struct mp_hwdec_ctx *hw_ctx =
            hwdec_devices_get_by_role(ctx->hwdec_devs, imgfmt,
                                      hwdec->lavc_device, ctx->hwdec_role);

        if (hw_ctx && hw_ctx->av_device_ref) {
            ctx->hwdec_gpu_dovi_mapping = hw_ctx->supports_gpu_dovi_mapping;
            return av_buffer_ref(hw_ctx->av_device_ref);
        }
    }

    return NULL;
}

static bool supports_gpu_dovi_mapping(vd_ffmpeg_ctx *ctx)
{
    if (!ctx->vo || !(ctx->vo->driver->caps & VO_CAP_GPU_DOVI) ||
        !ctx->use_hwdec || ctx->hwdec.copying || !ctx->hwdec_devs ||
        ctx->hwdec.lavc_device != AV_HWDEVICE_TYPE_MEDIACODEC ||
        ctx->hwdec.pix_fmt != AV_PIX_FMT_MEDIACODEC)
        return false;

    return ctx->hwdec_dev && ctx->hwdec_gpu_dovi_mapping;
}

// Return whether only the software fallback policy changed. Drain every change
// so a coalesced hwdec selection update still takes the full reinit path.
static bool update_hwdec_options(vd_ffmpeg_ctx *ctx)
{
    bool fallback_changed = false;
    bool other_changed = false;
    void *opt;
    while (m_config_cache_get_next_changed(ctx->hwdec_opts_cache, &opt)) {
        if (opt == &ctx->hwdec_opts->software_fallback)
            fallback_changed = true;
        else
            other_changed = true;
    }
    return fallback_changed && !other_changed;
}

static const char *get_mediacodec_name(vd_ffmpeg_ctx *ctx)
{
    if (ctx->force_swdec || ctx->opts->software_only ||
        ctx->hwdec_role == HWDEC_ROLE_DOVI_EL ||
        ctx->opts->mediacodec_mode != MP_DECODER_MODE_AUTO)
        return NULL;
    return mp_get_mediacodec_name(ctx->opts->mediacodec_names, ctx->codec->codec);
}

static const char *get_mediacodec_mode(vd_ffmpeg_ctx *ctx)
{
    return ctx->force_swdec || ctx->opts->software_only ? NULL :
           mp_get_mediacodec_mode(ctx->opts->mediacodec_mode);
}

static bool requires_av1_dovi_mapping(const AVCodecParameters *par)
{
    if (!HAVE_ANDROID || !par || par->codec_id != AV_CODEC_ID_AV1)
        return false;

    const AVPacketSideData *sd = av_packet_side_data_get(
        par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
    if (!sd || sd->size < sizeof(AVDOVIDecoderConfigurationRecord))
        return false;

    const AVDOVIDecoderConfigurationRecord *dovi = (const void *)sd->data;
    int compat = dovi->dv_bl_signal_compatibility_id;
    return dovi->dv_profile == 10 &&
           (!dovi->bl_present_flag || (compat != 1 && compat != 2 && compat != 4));
}

// Select if and which hwdec to use. Also makes sure to get the decode device.
static void select_and_set_hwdec(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    const char *codec = ctx->codec->codec;
    bool direct_mediacodec =
        ctx->vo && (ctx->vo->driver->caps & VO_CAP_MEDIACODEC_DIRECT);

    update_hwdec_options(ctx);
    m_config_cache_update(ctx->opts_cache);
    const char *mediacodec_name = get_mediacodec_name(ctx);
    const char *mediacodec_mode = get_mediacodec_mode(ctx);
    bool require_mediacodec = mediacodec_name || mediacodec_mode;

    struct hwdec_info *hwdecs = NULL;
    int num_hwdecs = 0;
    // The safe autoprobe list excludes non-copying MediaCodec.
    char *mediacodec_apis[] = {"auto-unsafe", NULL};
    char **hwdec_api = require_mediacodec ? mediacodec_apis :
                                      ctx->hwdec_opts->hwdec_api;
    if (ctx->force_swdec || ctx->opts->software_only)
        hwdec_api = NULL;
    if (hwdec_api)
        add_all_hwdec_methods(&hwdecs, &num_hwdecs);
    for (int i = 0; hwdec_api && hwdec_api[i]; i++) {
        bstr opt = bstr0(hwdec_api[i]);
        struct hwdec_request request = parse_hwdec_request(opt);

        if (!request.enabled) {
            MP_VERBOSE(vd, "No hardware decoding requested.\n");
            break;
        } else if (!require_mediacodec && !hwdec_codec_allowed(vd, codec)) {
            MP_VERBOSE(vd, "Not trying to use hardware decoding: codec %s is not "
                    "on whitelist.\n", codec);
            break;
        } else {
            bool hwdec_name_supported = false;
            for (int n = 0; n < num_hwdecs; n++) {
                struct hwdec_info *hwdec = &hwdecs[n];

                if (!request.auto_probe &&
                    !bstr_equals0(opt, hwdec->method_name) &&
                    !bstr_equals0(opt, hwdec->name))
                    continue;
                hwdec_name_supported = true;

                bool already_attempted = false;
                for (int j = 0; j < ctx->num_attempted_hwdecs; j++) {
                    if (bstr_equals0(ctx->attempted_hwdecs[j], hwdec->name)) {
                        MP_DBG(vd, "Skipping previously attempted hwdec: %s\n",
                               hwdec->name);
                        already_attempted = true;
                        break;
                    }
                }
                if (already_attempted)
                    continue;

                if (ctx->codec->dovi_p7_no_mediacodec_copy &&
                    strcmp(hwdec->method_name, "mediacodec-copy") == 0)
                    continue;

                if (ctx->hwdec_role != HWDEC_ROLE_DEFAULT &&
                    (hwdec->copying || !hwdec->use_hw_device ||
                     hwdec->lavc_device != AV_HWDEVICE_TYPE_MEDIACODEC ||
                     hwdec->pix_fmt != AV_PIX_FMT_MEDIACODEC))
                    continue;

                if (direct_mediacodec && hwdec->copying) {
                    MP_VERBOSE(vd, "Direct MediaCodec output cannot use a "
                                   "copying hardware decoder.\n");
                    continue;
                }

                const char *hw_codec = mp_codec_from_av_codec_id(hwdec->codec->id);
                if (!hw_codec || strcmp(hw_codec, codec) != 0)
                    continue;

                if (require_mediacodec &&
                    !mp_decoder_supports_mediacodec_name(hwdec->codec->name))
                    continue;

                if (request.safe && !(hwdec->flags & HWDEC_FLAG_WHITELIST))
                    continue;

                MP_VERBOSE(vd, "Looking at hwdec %s...\n", hwdec->name);

                /*
                 * Past this point, any kind of failure that results in us
                 * looking for a new hwdec should not lead to use trying this
                 * hwdec again - so add it to the list, regardless of whether
                 * initialisation will succeed or not.
                 */
                MP_TARRAY_APPEND(ctx, ctx->attempted_hwdecs,
                                 ctx->num_attempted_hwdecs,
                                 bstrdup(ctx, bstr0(hwdec->name)));

                if (request.require_copy && !hwdec->copying) {
                    MP_VERBOSE(vd, "Not using this for auto-copy.\n");
                    continue;
                }

                if (hwdec->lavc_device) {
                    ctx->hwdec_dev =
                        hwdec_create_dev(vd, hwdec, request.auto_probe);
                    if (!ctx->hwdec_dev) {
                        MP_VERBOSE(vd, "Could not create device.\n");
                        continue;
                    }

                    const struct hwcontext_fns *fns =
                                hwdec_get_hwcontext_fns(hwdec->lavc_device);
                    if (fns && fns->is_codec_allowed &&
                        !fns->is_codec_allowed(ctx->hwdec_dev, hwdec->codec->id))
                    {
                        MP_WARN(vd, "Hardware decoding of '%s' is disabled on this "
                                    "device.\n", codec);
                        av_buffer_unref(&ctx->hwdec_dev);
                        continue;
                    }
                    if (fns && fns->is_emulated && fns->is_emulated(ctx->hwdec_dev)) {
                        if (request.auto_probe) {
                            MP_VERBOSE(vd, "Not using emulated API.\n");
                            av_buffer_unref(&ctx->hwdec_dev);
                            continue;
                        }
                        MP_WARN(vd, "Using emulated hardware decoding API.\n");
                    }
                } else if (!hwdec->copying) {
                    // Most likely METHOD_INTERNAL, which often use delay-loaded
                    // VO support as well.
                    if (ctx->hwdec_devs) {
                        struct hwdec_imgfmt_request params = {
                            .imgfmt = pixfmt2imgfmt(hwdec->pix_fmt),
                            .probing = request.auto_probe,
                        };
                        hwdec_devices_request_for_img_fmt(
                            ctx->hwdec_devs, &params);
                    }
                }

                ctx->use_hwdec = true;
                ctx->hwdec = *hwdec;
                break;
            }
            if (ctx->use_hwdec)
                break;
            else if (!request.auto_probe && !hwdec_name_supported)
                MP_WARN(vd, "Unsupported hwdec: %.*s\n", BSTR_P(opt));
        }
    }
    talloc_free(hwdecs);


    if (ctx->use_hwdec) {
        MP_VERBOSE(vd, "Trying hardware decoding via %s.\n", ctx->hwdec.name);
        if (strcmp(ctx->decoder, ctx->hwdec.codec->name) != 0)
            MP_VERBOSE(vd, "Using underlying hw-decoder '%s'\n",
                       ctx->hwdec.codec->name);
    } else {
        // If software fallback is disabled and we get here, all hwdec must
        // have failed. Tell the ctx to always force an eof.
        if (mediacodec_name) {
            MP_ERR(vd, "Could not open MediaCodec video decoder %s.\n",
                   mediacodec_name);
            ctx->force_eof = true;
        } else if (mediacodec_mode) {
            MP_ERR(vd, "Could not open a %s MediaCodec video decoder.\n", mediacodec_mode);
            ctx->force_eof = true;
        } else if (ctx->hwdec_role != HWDEC_ROLE_DEFAULT) {
            MP_ERR(vd, "Profile 7 FEL %s requires a GPU MediaCodec surface.\n",
                   ctx->hwdec_role == HWDEC_ROLE_DOVI_EL ? "EL" : "BL");
            ctx->force_eof = true;
        } else if (direct_mediacodec) {
            MP_WARN(ctx, "Direct MediaCodec output requires hardware decoding.\n");
            ctx->force_eof = true;
        } else if (!ctx->force_swdec && !ctx->opts->software_only &&
                   ctx->hwdec_opts->software_fallback == INT_MAX) {
            MP_WARN(ctx, "Software decoding fallback is disabled.\n");
            ctx->force_eof = true;
        } else {
            MP_VERBOSE(vd, "Using software decoding.\n");
        }
    }
}

static int hwdec_opt_help(struct mp_log *log, const m_option_t *opt,
                          struct bstr name)
{
    struct hwdec_info *hwdecs = NULL;
    int num_hwdecs = 0;
    add_all_hwdec_methods(&hwdecs, &num_hwdecs);

    mp_info(log, "Valid values (with alternative full names):\n");

    for (int n = 0; n < num_hwdecs; n++) {
        struct hwdec_info *hwdec = &hwdecs[n];

        mp_info(log, "  %s (%s)\n", hwdec->method_name, hwdec->name);
    }

    talloc_free(hwdecs);

    mp_info(log, "  auto (yes '')\n");
    mp_info(log, "  no\n");
    mp_info(log, "  auto-safe\n");
    mp_info(log, "  auto-copy\n");
    mp_info(log, "  auto-unsafe\n");
    mp_info(log, "  auto-copy-safe\n");
    mp_info(log, "  auto-copy-unsafe\n");

    return M_OPT_EXIT;
}

static void force_fallback(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    uninit_avctx(vd);
    int lev = ctx->hwdec_notified ? MSGL_WARN : MSGL_V;
    mp_msg(vd->log, lev, "Attempting next decoding method after failure of %.*s.\n",
           BSTR_P(ctx->attempted_hwdecs[ctx->num_attempted_hwdecs - 1]));
    select_and_set_hwdec(vd);
    if (!ctx->force_eof)
        init_avctx(vd);
}

static void reinit(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    uninit_avctx(vd);

    /*
     * Reset attempted hwdecs so that if the hwdec list is reconfigured
     * we attempt all of them from the beginning. The most practical
     * reason for this is that ctrl+h toggles between `no` and
     * `auto`, and we want to reevaluate from a clean slate each time.
     */
    TA_FREEP(&ctx->attempted_hwdecs);
    ctx->num_attempted_hwdecs = 0;
    ctx->hwdec_notified = false;
    ctx->force_eof = false;

    select_and_set_hwdec(vd);

    bool use_hwdec = ctx->use_hwdec;
    if (!ctx->force_eof)
        init_avctx(vd);
    if (!ctx->avctx && use_hwdec) {
        do {
            force_fallback(vd);
        } while (!ctx->avctx && !ctx->force_eof);
    }

    // Wait for the first keyframe after reinit to ensure the decoder state is
    // valid and to avoid decoding errors that could cause hwdec to fail and
    // fall back immediately after a reinit.
    ctx->wait_for_keyframe = ctx->use_hwdec ? HWDEC_WAIT_KEYFRAME_COUNT : 0;
}

static int init_hdr10plus_bsf(vd_ffmpeg_ctx *ctx, bool authored_only)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name("dovi_rpu");
    if (!filter)
        return AVERROR_BSF_NOT_FOUND;
    AVBSFContext *bsf = NULL;
    int ret = av_bsf_alloc(filter, &bsf);
    if (ret >= 0)
        ret = avcodec_parameters_copy(bsf->par_in, ctx->codec->lav_codecpar);
    if (ret >= 0)
        ret = av_opt_set(bsf->priv_data, "convert", "hdr10plus", 0);
    if (ret >= 0)
        ret = av_opt_set(bsf->priv_data, "hdr10plus_mode",
                         authored_only ? "authored" : "recoverable", 0);
    if (ret >= 0 && !authored_only && ctx->hdr10plus_recovery_pts != AV_NOPTS_VALUE)
        ret = av_opt_set_int(bsf->priv_data, "hdr10plus_recovery_pts",
                             ctx->hdr10plus_recovery_pts, 0);
    if (ret >= 0) {
        bsf->time_base_in = ctx->codec_timebase;
        ret = av_bsf_init(bsf);
    }
    if (ret < 0) {
        av_bsf_free(&bsf);
        return ret;
    }
    ctx->hdr10plus_bsf = bsf;
    ctx->hdr10plus_packet = av_packet_alloc();
    if (!ctx->hdr10plus_packet) {
        av_bsf_free(&ctx->hdr10plus_bsf);
        return AVERROR(ENOMEM);
    }
    ctx->hdr10plus_can_synthesize = !authored_only;
    return 0;
}

static bool video_decoder_allowed(const AVCodec *codec, bool software_only)
{
    return codec &&
           (!software_only ||
            !(codec->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID)));
}

static void init_avctx(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    struct vd_lavc_params *lavc_param = ctx->opts;
    struct mp_codec_params *c = ctx->codec;

    mp_assert(!ctx->avctx);
    ctx->packets_without_output = 0;

    const AVCodec *lavc_codec = NULL;

    if (ctx->use_hwdec) {
        lavc_codec = ctx->hwdec.codec;
    } else {
        lavc_codec = avcodec_find_decoder_by_name(ctx->decoder);
    }
    if (!video_decoder_allowed(lavc_codec, lavc_param->software_only))
        return;

    const AVCodecDescriptor *desc = avcodec_descriptor_get(lavc_codec->id);
    ctx->intra_only = desc && (desc->props & AV_CODEC_PROP_INTRA_ONLY);
    ctx->dovi_mapping_required = (HAVE_ANDROID && c->dv_profile == 5) ||
                                 requires_av1_dovi_mapping(c->lav_codecpar);

    ctx->codec_timebase = mp_get_codec_timebase(ctx->codec);

    ctx->hwdec_failed = false;
    ctx->hwdec_request_reinit = false;
    ctx->avctx = avcodec_alloc_context3(lavc_codec);
    AVCodecContext *avctx = ctx->avctx;
    if (!ctx->avctx)
        goto error;
    avctx->codec_type = AVMEDIA_TYPE_VIDEO;
    avctx->codec_id = lavc_codec->id;
    avctx->pkt_timebase = ctx->codec_timebase;

    ctx->pic = av_frame_alloc();
    if (!ctx->pic)
        goto error;

    ctx->avpkt = av_packet_alloc();
    if (!ctx->avpkt)
        goto error;

    int threads = lavc_param->threads;
    if (ctx->use_hwdec) {
        avctx->opaque = vd;
        avctx->hwaccel_flags |= AV_HWACCEL_FLAG_IGNORE_LEVEL;
        if (!lavc_param->check_hw_profile)
            avctx->hwaccel_flags |= AV_HWACCEL_FLAG_ALLOW_PROFILE_MISMATCH;

#ifdef AV_HWACCEL_FLAG_UNSAFE_OUTPUT
        /*
         * This flag primarily exists for nvdec which has a very limited
         * output frame pool, which can get exhausted if consumers don't
         * release frames quickly. However, as an implementation
         * requirement, we have to copy the frames anyway, so we don't
         * need this extra implicit copy.
         */
        avctx->hwaccel_flags |= AV_HWACCEL_FLAG_UNSAFE_OUTPUT;
#endif

        if (ctx->hwdec.use_hw_device) {
            if (ctx->hwdec_dev)
                avctx->hw_device_ctx = av_buffer_ref(ctx->hwdec_dev);
            if (!avctx->hw_device_ctx)
                goto error;
        }
        if (ctx->hwdec.use_hw_frames) {
            if (!ctx->hwdec_dev)
                goto error;
        }

        if (ctx->hwdec.pix_fmt != AV_PIX_FMT_NONE)
            avctx->get_format = get_format_hwdec;

        // Allow decoder to finish decoding before the frames are passed to the
        // renderer.
        if (ctx->hwdec.copying || ctx->hwdec.use_hw_frames)
            ctx->max_delay_queue = HWDEC_DELAY_QUEUE_COUNT;
        if (ctx->max_delay_queue && !ctx->hwdec.use_hw_frames)
            avctx->extra_hw_frames = ctx->max_delay_queue;
        ctx->hw_probing = true;

        threads = ctx->hwdec_opts->hwdec_threads;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(62, 11, 100)
        // Vulkan threading was not safe before 62.11.100
        bstr hwdec_name = bstr0(ctx->hwdec.name);
        if (bstr_endswith0(hwdec_name, "vulkan") || bstr_endswith0(hwdec_name, "vulkan-copy"))
            threads = 1;
#endif
    }

    mp_set_avcodec_threads(vd->log, avctx, threads);

    if (!ctx->use_hwdec && ctx->vo && lavc_param->dr) {
        avctx->opaque = vd;
        avctx->get_buffer2 = get_buffer2_direct;
    }

    avctx->flags |= lavc_param->bitexact ? AV_CODEC_FLAG_BITEXACT : 0;
    avctx->flags2 |= lavc_param->fast ? AV_CODEC_FLAG2_FAST : 0;

    if (lavc_param->show_all)
        avctx->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;

    avctx->skip_loop_filter = lavc_param->skip_loop_filter;
    avctx->skip_idct = lavc_param->skip_idct;
    avctx->skip_frame = lavc_param->skip_frame;
    avctx->apply_cropping = lavc_param->apply_cropping;

    if (lavc_codec->id == AV_CODEC_ID_H264 && lavc_param->old_x264)
        av_opt_set(avctx, "x264_build", "150", AV_OPT_SEARCH_CHILDREN);

    switch(ctx->opts->film_grain) {
    case 0: /*CPU*/
        // default lavc flags handle film grain within the decoder.
        break;
    case 1: /*GPU*/
        if (!ctx->vo ||
            (ctx->vo && !(ctx->vo->driver->caps & VO_CAP_FILM_GRAIN))) {
            MP_MSG(vd, ctx->vo ? MSGL_WARN : MSGL_V,
                   "GPU film grain requested, but VO %s, expect wrong output.\n",
                   ctx->vo ?
                   "does not support applying film grain" :
                   "is not available at decoder initialization to verify support");
        }

        avctx->export_side_data |= AV_CODEC_EXPORT_DATA_FILM_GRAIN;
        break;
    default:
        if (ctx->vo && (ctx->vo->driver->caps & VO_CAP_FILM_GRAIN))
            avctx->export_side_data |= AV_CODEC_EXPORT_DATA_FILM_GRAIN;

        break;
    }

    bool native_dovi_sink = ctx->vo && ctx->vo->extra.native_dovi_sink;
    bool gpu_dovi_mapping = supports_gpu_dovi_mapping(ctx);
    if (HAVE_ANDROID && c->dv_profile == 5 && ctx->use_hwdec &&
        !native_dovi_sink && !gpu_dovi_mapping)
    {
        MP_WARN(vd, "Profile 5 requires raw YUV GPU sampling; skipping %s.\n",
                ctx->hwdec.name);
        goto error;
    }
    set_decoder_avopts(vd->log, avctx, lavc_param->avopts,
                       native_dovi_sink, gpu_dovi_mapping);
    const char *mediacodec_name = get_mediacodec_name(ctx);
    bool hdr10plus_synthesis = c->dv_hdr10plus_conversion &&
                              !ctx->hdr10plus_authored_only;
#if HAVE_ANDROID
    if (c->dv_hdr10plus_conversion) {
        char *name = NULL;
        if (ctx->use_hwdec && !ctx->hwdec.copying && ctx->vo &&
            (ctx->vo->driver->caps & VO_CAP_MEDIACODEC_DIRECT) &&
            !strcmp(ctx->hwdec.method_name, "mediacodec"))
        {
            const AVCodecParameters *par = c->lav_codecpar;
            int width = par->width > 0 ? par->width : c->disp_w;
            int height = par->height > 0 ? par->height : c->disp_h;
            bool av1 = par->codec_id == AV_CODEC_ID_AV1;
            int hdr10plus_format = av1 ? MP_ANDROID_AV1_HDR10PLUS : MP_ANDROID_HEVC_HDR10PLUS;
            mp_jni_dovi_decoder_support(vd->log, width, height, c->fps,
                                        hdr10plus_format, &name);
            if (name && !mediacodec_name) {
                int ret = av_opt_set(avctx, "codec_name", name, AV_OPT_SEARCH_CHILDREN);
                if (ret >= 0)
                    ret = av_opt_set_int(avctx, av1 ? "av1_hdr10plus" : "hevc_hdr10plus",
                                         1, AV_OPT_SEARCH_CHILDREN);
                talloc_free(name);
                if (ret < 0)
                    goto error;
            } else {
                talloc_free(name);
                hdr10plus_synthesis = false;
            }
        } else {
            hdr10plus_synthesis = false;
        }
    }
#endif
    if (mediacodec_name &&
        av_opt_set(avctx, "codec_name", mediacodec_name, AV_OPT_SEARCH_CHILDREN) < 0)
        goto error;
    const char *mediacodec_mode = get_mediacodec_mode(ctx);
    if (mediacodec_mode &&
        av_opt_set(avctx, "codec_mode", mediacodec_mode, AV_OPT_SEARCH_CHILDREN) < 0) {
        MP_ERR(vd, "FFmpeg lacks MediaCodec decoder class selection.\n");
        goto error;
    }
    if (ctx->hwdec_role != HWDEC_ROLE_DEFAULT) {
        const char *layer = ctx->hwdec_role == HWDEC_ROLE_DOVI_EL ? "el" : "bl";
        if (av_opt_set(avctx, "dovi_fel_layer", layer, AV_OPT_SEARCH_CHILDREN) < 0) {
            MP_ERR(vd, "FFmpeg lacks Profile 7 FEL MediaCodec support.\n");
            goto error;
        }
        avctx->hwaccel_flags &= ~AV_HWACCEL_FLAG_ALLOW_PROFILE_MISMATCH;
    }

    // Do this after the above avopt handling in case it changes values
    ctx->skip_frame = avctx->skip_frame;

    if (c->dv_hdr10plus_conversion) {
        int ret = init_hdr10plus_bsf(ctx, !hdr10plus_synthesis);
        if (ret < 0 || avcodec_parameters_to_context(avctx, ctx->hdr10plus_bsf->par_out) < 0) {
            MP_ERR(vd, "Could not configure the Dolby Vision base layer decoder.\n");
            goto error;
        }
    } else if (mp_set_avctx_codec_headers(avctx, c) < 0) {
        MP_ERR(vd, "Could not set codec parameters.\n");
        goto error;
    }

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
    if (avctx->width > 8192 || avctx->height > 8192) {
        MP_ERR(vd, "Frame size too big %" PRIu32 "x%" PRIu32 ".\n", avctx->width, avctx->height);
        goto error;
    }
    avctx->max_pixels = 2048 * 2048;
#endif

    /* open it */
    if (avcodec_open2(avctx, lavc_codec, NULL) < 0)
        goto error;
    mp_codec_component_from_av(avctx, c);

    // Sometimes, the first packet contains information required for correct
    // decoding of the rest of the stream. The only currently known case is the
    // x264 build number (encoded in a SEI element), needed to enable a
    // workaround for broken 4:4:4 streams produced by older x264 versions.
    if (lavc_codec->id == AV_CODEC_ID_H264 && c->first_packet) {
        mp_set_av_packet(ctx->avpkt, c->first_packet, &ctx->codec_timebase);
        avcodec_send_packet(avctx, ctx->avpkt);
        avcodec_receive_frame(avctx, ctx->pic);
        av_frame_unref(ctx->pic);
        avcodec_flush_buffers(ctx->avctx);
    }

    return;

error:
    MP_ERR(vd, "Could not open codec.\n");
    uninit_avctx(vd);
}

static void reset_avctx(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    if (ctx->avctx && avcodec_is_open(ctx->avctx))
        avcodec_flush_buffers(ctx->avctx);
    if (ctx->hdr10plus_bsf) {
        av_bsf_flush(ctx->hdr10plus_bsf);
        av_packet_unref(ctx->hdr10plus_packet);
        ctx->hdr10plus_input = NULL;
    }
    ctx->flushing = false;
    ctx->packets_without_output = 0;
    ctx->deferred_eof_reset = false;
    ctx->hwdec_request_reinit = false;
    // Wait for the first keyframe after reset to ensure the decoder state is
    // valid. Seeking should already jump to a keyframe, so this is safe.
    ctx->wait_for_keyframe = ctx->use_hwdec ? HWDEC_WAIT_KEYFRAME_COUNT : 0;
}

static void clear_decoder_queues(vd_ffmpeg_ctx *ctx)
{
    for (int n = 0; n < ctx->num_delay_queue; n++)
        talloc_free(ctx->delay_queue[n]);
    ctx->num_delay_queue = 0;

    for (int n = 0; n < ctx->num_sent_packets; n++)
        talloc_free(ctx->sent_packets[n]);
    ctx->num_sent_packets = 0;

    for (int n = 0; n < ctx->num_requeue_packets; n++)
        talloc_free(ctx->requeue_packets[n]);
    ctx->num_requeue_packets = 0;
}

static void flush_all(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    clear_decoder_queues(ctx);
    reset_avctx(vd);
}

static void uninit_avctx(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    ctx->codec->decoder_component = NULL;

    // Release retained frames before closing. avcodec_free_context() closes the
    // decoder, so flushing it first is redundant and can touch a dead Surface.
    clear_decoder_queues(ctx);
    av_frame_free(&ctx->pic);
    mp_free_av_packet(&ctx->avpkt);
    av_buffer_unref(&ctx->cached_hw_frames_ctx);

    avcodec_free_context(&ctx->avctx);
    ctx->hdr10plus_input = NULL;
    av_packet_free(&ctx->hdr10plus_packet);
    av_bsf_free(&ctx->hdr10plus_bsf);

    av_buffer_unref(&ctx->hwdec_dev);

    ctx->hwdec_failed = false;
    ctx->hwdec_fail_count = 0;
    ctx->max_delay_queue = 0;
    ctx->deferred_eof_reset = false;
    ctx->hw_probing = false;
    ctx->hwdec = (struct hwdec_info){0};
    ctx->use_hwdec = false;
}

// Number of extra surfaces to allocate on top of what libavcodec computed
// for the codec itself, i.e. how many frames the rest of the player may hold
// on to at any given time.
static int hwdec_get_extra_frames(vd_ffmpeg_ctx *ctx)
{
    // Surface requirement of the player + decoder queue.
    int hint = ctx->extra_hw_frames_hint + ctx->max_delay_queue;

    int extra = ctx->hwdec_opts->hwdec_extra_frames;
    if (extra >= 0)
        return extra + hint;

    extra = HWDEC_EXTRA_FRAMES;
    // With native hwdec, every frame queued towards or retained by the VO
    // pins a surface from the fixed pool. Copying wrappers release surfaces
    // right after download, the fallback is enough for them.
    if (!ctx->hwdec.copying && ctx->vo)
        extra = MPMAX(extra, vo_get_num_frame_refs(ctx->vo) + HWDEC_EXTRA_INFLIGHT_FRAMES);
    return extra + hint;
}

static int init_generic_hwaccel(struct AVCodecContext *avctx, enum AVPixelFormat hw_fmt)
{
    struct mp_filter *vd = avctx->opaque;
    vd_ffmpeg_ctx *ctx = vd->priv;
    AVBufferRef *new_frames_ctx = NULL;

    if (!ctx->hwdec.use_hw_frames)
        return 0;

    if (!ctx->hwdec_dev) {
        MP_ERR(ctx, "Missing device context.\n");
        goto error;
    }

    if (avcodec_get_hw_frames_parameters(avctx,
                                ctx->hwdec_dev, hw_fmt, &new_frames_ctx) < 0)
    {
        MP_VERBOSE(ctx, "Hardware decoding of this stream is unsupported?\n");
        goto error;
    }

    AVHWFramesContext *new_fctx = (void *)new_frames_ctx->data;

    if (ctx->hwdec_opts->hwdec_image_format)
        new_fctx->sw_format = imgfmt2pixfmt(ctx->hwdec_opts->hwdec_image_format);

    // 1 surface is already included by libavcodec. The field is 0 if the
    // hwaccel supports dynamic surface allocation.
    if (new_fctx->initial_pool_size)
        new_fctx->initial_pool_size += hwdec_get_extra_frames(ctx) - 1;

    const struct hwcontext_fns *fns =
        hwdec_get_hwcontext_fns(new_fctx->device_ctx->type);

    if (fns && fns->refine_hwframes)
        fns->refine_hwframes(new_frames_ctx);

    // We might be able to reuse a previously allocated frame pool.
    if (ctx->cached_hw_frames_ctx) {
        AVHWFramesContext *old_fctx = (void *)ctx->cached_hw_frames_ctx->data;

        if (new_fctx->format            != old_fctx->format ||
            new_fctx->sw_format         != old_fctx->sw_format ||
            new_fctx->width             != old_fctx->width ||
            new_fctx->height            != old_fctx->height ||
            new_fctx->initial_pool_size != old_fctx->initial_pool_size)
            av_buffer_unref(&ctx->cached_hw_frames_ctx);
    }

    if (!ctx->cached_hw_frames_ctx) {
        if (av_hwframe_ctx_init(new_frames_ctx) < 0) {
            MP_ERR(ctx, "Failed to allocate hw frames.\n");
            goto error;
        }

        if (new_fctx->initial_pool_size) {
            MP_VERBOSE(ctx, "Allocated a fixed pool of %d hw surfaces.\n",
                       new_fctx->initial_pool_size);
        }

        ctx->cached_hw_frames_ctx = new_frames_ctx;
        new_frames_ctx = NULL;
    }

    avctx->hw_frames_ctx = av_buffer_ref(ctx->cached_hw_frames_ctx);
    if (!avctx->hw_frames_ctx)
        goto error;

    av_buffer_unref(&new_frames_ctx);
    return 0;

error:
    av_buffer_unref(&new_frames_ctx);
    av_buffer_unref(&ctx->cached_hw_frames_ctx);
    return -1;
}

static enum AVPixelFormat get_format_hwdec(struct AVCodecContext *avctx,
                                           const enum AVPixelFormat *fmt)
{
    struct mp_filter *vd = avctx->opaque;
    vd_ffmpeg_ctx *ctx = vd->priv;

    MP_VERBOSE(vd, "Pixel formats supported by decoder:");
    for (int i = 0; fmt[i] != AV_PIX_FMT_NONE; i++)
        MP_VERBOSE(vd, " %s", av_get_pix_fmt_name(fmt[i]));
    MP_VERBOSE(vd, "\n");

    const char *profile = avcodec_profile_name(avctx->codec_id, avctx->profile);
    MP_VERBOSE(vd, "Codec profile: %s (0x%x)\n", profile ? profile : "unknown",
               avctx->profile);

    mp_assert(ctx->use_hwdec);

    ctx->hwdec_request_reinit |= ctx->hwdec_failed;
    ctx->hwdec_failed = false;

    enum AVPixelFormat select = AV_PIX_FMT_NONE;
    for (int i = 0; fmt[i] != AV_PIX_FMT_NONE; i++) {
        if (ctx->hwdec.pix_fmt == fmt[i]) {
            if (init_generic_hwaccel(avctx, fmt[i]) < 0)
                break;
            select = fmt[i];
            break;
        }
    }

    if (select == AV_PIX_FMT_NONE)
        ctx->hwdec_failed = true;

    const char *name = av_get_pix_fmt_name(select);
    MP_VERBOSE(vd, "Requesting pixfmt '%s' from decoder.\n", name ? name : "-");
    return select;
}

static int get_buffer2_direct(AVCodecContext *avctx, AVFrame *pic, int flags)
{
    struct mp_filter *vd = avctx->opaque;
    vd_ffmpeg_ctx *p = vd->priv;

    mp_mutex_lock(&p->dr_lock);

    int w = pic->width;
    int h = pic->height;
    int linesize_align[AV_NUM_DATA_POINTERS] = {0};
    avcodec_align_dimensions2(avctx, &w, &h, linesize_align);

    // We assume that different alignments are just different power-of-2s.
    // Thus, a higher alignment always satisfies a lower alignment.
    int stride_align = MP_IMAGE_BYTE_ALIGN;
    for (int n = 0; n < AV_NUM_DATA_POINTERS; n++)
        stride_align = MPMAX(stride_align, linesize_align[n]);

    // Note: texel sizes may be NPOT, so use full lcm instead of max
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pic->format);
    if (!(desc->flags & AV_PIX_FMT_FLAG_BITSTREAM)) {
        for (int n = 0; n < desc->nb_components; n++)
            stride_align = mp_lcm(stride_align, desc->comp[n].step);
    }

    int imgfmt = pixfmt2imgfmt(pic->format);
    if (!imgfmt)
        goto fallback;

    if (p->dr_failed)
        goto fallback;

    // (For simplicity, we realloc on any parameter change, instead of trying
    // to be clever.)
    if (stride_align != p->dr_stride_align || w != p->dr_w || h != p->dr_h ||
        imgfmt != p->dr_imgfmt)
    {
        mp_image_pool_clear(p->dr_pool);
        p->dr_imgfmt = imgfmt;
        p->dr_w = w;
        p->dr_h = h;
        p->dr_stride_align = stride_align;
        MP_DBG(p, "DR parameter change to %dx%d %s align=%d\n", w, h,
               mp_imgfmt_to_name(imgfmt), stride_align);
    }

    struct mp_image *img = mp_image_pool_get_no_alloc(p->dr_pool, imgfmt, w, h);
    if (!img) {
        bool host_cached = p->opts->dr == -1; // auto
        int dr_flags = host_cached ? VO_DR_FLAG_HOST_CACHED : 0;
        MP_DBG(p, "Allocating new%s DR image...\n", host_cached ? " (host-cached)" : "");
        img = vo_get_image(p->vo, imgfmt, w, h, stride_align, dr_flags);
        if (!img) {
            MP_DBG(p, "...failed..\n");
            goto fallback;
        }

        // Now make the mp_image part of the pool. This requires doing magic to
        // the image, so just add it to the pool and get it back to avoid
        // dealing with magic ourselves. (Normally this never fails.)
        mp_image_pool_add(p->dr_pool, img);
        img = mp_image_pool_get_no_alloc(p->dr_pool, imgfmt, w, h);
        if (!img)
            goto fallback;
    }

    // get_buffer2 callers seem very unappreciative of overwriting pic with a
    // new reference. The AVCodecContext.get_buffer2 comments tell us exactly
    // what we should do, so follow that.
    for (int n = 0; n < 4; n++) {
        pic->data[n] = img->planes[n];
        pic->linesize[n] = img->stride[n];
        pic->buf[n] = img->bufs[n];
        img->bufs[n] = NULL;
    }
    talloc_free(img);

    mp_mutex_unlock(&p->dr_lock);

    return 0;

fallback:
    if (!p->dr_failed)
        MP_VERBOSE(p, "DR failed - disabling.\n");
    p->dr_failed = true;
    mp_mutex_unlock(&p->dr_lock);

    return avcodec_default_get_buffer2(avctx, pic, flags);
}

static void prepare_decoding(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    AVCodecContext *avctx = ctx->avctx;
    struct vd_lavc_params *opts = ctx->opts;

    if (!avctx)
        return;

    int drop = ctx->framedrop_flags;
    if (drop == 1) {
        avctx->skip_frame = opts->framedrop;    // normal framedrop
    } else if (drop == 2) {
        avctx->skip_frame = AVDISCARD_NONREF;   // hr-seek framedrop
        // Can be much more aggressive for true intra codecs.
        if (ctx->intra_only)
            avctx->skip_frame = AVDISCARD_ALL;
    } else {
        avctx->skip_frame = ctx->skip_frame;    // normal playback
    }

    if (ctx->hwdec_request_reinit)
        reset_avctx(vd);
}

static void handle_err(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    struct hwdec_opts *hwdec_opts = ctx->hwdec_opts;

    MP_WARN(vd, "Error while decoding frame%s!\n",
            ctx->use_hwdec ? " (hardware decoding)" : "");

    if (ctx->use_hwdec) {
        ctx->hwdec_fail_count += 1;
        if (ctx->hwdec_role != HWDEC_ROLE_DEFAULT ||
            ctx->hwdec_fail_count >= hwdec_opts->software_fallback)
            ctx->hwdec_failed = true;
    }
}

static int send_hdr10plus_packet(struct mp_filter *vd, AVPacket *input,
                                struct demux_packet *pkt)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    AVPacket *converted = ctx->hdr10plus_packet;
    int ret;

    // On EAGAIN the decoder has not consumed this access unit. The BSF
    // already consumed its RPU, so retry the converted packet itself.
    if (ctx->hdr10plus_input != pkt) {
        av_packet_unref(converted);
        ctx->hdr10plus_input = NULL;
        ret = av_packet_ref(converted, input);
        if (ret >= 0)
            ret = av_bsf_send_packet(ctx->hdr10plus_bsf, converted);
        if (ret >= 0)
            ret = av_bsf_receive_packet(ctx->hdr10plus_bsf, converted);
        if (ret < 0) {
            av_packet_unref(converted);
            if (ret == AVERROR(EAGAIN))
                return 0;
            MP_WARN(vd, "Dolby Vision base layer conversion failed at %.3f: %s\n",
                    pkt->pts, av_err2str(ret));
            if (ret == AVERROR(ENODATA)) {
                ctx->hdr10plus_recovery_pts = input->pts != AV_NOPTS_VALUE ?
                                             input->pts : input->dts;
                ctx->hdr10plus_failed = ctx->hdr10plus_recovery_pts != AV_NOPTS_VALUE;
            }
            ctx->force_eof = !ctx->hdr10plus_failed;
            return AVERROR_EOF;
        }
        ctx->hdr10plus_input = pkt;
    }

    ret = avcodec_send_packet(ctx->avctx, converted);
    if (ret != AVERROR(EAGAIN)) {
        av_packet_unref(converted);
        ctx->hdr10plus_input = NULL;
    }
    return ret;
}

static int send_packet(struct mp_filter *vd, struct demux_packet *pkt)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    AVCodecContext *avctx = ctx->avctx;

    if (ctx->num_requeue_packets && ctx->requeue_packets[0] != pkt)
        return AVERROR(EAGAIN); // cannot consume the packet

    if (ctx->hwdec_failed)
        return AVERROR(EAGAIN);

    if (!ctx->avctx || (ctx->deferred_eof_reset && !pkt))
        return AVERROR_EOF;
    if (ctx->deferred_eof_reset)
        reset_avctx(vd);

    prepare_decoding(vd);

    // The EL decoder handles its own random access and needs parameter-set
    // packets even when the demuxer has not marked them as keyframes.
    if (ctx->wait_for_keyframe > 0 && pkt && ctx->hwdec_role != HWDEC_ROLE_DOVI_EL) {
        if (!pkt->keyframe && !ctx->intra_only) {
            MP_DBG(vd, "Waiting for keyframe after reinit (dropping frame).\n");
            ctx->wait_for_keyframe--;
            return 0;
        }
        ctx->wait_for_keyframe = 0;
    }

    if (avctx->skip_frame == AVDISCARD_ALL)
        return 0;

    mp_set_av_packet(ctx->avpkt, pkt, &ctx->codec_timebase);

    AVPacket *input = pkt ? ctx->avpkt : NULL;
    int ret = input && ctx->hdr10plus_bsf
        ? send_hdr10plus_packet(vd, input, pkt)
        : avcodec_send_packet(avctx, input);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
        return ret;

    if (!ret)
        ctx->packets_without_output = input ? ctx->packets_without_output + 1 : 0;

    if (ctx->hw_probing && ctx->num_sent_packets < 32 &&
        ctx->hwdec_opts->software_fallback <= 32)
    {
        pkt = pkt ? demux_copy_packet(vd->packet_pool, pkt) : NULL;
        MP_TARRAY_APPEND(ctx, ctx->sent_packets, ctx->num_sent_packets, pkt);
    }

    if (ret < 0)
        handle_err(vd);
    return ret;
}

static void send_queued_packet(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    mp_assert(ctx->num_requeue_packets);

    if (send_packet(vd, ctx->requeue_packets[0]) != AVERROR(EAGAIN)) {
        talloc_free(ctx->requeue_packets[0]);
        MP_TARRAY_REMOVE_AT(ctx->requeue_packets, ctx->num_requeue_packets, 0);
    }
}

// Returns whether decoder is still active (!EOF state).
static int decode_frame(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    AVCodecContext *avctx = ctx->avctx;

    if (!avctx || ctx->force_eof || ctx->hdr10plus_failed || ctx->deferred_eof_reset)
        return AVERROR_EOF;

    prepare_decoding(vd);

    // Re-send old packets (typically after a hwdec fallback during init).
    if (ctx->num_requeue_packets)
        send_queued_packet(vd);

    int ret = avcodec_receive_frame(avctx, ctx->pic);
    if (ret < 0) {
        if (ret == AVERROR_EOF) {
            if (!ctx->num_delay_queue) {
                // MediaCodec's flush also invalidates decoded buffers already
                // owned by downstream filters and the VO. Keep them valid at
                // EOF until the next packet or an explicit decoder reset.
                if (ctx->use_hwdec && !ctx->hwdec.copying &&
                    ctx->hwdec.pix_fmt == AV_PIX_FMT_MEDIACODEC)
                {
                    ctx->deferred_eof_reset = true;
                } else {
                    reset_avctx(vd);
                }
            }
        } else if (ret == AVERROR(EAGAIN)) {
            // just retry after caller writes a packet
        } else {
            handle_err(vd);
        }
        return ret;
    }

    ctx->packets_without_output = 0;
    mp_codec_info_from_av(avctx, ctx->codec);

    // If something was decoded successfully, it must return a frame with valid
    // data.
    mp_assert(ctx->pic->buf[0]);

    struct mp_image *mpi = mp_image_from_av_frame(ctx->pic);
    if (!mpi) {
        av_frame_unref(ctx->pic);
        return ret;
    }
    mpi->params.dovi_mapping_required = ctx->dovi_mapping_required;

    if (ctx->hwdec_role != HWDEC_ROLE_DEFAULT) {
        if (mpi->imgfmt != IMGFMT_MEDIACODEC || ctx->pic->pts == AV_NOPTS_VALUE ||
            !(mpi->hw_device_ref = av_buffer_ref(ctx->hwdec_dev))) {
            MP_ERR(vd, "Profile 7 FEL frame has no MediaCodec endpoint or PTS.\n");
            av_frame_unref(ctx->pic);
            talloc_free(mpi);
            ctx->hwdec_failed = true;
            return AVERROR_EXTERNAL;
        }
    }

    if (mpi->imgfmt == IMGFMT_CUDA && !mpi->planes[0]) {
        MP_ERR(vd, "CUDA frame without data. This is a FFmpeg bug.\n");
        talloc_free(mpi);
        handle_err(vd);
        return AVERROR_BUG;
    }

    ctx->hwdec_fail_count = 0;

    mpi->pts = mp_pts_from_av(ctx->pic->pts, &ctx->codec_timebase);
    mpi->dts = mp_pts_from_av(ctx->pic->pkt_dts, &ctx->codec_timebase);
    mpi->pkt_duration = mp_pts_from_av(ctx->pic->duration, &ctx->codec_timebase);

    av_frame_unref(ctx->pic);

    MP_TARRAY_APPEND(ctx, ctx->delay_queue, ctx->num_delay_queue, mpi);
    return ret;
}

static int receive_frame(struct mp_filter *vd, struct mp_frame *out_frame)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    int ret = decode_frame(vd);

    if (ctx->hwdec_failed) {
        // Failed hardware decoding? Try the next one, and eventually software.
        struct demux_packet **pkts = ctx->sent_packets;
        int num_pkts = ctx->num_sent_packets;
        ctx->sent_packets = NULL;
        ctx->num_sent_packets = 0;

        // Full hardware decoders may fail to open. Keep trying the remaining
        // decoders until one opens or the fallback policy requires EOF.
        do {
            force_fallback(vd);
        } while (!ctx->avctx && !ctx->force_eof);

        if (ctx->force_eof) {
            for (int n = 0; n < num_pkts; n++)
                talloc_free(pkts[n]);
            talloc_free(pkts);
            return AVERROR_EOF;
        }

        ctx->requeue_packets = pkts;
        ctx->num_requeue_packets = num_pkts;

        return 0; // force retry
    }

    if (ret == AVERROR(EAGAIN) && ctx->num_requeue_packets)
        return 0; // force retry, so send_queued_packet() gets called

    if (ctx->num_delay_queue <= ctx->max_delay_queue && ret != AVERROR_EOF)
        return ret;

    if (!ctx->num_delay_queue)
        return ret;

    struct mp_image *res = ctx->delay_queue[0];
    MP_TARRAY_REMOVE_AT(ctx->delay_queue, ctx->num_delay_queue, 0);

    res = res ? mp_img_swap_to_native(res) : NULL;
    if (!res)
        return AVERROR_UNKNOWN;

    if (ctx->use_hwdec && ctx->hwdec.copying && res->hwctx) {
        struct mp_image *sw = mp_image_hw_download(res, ctx->hwdec_swpool);
        mp_image_unrefp(&res);
        res = sw;
        if (!res) {
            MP_ERR(vd, "Could not copy back hardware decoded frame.\n");
            ctx->hwdec_fail_count = INT_MAX - 1; // force fallback
            handle_err(vd);
            return AVERROR_UNKNOWN;
        }
    }

    if (!ctx->hwdec_notified) {
        if (ctx->use_hwdec) {
            MP_INFO(vd, "Using hardware decoding (%s).\n",
                    ctx->hwdec.method_name);
        } else {
            MP_VERBOSE(vd, "Using software decoding.\n");
        }
        ctx->hwdec_notified = true;
    }

    if (ctx->hw_probing) {
        for (int n = 0; n < ctx->num_sent_packets; n++)
            demux_packet_pool_push(vd->packet_pool, ctx->sent_packets[n]);
        ctx->num_sent_packets = 0;
        ctx->hw_probing = false;
    }

    *out_frame = MAKE_FRAME(MP_FRAME_VIDEO, res);
    return 0;
}

static int control(struct mp_filter *vd, enum dec_ctrl cmd, void *arg)
{
    vd_ffmpeg_ctx *ctx = vd->priv;
    switch (cmd) {
    case VDCTRL_SET_FRAMEDROP:
        ctx->framedrop_flags = *(int *)arg;
        return CONTROL_TRUE;
    case VDCTRL_SET_EXTRA_HW_FRAMES:
        ctx->extra_hw_frames_hint = *(int *)arg;
        return CONTROL_TRUE;
    case VDCTRL_CHECK_FORCED_EOF: {
        *(bool *)arg = ctx->force_eof;
        return CONTROL_TRUE;
    }
    case VDCTRL_GET_MEDIACODEC_PENDING:
        if (!ctx->avctx || !ctx->use_hwdec || ctx->hwdec.copying ||
            ctx->hwdec.pix_fmt != AV_PIX_FMT_MEDIACODEC || ctx->force_eof ||
            ctx->deferred_eof_reset)
            return CONTROL_FALSE;
        *(unsigned int *)arg = ctx->packets_without_output;
        return CONTROL_OK;
    case VDCTRL_GET_HDR10PLUS_STATE:
        if (!ctx->hdr10plus_bsf)
            return CONTROL_FALSE;
        *(enum vd_hdr10plus_state *)arg = ctx->hdr10plus_failed ? VD_HDR10PLUS_FAILED :
            ctx->hdr10plus_can_synthesize ? VD_HDR10PLUS_SYNTHESIZING : VD_HDR10PLUS_AUTHORED;
        return CONTROL_OK;
    case VDCTRL_FALLBACK_HDR10PLUS:
        if (!ctx->hdr10plus_failed)
            return CONTROL_FALSE;
        ctx->hdr10plus_failed = false;
        reinit(vd);
        ctx->hdr10plus_recovery_pts = AV_NOPTS_VALUE;
        return ctx->avctx ? CONTROL_OK : CONTROL_ERROR;
    case VDCTRL_GET_BFRAMES: {
        AVCodecContext *avctx = ctx->avctx;
        if (!avctx)
            break;
        *(int *)arg = avctx->has_b_frames;
        return CONTROL_TRUE;
    }
    case VDCTRL_GET_HWDEC: {
        if (!ctx->hwdec_notified)
            return CONTROL_FALSE;
        *(char **)arg = ctx->use_hwdec ? ctx->hwdec.method_name : NULL;
        return CONTROL_TRUE;
    }
    case VDCTRL_GET_CODEC_NAME:
        if (!ctx->avctx)
            return CONTROL_FALSE;
        *(const char **)arg = ctx->avctx->codec->name;
        return CONTROL_TRUE;
    case VDCTRL_FORCE_HWDEC_FALLBACK:
        if (ctx->use_hwdec) {
            force_fallback(vd);
            return ctx->avctx ? CONTROL_OK : CONTROL_ERROR;
        }
        return CONTROL_FALSE;
    case VDCTRL_UPDATE_HWDEC_POLICY:
        return update_hwdec_options(ctx) && ctx->avctx && ctx->use_hwdec &&
               !ctx->hwdec_failed && !ctx->hwdec_request_reinit && !ctx->force_eof
            ? CONTROL_OK : CONTROL_FALSE;
    case VDCTRL_REINIT:
        reinit(vd);
        return CONTROL_TRUE;
    }
    return CONTROL_UNKNOWN;
}

static void vd_lavc_process(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    lavc_process(vd, &ctx->state, send_packet, receive_frame);
}

static void vd_lavc_reset(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    // Recreate the decoder on a seek so HDR10+ SEI from the old position
    // cannot affect the new one. If synthesis failed, the player will select
    // the authored-only mode before resuming the decoder.
    if (ctx->hdr10plus_bsf && !ctx->hdr10plus_failed)
        reinit(vd);
    else
        flush_all(vd);

    ctx->state = (struct lavc_state){0};
    ctx->framedrop_flags = 0;
}

static void vd_lavc_destroy(struct mp_filter *vd)
{
    vd_ffmpeg_ctx *ctx = vd->priv;

    uninit_avctx(vd);

    mp_mutex_destroy(&ctx->dr_lock);
}

static const struct mp_filter_info vd_lavc_filter = {
    .name = "vd_lavc",
    .priv_size = sizeof(vd_ffmpeg_ctx),
    .process = vd_lavc_process,
    .reset = vd_lavc_reset,
    .destroy = vd_lavc_destroy,
};

struct mp_decoder *vd_lavc_create(struct mp_filter *parent,
                                 struct mp_codec_params *codec, const char *decoder,
                                  bool hdr10plus_authored_only)
{
    struct mp_stream_info *info = mp_filter_find_stream_info(parent);
    const AVCodec *lavc_codec = avcodec_find_decoder_by_name(decoder);
    // Hardware wrapper decoders bypass the normal hwaccel selection below.
    if (info && info->force_swdec && lavc_codec &&
        (lavc_codec->capabilities &
         (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID)))
        return NULL;

    struct mp_filter *vd = mp_filter_create(parent, &vd_lavc_filter);
    if (!vd)
        return NULL;

    mp_filter_add_pin(vd, MP_PIN_IN, "in");
    mp_filter_add_pin(vd, MP_PIN_OUT, "out");

    vd->log = mp_log_new(vd, parent->log, NULL);

    vd_ffmpeg_ctx *ctx = vd->priv;
    ctx->log = vd->log;
    ctx->opts_cache = m_config_cache_alloc(ctx, vd->global, &vd_lavc_conf);
    ctx->opts = ctx->opts_cache->opts;
    ctx->hwdec_opts_cache = m_config_cache_alloc(ctx, vd->global, &hwdec_conf);
    ctx->hwdec_opts = ctx->hwdec_opts_cache->opts;
    ctx->codec = codec;
    ctx->hdr10plus_authored_only = hdr10plus_authored_only;
    ctx->hdr10plus_recovery_pts = AV_NOPTS_VALUE;
    ctx->decoder = talloc_strdup(ctx, decoder);
    ctx->hwdec_swpool = mp_image_pool_new(ctx);
    ctx->dr_pool = mp_image_pool_new(ctx);

    ctx->public.f = vd;
    ctx->public.control = control;

    mp_mutex_init(&ctx->dr_lock);

    // hwdec/DR
    if (info) {
        ctx->hwdec_devs = info->hwdec_devs;
        ctx->vo = info->dr_vo;
        ctx->force_swdec = info->force_swdec;
        ctx->hwdec_role = info->hwdec_role;
    }

    reinit(vd);

    if (!ctx->avctx) {
        talloc_free(vd);
        return NULL;
    }

    codec->codec_desc = ctx->avctx->codec_descriptor->long_name;

    return &ctx->public;
}

static void add_decoders(struct mp_decoder_list *list)
{
    mp_add_lavc_decoders(list, AVMEDIA_TYPE_VIDEO);
}

const struct mp_decoder_fns vd_lavc = {
    .add_decoders = add_decoders,
};
