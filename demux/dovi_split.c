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

#include <errno.h>
#include <limits.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>

#include "common/av_common.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux.h"
#include "demux/packet.h"
#include "demux/packet_pool.h"
#include "demux/stheader.h"
#include "dovi_packet_pair.h"
#include "dovi_split.h"
#include "mpv_talloc.h"
#if HAVE_ANDROID
#include <sys/system_properties.h>

#include "misc/jni.h"
#include "options/m_config.h"
#include "options/m_option.h"
#include "options/options.h"
#include "video/decode/vd_lavc.h"
#endif

enum dovi_filter_mode {
    DOVI_FILTER_SPLIT,
    DOVI_FILTER_HDR10,
    DOVI_FILTER_P81,
};

struct mp_dovi_split {
    struct demuxer *demuxer;
    struct sh_stream *bl;
    struct sh_stream *el;
    AVBSFContext *bsf;
    AVPacket *staging;
    struct sh_stream *layered_el;
    AVBSFContext *rpu_bsf;
    struct mp_dovi_packet_pair pair;
    int base_nal_length_size;
    enum dovi_filter_mode mode;
};

static void mp_dovi_split_destructor(void *p)
{
    struct mp_dovi_split *s = p;
    av_packet_free(&s->staging);
    av_bsf_free(&s->bsf);
    av_bsf_free(&s->rpu_bsf);
    mp_dovi_packet_pair_reset(&s->pair);
}

static int set_layered_dovi_config(AVCodecParameters *par, int level)
{
    AVPacketSideData *sd = av_packet_side_data_new(
        &par->coded_side_data, &par->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF,
        sizeof(AVDOVIDecoderConfigurationRecord), 0);
    if (!sd)
        return AVERROR(ENOMEM);

    AVDOVIDecoderConfigurationRecord *cfg = (void *)sd->data;
    *cfg = (AVDOVIDecoderConfigurationRecord) {
        .dv_version_major = 1, .dv_profile = 7, .dv_level = level,
        .rpu_present_flag = 1, .bl_present_flag = 1,
    };
    return 0;
}

static int init_bsf(struct mp_dovi_split *s, const char *name,
                    const char *option, const char *value)
{
    const AVBitStreamFilter *def = av_bsf_get_by_name(name);
    if (!def)
        return AVERROR(ENOENT);

    AVBSFContext *bsf = NULL;
    int ret = av_bsf_alloc(def, &bsf);
    if (ret < 0)
        return ret;

    AVCodecParameters *par = mp_codec_params_to_av(s->bl->codec);
    if (!par) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }
    ret = avcodec_parameters_copy(bsf->par_in, par);
    avcodec_parameters_free(&par);
    if (ret < 0)
        goto fail;

    bsf->time_base_in = mp_get_codec_timebase(s->bl->codec);
    if (s->layered_el) {
        ret = set_layered_dovi_config(bsf->par_in, s->bl->codec->source_dv_level);
        if (ret < 0)
            goto fail;
    }
    ret = av_opt_set(bsf, option, value, AV_OPT_SEARCH_CHILDREN);
    if (ret < 0)
        goto fail;
    if (s->mode == DOVI_FILTER_P81) {
        // Profile 8 decoder support does not imply support for compressed RPU.
        ret = av_opt_set(bsf, "compression", "none", AV_OPT_SEARCH_CHILDREN);
        if (ret < 0)
            goto fail;
    }
    ret = av_bsf_init(bsf);
    if (ret < 0)
        goto fail;

    s->bsf = bsf;
    return 0;

fail:
    av_bsf_free(&bsf);
    return ret;
}

static int init_profile7_bsf(struct mp_dovi_split *s,
                            enum demux_dovi_profile7_mode requested,
                            bool hdr10_hardware_supported)
{
    if (requested != DEMUX_DOVI_PROFILE7_P81) {
        s->mode = requested == DEMUX_DOVI_PROFILE7_HDR10
            ? DOVI_FILTER_HDR10 : DOVI_FILTER_SPLIT;
        return init_bsf(s, "dovi_split", "mode",
                        s->mode == DOVI_FILTER_HDR10 ? "bl" : "el_rpu");
    }

    s->mode = DOVI_FILTER_P81;
    int ret = init_bsf(s, "dovi_rpu", "convert", "p81");
    if (ret != AVERROR(ENOENT) && ret != AVERROR_OPTION_NOT_FOUND)
        return ret;

    bool auto_mode = s->demuxer->opts->dovi_profile7_mode ==
                     DEMUX_DOVI_PROFILE7_AUTO;
    bool require_compatible_output =
        s->demuxer->dovi_fel_policy == DEMUX_DOVI_FEL_COMPATIBLE;
    MP_WARN(s->demuxer, "Dolby Vision Profile 7: P8.1 conversion "
                        "unavailable (%s).\n", av_err2str(ret));
    if (!auto_mode || hdr10_hardware_supported || require_compatible_output) {
        s->mode = DOVI_FILTER_HDR10;
        ret = init_bsf(s, "dovi_split", "mode", "bl");
        if (require_compatible_output || !auto_mode ||
            (ret != AVERROR(ENOENT) && ret != AVERROR_OPTION_NOT_FOUND))
            return ret;
    }
    if (!s->bl->codec->dv_el_present)
        return ret;

    s->mode = DOVI_FILTER_SPLIT;
    return init_bsf(s, "dovi_split", "mode", "el_rpu");
}

static const AVDOVIDecoderConfigurationRecord *get_dovi_config(
    const AVCodecParameters *par)
{
    if (!par)
        return NULL;

    for (int i = 0; i < par->nb_coded_side_data; i++) {
        const AVPacketSideData *sd = &par->coded_side_data[i];
        if (sd->type == AV_PKT_DATA_DOVI_CONF &&
            sd->size >= sizeof(AVDOVIDecoderConfigurationRecord))
        {
            return (const void *)sd->data;
        }
    }
    return NULL;
}

static int sync_decoder_parameters(struct mp_dovi_split *s)
{
    struct mp_codec_params *codec = s->bl->codec;
    uint8_t source_profile = mp_codec_params_source_dv_profile(codec);
    uint8_t source_level = codec->source_dv_profile
        ? codec->source_dv_level : codec->dv_level;

    if (codec->lav_codecpar) {
        AVCodecParameters *filtered = avcodec_parameters_alloc();
        if (!filtered)
            return AVERROR(ENOMEM);

        int ret = avcodec_parameters_copy(filtered, s->bsf->par_out);
        if (ret < 0) {
            avcodec_parameters_free(&filtered);
            return ret;
        }
        MPSWAP(AVCodecParameters, *codec->lav_codecpar, *filtered);
        avcodec_parameters_free(&filtered);
    }

    const AVDOVIDecoderConfigurationRecord *dovi =
        get_dovi_config(s->bsf->par_out);
    bool output_dovi = dovi && dovi->rpu_present_flag;
    codec->source_dv_profile = source_profile;
    codec->source_dv_level = source_level;
    codec->dovi = output_dovi;
    codec->dv_profile = output_dovi ? dovi->dv_profile : 0;
    codec->dv_level = output_dovi ? dovi->dv_level : 0;
    return 0;
}

#if HAVE_ANDROID
static bool allow_dual_mediacodec_fel(struct demuxer *demuxer, int width,
                                      int height)
{
    if (sizeof(void *) != 4 || width < 3840 || height <= 1080)
        return true;

    char device[PROP_VALUE_MAX];
    if (!__system_property_get("ro.product.device", device) ||
        strcmp(device, "G08") != 0)
        return true;

    // The second decoder's buffers can stall UHD playback before the first frame.
    MP_VERBOSE(demuxer, "Skipping automatic dual MediaCodec FEL on TCL G08.\n");
    return false;
}

static bool mediacodec_has_dovi_fel(void)
{
    const AVCodec *codec = avcodec_find_decoder_by_name("hevc_mediacodec");
    if (!codec || !codec->priv_class)
        return false;
    const AVClass *class = codec->priv_class;
    return av_opt_find(&class, "dovi_fel_layer", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ);
}
#endif

enum demux_dovi_profile7_mode mp_dovi_profile7_mode_for_stream(
    struct demuxer *demuxer, struct sh_stream *bl,
    bool interleaved_base_and_rpu, bool *hdr10_hardware_supported)
{
    if (hdr10_hardware_supported)
        *hdr10_hardware_supported = false;
    enum demux_dovi_profile7_mode requested = demuxer->opts->dovi_profile7_mode;
    bool auto_hdr10 = requested == DEMUX_DOVI_PROFILE7_AUTO_HDR10;
    bool auto_mode = requested == DEMUX_DOVI_PROFILE7_AUTO || auto_hdr10;
    struct mp_codec_params *codec = bl->codec;
    enum demux_dovi_fel_policy policy = demuxer->dovi_fel_policy;
    if (policy == DEMUX_DOVI_FEL_BASE_ONLY) {
        codec->dovi_p7_no_mediacodec_copy = true;
        return DEMUX_DOVI_PROFILE7_HDR10;
    }
    bool managed = policy != DEMUX_DOVI_FEL_NONE;
    if (!auto_mode && (!managed || requested != DEMUX_DOVI_PROFILE7_PRESERVE))
        return requested;
    if (managed)
        codec->dovi_p7_no_mediacodec_copy = true;

#if HAVE_ANDROID
    bool seekable = demuxer->seekable ||
                    (demuxer->params && demuxer->params->seekable_by_parent);
    bool try_fel = (policy == DEMUX_DOVI_FEL_TRY_GPU ||
                    policy == DEMUX_DOVI_FEL_TRY_NATIVE) && seekable &&
        ((interleaved_base_and_rpu && codec->dv_el_present) ||
         sh_stream_dependent_sibling(bl));
    const AVCodecParameters *par = codec->lav_codecpar;
    int width = par && par->width > 0 ? par->width : codec->disp_w;
    int height = par && par->height > 0 ? par->height : codec->disp_h;
    int support = mp_jni_dovi_decoder_support(demuxer->log, width, height,
                                              codec->fps, 0, NULL);
    if (hdr10_hardware_supported)
        *hdr10_hardware_supported = support & MP_ANDROID_HEVC_MAIN10;
    MP_VERBOSE(demuxer, "Dolby Vision Profile 7: %dx%d at %.3f fps, "
               "hardware support P7=%d P8.1=%d HEVC Main10=%d FEL Main10=%d.\n",
               width, height, codec->fps, !!(support & MP_ANDROID_DOVI_P7),
               !!(support & MP_ANDROID_DOVI_P81),
               !!(support & MP_ANDROID_HEVC_MAIN10),
               !!(support & MP_ANDROID_FEL_MAIN10));
    codec->try_android_dovi_fel = try_fel &&
        (support & MP_ANDROID_FEL_MAIN10) && mediacodec_has_dovi_fel() &&
        allow_dual_mediacodec_fel(demuxer, width, height);
    bool prefer_native_p7 = policy == DEMUX_DOVI_FEL_TRY_NATIVE ||
                            policy == DEMUX_DOVI_FEL_NATIVE_ONLY;
    codec->prefer_android_dovi_p7 = prefer_native_p7 && !auto_hdr10 &&
        interleaved_base_and_rpu && (support & MP_ANDROID_DOVI_P7);
    if (codec->try_android_dovi_fel || codec->prefer_android_dovi_p7)
        return DEMUX_DOVI_PROFILE7_PRESERVE;
    if (auto_hdr10)
        return DEMUX_DOVI_PROFILE7_HDR10;
    if (!managed && interleaved_base_and_rpu && (support & MP_ANDROID_DOVI_P7))
        return DEMUX_DOVI_PROFILE7_PRESERVE;
    if ((interleaved_base_and_rpu || sh_stream_dependent_sibling(bl)) &&
        (support & MP_ANDROID_DOVI_P81))
        return DEMUX_DOVI_PROFILE7_P81;
    if (managed || (support & MP_ANDROID_HEVC_MAIN10))
        return DEMUX_DOVI_PROFILE7_HDR10;
#endif
    return auto_hdr10 ? DEMUX_DOVI_PROFILE7_HDR10 : DEMUX_DOVI_PROFILE7_PRESERVE;
}

static bool supports_hdr10plus_conversion(const AVCodecParameters *par)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name("dovi_rpu");
    AVBSFContext *bsf = NULL;
    if (!filter || av_bsf_alloc(filter, &bsf) < 0)
        return false;
    bool supported = av_opt_find(bsf->priv_data, "recoverable", "hdr10plus_mode", 0, 0);
    if (supported && par->codec_id == AV_CODEC_ID_AV1) {
        // Older FFmpeg builds expose the HEVC mode but reject AV1 at initialization.
        supported = avcodec_parameters_copy(bsf->par_in, par) >= 0 &&
                    av_opt_set(bsf->priv_data, "convert", "hdr10plus", 0) >= 0 &&
                    av_bsf_init(bsf) >= 0;
    }
    av_bsf_free(&bsf);
    return supported;
}

static void use_hdr10plus_base_layer(struct sh_stream *bl)
{
    struct mp_codec_params *codec = bl->codec;
    codec->source_dv_profile = mp_codec_params_source_dv_profile(codec);
    if (!codec->source_dv_level)
        codec->source_dv_level = codec->dv_level;
    codec->dovi = false;
    codec->dv_profile = 0;
    codec->dv_level = 0;
    codec->dv_el_present = false;
    codec->dv_p7_hdr10_fallback = false;
    // Keep the original packets and codec parameters for preroll on recovery.
    codec->dv_hdr10plus_conversion = true;
}

static bool can_convert_to_hdr10plus(
    struct demuxer *demuxer, struct mp_codec_params *codec,
    const AVDOVIDecoderConfigurationRecord *dovi,
    enum demux_dovi_profile7_mode base_mode)
{
    const AVCodecParameters *par = codec->lav_codecpar;
    if (!demuxer->opts->dovi_hdr10plus || !dovi || !dovi->bl_present_flag ||
        !dovi->rpu_present_flag || par->color_trc != AVCOL_TRC_SMPTE2084)
        return false;

    // Only upgrade a route that already prefers the PQ base layer.
    bool hevc = par->codec_id == AV_CODEC_ID_HEVC;
    bool av1 = par->codec_id == AV_CODEC_ID_AV1;
    bool p7 = hevc && dovi->dv_profile == 7 && base_mode == DEMUX_DOVI_PROFILE7_HDR10 &&
              demuxer->dovi_fel_policy != DEMUX_DOVI_FEL_BASE_ONLY;
    bool hdr10_mode = demuxer->opts->dovi_profile7_mode == DEMUX_DOVI_PROFILE7_HDR10 ||
                      demuxer->opts->dovi_profile7_mode == DEMUX_DOVI_PROFILE7_AUTO_HDR10;
    bool compatible = dovi->dv_bl_signal_compatibility_id == 1 && hdr10_mode &&
        ((hevc && dovi->dv_profile == 8) ||
         (av1 && dovi->dv_profile == 10 && !dovi->el_present_flag));
    if ((!p7 && !compatible) || !supports_hdr10plus_conversion(par))
        return false;

#if HAVE_ANDROID
    struct MPOpts *opts = mp_get_config_group(NULL, demuxer->global, &mp_opt_root);
    struct m_obj_settings *vo = opts->vo->video_driver_list;
    bool force_direct = vo && vo[0].name && !vo[1].name &&
        !strcmp(vo[0].name, "mediacodec_embed");
    bool direct = (force_direct || opts->vo->android_prefer_direct_video_output) &&
        (!p7 || opts->vo->android_dovi_fel != ANDROID_DOVI_FEL_REQUIRE) &&
        vd_lavc_hwdec_api_preferred(opts, "mediacodec", codec->codec) &&
        vd_lavc_default_mediacodec_requested(opts, codec->codec) &&
        opts->play_dir >= 0 &&
        !(opts->lavfi_complex && opts->lavfi_complex[0]) &&
        !(opts->vf_settings && opts->vf_settings[0].name);
    talloc_free(opts);
    if (!direct)
        return false;

    int width = par->width > 0 ? par->width : codec->disp_w;
    int height = par->height > 0 ? par->height : codec->disp_h;
    int hdr10plus_format = av1 ? MP_ANDROID_AV1_HDR10PLUS : MP_ANDROID_HEVC_HDR10PLUS;
    return mp_jni_dovi_decoder_support(demuxer->log, width, height, codec->fps,
                                       hdr10plus_format, NULL) & hdr10plus_format;
#else
    return true;
#endif
}

struct mp_dovi_split *mp_dovi_split_create(struct demuxer *demuxer,
                                           struct sh_stream *bl,
                                           bool allow_hdr10plus)
{
    if (!bl || bl->type != STREAM_VIDEO || !bl->codec || !bl->codec->codec)
        return NULL;

    bool hevc = strcmp(bl->codec->codec, "hevc") == 0;
    bool av1 = strcmp(bl->codec->codec, "av1") == 0;
    if (!hevc && !av1)
        return NULL;

    const AVDOVIDecoderConfigurationRecord *dovi =
        get_dovi_config(bl->codec->lav_codecpar);
    enum demux_dovi_profile7_mode requested = DEMUX_DOVI_PROFILE7_PRESERVE;
    bool hdr10_hardware_supported = false;
    if (hevc && mp_codec_params_source_dv_profile(bl->codec) == 7) {
        bool interleaved_base_and_rpu = dovi && dovi->bl_present_flag &&
                                        dovi->rpu_present_flag;
        requested = mp_dovi_profile7_mode_for_stream(
            demuxer, bl, interleaved_base_and_rpu, &hdr10_hardware_supported);
    }
    if (requested != DEMUX_DOVI_PROFILE7_PRESERVE && dovi &&
        !dovi->bl_present_flag)
    {
        MP_WARN(demuxer, "Dolby Vision Profile 7: %s requires an independently "
                         "decodable base layer; leaving this stream unchanged.\n",
                requested == DEMUX_DOVI_PROFILE7_P81
                    ? "P8.1 conversion" : "HDR10 fallback");
        return NULL;
    }
    if (allow_hdr10plus &&
        can_convert_to_hdr10plus(demuxer, bl->codec, dovi, requested))
    {
        use_hdr10plus_base_layer(bl);
        return NULL;
    }

    if (!hevc || (requested == DEMUX_DOVI_PROFILE7_PRESERVE && !bl->codec->dv_el_present))
        return NULL;

    struct mp_dovi_split *s = talloc_zero(demuxer, struct mp_dovi_split);
    talloc_set_destructor(s, mp_dovi_split_destructor);
    s->demuxer = demuxer;
    s->bl = bl;

    int ret = AVERROR(ENOMEM);
    s->staging = av_packet_alloc();
    if (!s->staging)
        goto fail;

    ret = init_profile7_bsf(s, requested, hdr10_hardware_supported);
    if (ret < 0)
        goto fail;

    if (s->mode != DOVI_FILTER_SPLIT) {
        ret = sync_decoder_parameters(s);
        if (ret < 0)
            goto fail;
        bl->codec->dv_el_present = false;
        if (s->mode == DOVI_FILTER_HDR10 &&
            mp_codec_params_source_dv_profile(bl->codec) == 7)
            bl->codec->dv_p7_hdr10_fallback = true;
        if (s->mode == DOVI_FILTER_P81) {
            MP_INFO(demuxer, "Dolby Vision Profile 7: converting to Profile 8.1.\n");
        } else {
            MP_INFO(demuxer, "Dolby Vision Profile 7: using HDR10 base layer.\n");
        }
        return s;
    }

    const AVCodecParameters *par_out = s->bsf->par_out;

    // Allocate the virtual EL sh_stream.
    struct sh_stream *el = demux_alloc_sh_stream(STREAM_VIDEO);
    el->codec->codec = "hevc";
    el->codec->native_tb_num = bl->codec->native_tb_num;
    el->codec->native_tb_den = bl->codec->native_tb_den;
    el->codec->fps = bl->codec->fps;
    el->codec->disp_w = par_out->width;
    el->codec->disp_h = par_out->height;
    if (par_out->extradata_size > 0) {
        el->codec->extradata = talloc_memdup(el->codec, par_out->extradata,
                                             par_out->extradata_size);
        el->codec->extradata_size = par_out->extradata_size;
    }
    for (int i = 0; i < par_out->nb_coded_side_data; i++) {
        const AVPacketSideData *sd = &par_out->coded_side_data[i];
        if (sd->type != AV_PKT_DATA_DOVI_CONF)
            continue;
        const AVDOVIDecoderConfigurationRecord *cfg = (const void *)sd->data;
        el->codec->dovi = true;
        el->codec->dv_profile = cfg->dv_profile;
        el->codec->dv_level = cfg->dv_level;
        el->codec->dv_el_present = cfg->el_present_flag;
        break;
    }
    el->title = talloc_strdup(el, "Dolby Vision enhancement layer");
    el->dependent_track = true;

    demux_add_sh_stream(demuxer, el);
    s->el = el;

    // Bind BL and EL into a sh_stream_group.
    struct sh_stream_group *group = talloc_zero(bl, struct sh_stream_group);
    MP_TARRAY_APPEND(group, group->members, group->num_members, bl);
    MP_TARRAY_APPEND(group, group->members, group->num_members, el);
    bl->group = group;
    el->group = group;

    MP_VERBOSE(demuxer, "Dolby Vision Profile 7 splitter: BL stream %d, "
               "virtual EL stream %d (dependent_track).\n",
               bl->index, el->index);
    return s;

fail:
    MP_WARN(demuxer, "Dolby Vision: failed to initialize bitstream filter: %s. "
                     "Leaving the bitstream unchanged.\n",
            av_err2str(ret));
    talloc_free(s);
    return NULL;
}

struct mp_dovi_split *mp_dovi_split_create_layered(
    struct demuxer *demuxer, struct sh_stream *bl, struct sh_stream *el,
    enum demux_dovi_profile7_mode mode)
{
    // The format demuxer has already verified the BL and EL relationship.
    AVDOVIDecoderConfigurationRecord dovi = {
        .dv_profile = 7, .bl_present_flag = 1, .rpu_present_flag = 1,
    };
    AVCodecParameters *par = bl->codec->lav_codecpar;
    if (!par || !el->codec->lav_codecpar ||
        par->codec_id != AV_CODEC_ID_HEVC ||
        el->codec->lav_codecpar->codec_id != AV_CODEC_ID_HEVC ||
        (mode != DEMUX_DOVI_PROFILE7_P81 &&
         !can_convert_to_hdr10plus(demuxer, bl->codec, &dovi, mode)))
        return NULL;

    struct mp_dovi_split *s = talloc_zero(demuxer, struct mp_dovi_split);
    talloc_set_destructor(s, mp_dovi_split_destructor);
    s->demuxer = demuxer;
    s->bl = bl;
    s->layered_el = el;
    s->staging = av_packet_alloc();
    int ret = AVERROR(ENOMEM);
    if (!s->staging)
        goto fail;

    const AVBitStreamFilter *filter = av_bsf_get_by_name("dovi_split");
    if (!filter) {
        ret = AVERROR(ENOENT);
        goto fail;
    }
    ret = av_bsf_alloc(filter, &s->rpu_bsf);
    if (ret >= 0) {
        ret = avcodec_parameters_copy(s->rpu_bsf->par_in, el->codec->lav_codecpar);
    }
    if (ret >= 0) {
        ret = av_opt_find(s->rpu_bsf->priv_data, "rpu", "mode", 0, 0)
            ? av_opt_set(s->rpu_bsf->priv_data, "mode", "rpu", 0)
            : AVERROR_OPTION_NOT_FOUND;
    }
    if (ret >= 0) {
        s->rpu_bsf->time_base_in = mp_get_codec_timebase(el->codec);
        ret = av_bsf_init(s->rpu_bsf);
    }
    if (ret < 0)
        goto fail;

    if (par->extradata_size >= 23 && par->extradata[0] == 1 &&
        AV_RB24(par->extradata) != 1 && AV_RB32(par->extradata) != 1)
        s->base_nal_length_size = (par->extradata[21] & 3) + 1;

    if (mode == DEMUX_DOVI_PROFILE7_P81) {
        // Attach the EL's RPU by PTS before converting the resulting access unit.
        s->mode = DOVI_FILTER_P81;
        ret = init_bsf(s, "dovi_rpu", "convert", "p81");
        if (ret >= 0)
            ret = sync_decoder_parameters(s);
        if (ret < 0)
            goto fail;
        bl->codec->dv_el_present = false;
        MP_INFO(demuxer, "Dolby Vision: converting separate layers to Profile 8.1.\n");
    } else {
        ret = set_layered_dovi_config(par, bl->codec->source_dv_level);
        if (ret < 0)
            goto fail;
        use_hdr10plus_base_layer(bl);
    }
    return s;

fail:
    MP_VERBOSE(demuxer, "Dolby Vision: layered conversion unavailable: %s.\n",
               av_err2str(ret));
    talloc_free(s);
    return NULL;
}

struct sh_stream *mp_dovi_split_layered_base(struct mp_dovi_split *s)
{
    return s && s->layered_el ? s->bl : NULL;
}

void mp_dovi_split_reset(struct mp_dovi_split *s)
{
    if (!s)
        return;
    if (s->bsf)
        av_bsf_flush(s->bsf);
    if (s->rpu_bsf)
        av_bsf_flush(s->rpu_bsf);
    mp_dovi_packet_pair_reset(&s->pair);
}

struct sh_stream *mp_dovi_split_el_stream(struct mp_dovi_split *s)
{
    return s ? s->el : NULL;
}

static AVPacket *copy_packet_data(struct demux_packet *dp)
{
    if (dp->len > INT_MAX)
        return NULL;

    AVPacket *copy = av_packet_alloc();
    if (!copy)
        return NULL;

    int ret;
    if (dp->avpacket && dp->avpacket->data == dp->buffer &&
        dp->avpacket->size == (int)dp->len)
    {
        ret = av_packet_ref(copy, dp->avpacket);
    } else {
        ret = av_new_packet(copy, (int)dp->len);
        if (ret >= 0) {
            memcpy(copy->data, dp->buffer, dp->len);
            if (dp->avpacket)
                ret = av_packet_copy_props(copy, dp->avpacket);
        }
    }
    if (ret < 0) {
        av_packet_free(&copy);
        return NULL;
    }
    copy->flags &= ~AV_PKT_FLAG_KEY;
    if (dp->keyframe)
        copy->flags |= AV_PKT_FLAG_KEY;
    return copy;
}

enum dovi_packet_result {
    DOVI_PACKET_ERROR = -1,
    DOVI_PACKET_EMPTY,
    DOVI_PACKET_READY,
};

static enum dovi_packet_result filter_packet(struct mp_dovi_split *s,
                                             AVBSFContext *bsf,
                                             struct demux_packet *src,
                                             int stream,
                                             struct demux_packet **out)
{
    *out = NULL;
    if (!bsf || !src || !src->buffer || !src->len)
        return DOVI_PACKET_ERROR;

    AVPacket *copy = copy_packet_data(src);
    if (!copy)
        return DOVI_PACKET_ERROR;

    int ret = av_bsf_send_packet(bsf, copy);
    av_packet_free(&copy);
    if (ret < 0) {
        MP_VERBOSE(s->demuxer, "%s: BSF send failed: %s\n",
                   bsf->filter->name, av_err2str(ret));
        return DOVI_PACKET_ERROR;
    }

    ret = av_bsf_receive_packet(bsf, s->staging);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
        return DOVI_PACKET_EMPTY;
    if (ret < 0) {
        MP_VERBOSE(s->demuxer, "%s: BSF receive failed: %s; flushing.\n",
                   bsf->filter->name, av_err2str(ret));
        av_bsf_flush(bsf);
        return DOVI_PACKET_ERROR;
    }

    struct demux_packet *dst =
        new_demux_packet_from_avpacket(s->demuxer->packet_pool, s->staging);
    av_packet_unref(s->staging);
    if (!dst)
        return DOVI_PACKET_ERROR;

    demux_packet_copy_attribs(dst, src);
    if (s->mode == DOVI_FILTER_SPLIT)
        dst->keyframe = dst->avpacket->flags & AV_PKT_FLAG_KEY;
    dst->stream = stream;
    *out = dst;
    return DOVI_PACKET_READY;
}

bool mp_dovi_split_filter_base(struct mp_dovi_split *s,
                               struct demux_packet **bl_dp)
{
    if (!s || s->mode == DOVI_FILTER_SPLIT)
        return true;
    if (!bl_dp || !*bl_dp)
        return false;

    struct demux_packet *filtered = NULL;
    enum dovi_packet_result ret =
        filter_packet(s, s->bsf, *bl_dp, s->bl->index, &filtered);
    if (ret == DOVI_PACKET_ERROR) {
        MP_ERR(s->demuxer, "Dolby Vision: %s filtering failed.\n",
               s->mode == DOVI_FILTER_P81 ? "P8.1" : "HDR10");
        return false;
    }

    free_demux_packet(*bl_dp);
    *bl_dp = filtered;
    return true;
}

struct demux_packet *mp_dovi_split_dispatch(struct mp_dovi_split *s,
                                            struct demux_packet *bl_dp)
{
    if (!s || s->mode != DOVI_FILTER_SPLIT || !s->el)
        return NULL;

    struct demux_packet *el_dp = NULL;
    return filter_packet(s, s->bsf, bl_dp, s->el->index, &el_dp) == DOVI_PACKET_READY
               ? el_dp : NULL;
}

void mp_dovi_split_queue_layer(struct mp_dovi_split *s, struct demux_packet *dp)
{
    if (dp->stream == s->bl->index) {
        mp_dovi_packet_pair_push(&s->pair, dp, false);
        return;
    }

    mp_assert(dp->stream == s->layered_el->index);
    AVPacket *rpu = copy_packet_data(dp);
    int ret = rpu ? av_bsf_send_packet(s->rpu_bsf, rpu) : AVERROR(ENOMEM);
    if (ret >= 0)
        ret = av_bsf_receive_packet(s->rpu_bsf, rpu);
    if (ret >= 0) {
        struct demux_packet *packet = new_demux_packet_from_avpacket(
            s->demuxer->packet_pool, rpu);
        if (packet) {
            demux_packet_copy_attribs(packet, dp);
            mp_dovi_packet_pair_push(&s->pair, packet, true);
        }
    } else if (ret != AVERROR(EAGAIN)) {
        MP_VERBOSE(s->demuxer, "Dolby Vision enhancement RPU unavailable: %s.\n",
                   av_err2str(ret));
        av_bsf_flush(s->rpu_bsf);
    }
    av_packet_free(&rpu);
    free_demux_packet(dp);
}

static struct demux_packet *append_layer_rpu(struct mp_dovi_split *s,
                                             struct demux_packet *base,
                                             struct demux_packet *rpu)
{
    // dovi_split emits exactly one RPU in Annex B. A length-prefixed BL
    // access unit needs the RPU in the same framing as its other NAL units.
    if (rpu->len <= 4 || AV_RB32(rpu->buffer) != 1)
        return base;
    const size_t size = rpu->len - 4;
    const int prefix = s->base_nal_length_size ? s->base_nal_length_size : 4;
    if (size > INT_MAX - prefix || base->len > INT_MAX - prefix - size ||
        (s->base_nal_length_size && prefix < 4 && size >= (1U << (prefix * 8))))
        return base;

    AVPacket *merged = copy_packet_data(base);
    if (!merged)
        return base;
    const int start = merged->size;
    int ret = av_grow_packet(merged, prefix + size);
    if (ret >= 0) {
        uint8_t *out = merged->data + start;
        switch (s->base_nal_length_size) {
        case 0: AV_WB32(out, 1);    break;
        case 1: AV_WB8 (out, size); break;
        case 2: AV_WB16(out, size); break;
        case 3: AV_WB24(out, size); break;
        case 4: AV_WB32(out, size); break;
        }
        memcpy(out + prefix, rpu->buffer + 4, size);
        struct demux_packet *packet = new_demux_packet_from_avpacket(
            s->demuxer->packet_pool, merged);
        if (packet) {
            demux_packet_copy_attribs(packet, base);
            packet->stream = base->stream;
            free_demux_packet(base);
            base = packet;
        }
    }
    av_packet_free(&merged);
    return base;
}

struct demux_packet *mp_dovi_split_read_layered_base(struct mp_dovi_split *s,
                                                    bool drain)
{
    struct demux_packet *base, *rpu;
    while (mp_dovi_packet_pair_pop(&s->pair, drain, &base, &rpu)) {
        if (rpu) {
            base = append_layer_rpu(s, base, rpu);
            free_demux_packet(rpu);
        }
        if (s->mode == DOVI_FILTER_P81 && !mp_dovi_split_filter_base(s, &base)) {
            free_demux_packet(base);
            continue;
        }
        if (base)
            return base;
    }
    return NULL;
}
