#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../demux/dovi_packet_pair.h"

#define AVERROR(e) (-(e))
#define AVERROR_OPTION_NOT_FOUND (-1414549496)
#define AVERROR_INVALIDDATA (-1094995529)
#define AVERROR_EOF (-541478725)
#define AV_PKT_FLAG_KEY 1
#define AV_OPT_SEARCH_CHILDREN 1
#define AV_OPT_SEARCH_FAKE_OBJ 2
#define MP_NOPTS_VALUE (-0x1p+63)
#define MP_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define mp_assert assert
#define MP_WARN(ctx, ...) ((void)(ctx))
#define MP_VERBOSE(ctx, ...) ((void)(ctx))
#define MP_INFO(ctx, ...) ((void)(ctx))
#define MP_ERR(ctx, ...) ((void)(ctx))
#define talloc_zero(ctx, type) calloc(1, sizeof(type))
#define MP_TARRAY_APPEND(ctx, arr, count, value) ((arr)[(count)++] = (value))
#define HAVE_ANDROID 1
#define PROP_VALUE_MAX 92
#define __system_property_get mock_system_property_get

enum {
    MP_ANDROID_DOVI_P7 = 1 << 0,
    MP_ANDROID_DOVI_P81 = 1 << 1,
    MP_ANDROID_HEVC_MAIN10 = 1 << 2,
    MP_ANDROID_FEL_MAIN10 = 1 << 3,
    MP_ANDROID_HEVC_HDR10PLUS = 1 << 4,
    MP_ANDROID_AV1_HDR10PLUS = 1 << 5,
};

typedef struct AVClass { int unused; } AVClass;
typedef struct AVCodec { const AVClass *priv_class; } AVCodec;
typedef struct AVOption { int unused; } AVOption;

static bool mock_fel_option = true;
static bool mock_hdr10plus_option = true;
static bool mock_av1_hdr10plus = true;
static const char *mock_android_device;

static int mock_system_property_get(const char *name, char *value)
{
    assert(!strcmp(name, "ro.product.device"));
    if (!mock_android_device)
        return 0;
    return snprintf(value, PROP_VALUE_MAX, "%s", mock_android_device);
}

static const AVCodec *avcodec_find_decoder_by_name(const char *name)
{
    static const AVClass class = {0};
    static const AVCodec codec = {.priv_class = &class};
    assert(!strcmp(name, "hevc_mediacodec"));
    return &codec;
}

static const AVOption *av_opt_find(void *object, const char *name,
                                  const char *unit, int flags, int search_flags)
{
    static const AVOption option = {0};
    assert(object);
    if (!strcmp(name, "recoverable")) {
        assert(!strcmp(unit, "hdr10plus_mode") && !flags && !search_flags);
        return mock_hdr10plus_option ? &option : NULL;
    }
    assert(!strcmp(name, "dovi_fel_layer"));
    assert(!unit && !flags && search_flags == AV_OPT_SEARCH_FAKE_OBJ);
    return mock_fel_option ? &option : NULL;
}

typedef struct AVBitStreamFilter { int unused; } AVBitStreamFilter;
typedef struct AVPacketSideData {
    void *data;
    size_t size;
    int type;
} AVPacketSideData;
typedef struct AVDOVIDecoderConfigurationRecord {
    unsigned dv_profile, bl_present_flag, el_present_flag, rpu_present_flag;
    unsigned dv_bl_signal_compatibility_id;
} AVDOVIDecoderConfigurationRecord;
typedef struct AVCodecParameters {
    int width, height, codec_id, color_trc;
    AVPacketSideData *coded_side_data;
    int nb_coded_side_data;
} AVCodecParameters;
enum { AV_PKT_DATA_DOVI_CONF };
enum { AV_CODEC_ID_HEVC = 1, AV_CODEC_ID_H264, AV_CODEC_ID_AV1 };
enum { AVCOL_TRC_SMPTE2084 = 16, AVCOL_TRC_ARIB_STD_B67 = 18 };

typedef struct AVStream {
    int index;
    AVCodecParameters *codecpar;
} AVStream;
typedef struct AVStreamGroupLayeredVideo {
    unsigned el_index;
} AVStreamGroupLayeredVideo;
typedef struct AVStreamGroup {
    struct { AVStreamGroupLayeredVideo *layered_video; } params;
    unsigned nb_streams;
    AVStream **streams;
} AVStreamGroup;

static unsigned group_num_entries(const AVStreamGroup *group)
{
    return group->nb_streams;
}

static AVStream *group_entry_stream(const AVStreamGroup *group, unsigned index)
{
    return group->streams[index];
}

static const AVPacketSideData *av_packet_side_data_get(
    const AVPacketSideData *data, int count, int type)
{
    for (int i = 0; i < count; i++)
        if (data[i].type == type)
            return &data[i];
    return NULL;
}
typedef struct AVBSFContext {
    AVCodecParameters *par_in;
    int time_base_in;
    void *priv_data;
} AVBSFContext;
typedef struct AVPacket {
    int flags, side_data_elems;
    AVPacketSideData *side_data;
} AVPacket;
struct demux_packet {
    double pts, dts, duration;
    int stream, len;
    bool keyframe;
    unsigned char *buffer;
    AVPacket *avpacket;
};
struct mp_codec_params {
    const char *codec;
    bool dovi, dv_p7_hdr10_fallback;
    bool dv_hdr10plus_conversion;
    unsigned dv_profile, dv_level, source_dv_profile, source_dv_level;
    bool dv_el_present;
    bool dovi_p7_no_mediacodec_copy;
    bool try_android_dovi_fel;
    bool prefer_android_dovi_p7;
    AVCodecParameters *lav_codecpar;
    int disp_w, disp_h;
    double fps;
};
struct sh_stream_group {
    struct sh_stream *members[2];
    unsigned num_members;
};
struct sh_stream {
    struct sh_stream_group *group;
    bool dependent_track;
    struct mp_codec_params *codec;
    struct sh_stream *el;
    int index;
};
struct stream_info {
    struct sh_stream *sh;
    struct mp_dovi_split *dovi_split;
    struct mp_dovi_split *dovi_layered_source;
};
typedef struct lavf_priv {
    const char *format_name;
    unsigned num_streams;
    struct stream_info **streams;
    bool has_dovi_layered;
} lavf_priv_t;

static bool matches_avinputformat_name(struct lavf_priv *priv, const char *name)
{
    return !strcmp(priv->format_name, name);
}

struct demux_opts { int dovi_profile7_mode; bool dovi_hdr10plus; };
struct m_obj_settings { const char *name; };
struct mp_vo_opts {
    struct m_obj_settings *video_driver_list;
    bool android_prefer_direct_video_output;
    int android_dovi_fel;
};
struct MPOpts {
    struct mp_vo_opts *vo;
    bool mock_direct, mock_default_decoder;
    int play_dir;
    const char *lavfi_complex;
    struct m_obj_settings *vf_settings;
};

static const int mp_opt_root;
static struct MPOpts *mp_get_config_group(void *parent, void *global,
                                           const void *group)
{
    assert(!parent && group == &mp_opt_root);
    struct MPOpts *opts = malloc(sizeof(*opts));
    assert(opts);
    *opts = *(struct MPOpts *)global;
    return opts;
}

static void talloc_free(void *p) { free(p); }

static bool vd_lavc_hwdec_api_preferred(const struct MPOpts *opts,
                                        const char *api, const char *codec)
{
    assert(!strcmp(api, "mediacodec"));
    assert(!strcmp(codec, "hevc") || !strcmp(codec, "av1"));
    return opts->mock_direct;
}

static bool vd_lavc_default_mediacodec_requested(const struct MPOpts *opts,
                                                const char *codec)
{
    assert(!strcmp(codec, "hevc") || !strcmp(codec, "av1"));
    return opts->mock_default_decoder;
}
struct demuxer_params { bool seekable_by_parent; };
typedef struct demuxer {
    void *priv;
    struct demux_opts *opts;
    void *global;
    struct demuxer_params *params;
    int android_support;
    bool seekable;
    int dovi_fel_policy;
    void *log;
    void *packet_pool;
} demuxer_t;

static struct sh_stream *sh_stream_dependent_sibling(struct sh_stream *bl)
{
    return bl->group ? bl->group->members[1] : bl->el;
}

static int mp_jni_dovi_decoder_support(void *log, int width, int height,
                                       double fps, int hdr10plus_format, char **hdr10plus_name)
{
    struct demuxer *demuxer = log;
    assert(width == 3840 && height == 2160 && fps == 24);
    assert(!hdr10plus_name);
    int hdr10plus_formats = MP_ANDROID_HEVC_HDR10PLUS | MP_ANDROID_AV1_HDR10PLUS;
    return demuxer->android_support & (~hdr10plus_formats | hdr10plus_format);
}

static const AVBitStreamFilter *av_bsf_get_by_name(const char *name);
static int av_bsf_alloc(const AVBitStreamFilter *filter, AVBSFContext **out);
static void av_bsf_free(AVBSFContext **context);
static AVCodecParameters *mp_codec_params_to_av(struct mp_codec_params *codec);
static int avcodec_parameters_copy(AVCodecParameters *to,
                                    const AVCodecParameters *from);
static void avcodec_parameters_free(AVCodecParameters **parameters);
static int mp_get_codec_timebase(struct mp_codec_params *codec);
static int av_opt_set(void *context, const char *option, const char *value,
                       int flags);
static int av_bsf_init(AVBSFContext *context);
static int av_bsf_list_parse_str(const char *filters, AVBSFContext **context);

static AVPacket split_output;
static struct demux_packet split_packet;
static AVBSFContext *fail_receive_for;
static AVPacket *last_sent_packet;

static AVPacket *copy_packet_data(struct demux_packet *packet)
{
    return packet->avpacket;
}

static int av_bsf_send_packet(AVBSFContext *bsf, AVPacket *packet)
{
    last_sent_packet = packet;
    return 0;
}
static void av_packet_free(AVPacket **packet) { *packet = NULL; }
static void av_bsf_flush(AVBSFContext *bsf) {}

static int av_bsf_receive_packet(AVBSFContext *bsf, AVPacket *packet)
{
    if (bsf == fail_receive_for)
        return AVERROR_INVALIDDATA;
    *packet = split_output;
    return 0;
}

static void av_packet_unref(AVPacket *packet) { packet->flags = 0; }

static struct demux_packet *new_demux_packet_from_avpacket(void *pool,
                                                          AVPacket *packet)
{
    static AVPacket ref;
    ref = *packet;
    split_packet.avpacket = &ref;
    return &split_packet;
}

static void demux_packet_copy_attribs(struct demux_packet *dst,
                                     struct demux_packet *src)
{
    dst->pts = src->pts;
    dst->dts = src->dts;
    dst->duration = src->duration;
    dst->keyframe = src->keyframe;
}

static int set_layered_dovi_config(AVCodecParameters *par, int level)
{
    assert(par);
    return 0;
}

static struct mp_dovi_split *mp_dovi_split_create_layered(
    struct demuxer *demuxer, struct sh_stream *bl, struct sh_stream *el, int mode)
{
    return NULL; // Test the pre-existing routes when a layered BSF is unavailable.
}

static int attached_rpus;
static struct demux_packet *append_layer_rpu(struct mp_dovi_split *s,
                                             struct demux_packet *base,
                                             struct demux_packet *rpu)
{
    assert(base->pts == rpu->pts);
    attached_rpus++;
    return base;
}

static void free_demux_packet(struct demux_packet *packet) { free(packet); }

#include "dovi_bsf_functions.h"

static void check_hdr10plus_decoder_dependency(void)
{
    struct mp_codec_params codec = {0};
    struct sh_stream el = {.dependent_track = true};
    struct sh_stream bl = {.codec = &codec};
    struct sh_stream_group group = {.members = {&bl, &el}, .num_members = 2};
    bl.group = el.group = &group;

    assert(sh_stream_decoder_dependent_sibling(&bl) == &el);
    codec.dv_hdr10plus_conversion = true;
    assert(sh_stream_decoder_dependent_sibling(&bl) == NULL);
    codec.dv_hdr10plus_conversion = false;
    codec.source_dv_profile = 7;
    codec.dv_profile = 8;
    assert(sh_stream_decoder_dependent_sibling(&bl) == NULL);
    assert(sh_stream_dependent_sibling(&bl) == &el);
}

static struct demux_packet *packet_at(double pts)
{
    struct demux_packet *p = calloc(1, sizeof(*p));
    assert(p);
    p->pts = pts;
    p->dts = MP_NOPTS_VALUE;
    p->len = 1;
    return p;
}

static void check_layered_p81_conversion(void)
{
    AVBSFContext bsf = {0};
    AVPacket input = {0}, staging = {0};
    struct sh_stream bl = {.index = 2};
    struct demuxer demux = {0};
    struct mp_dovi_split split = {
        .demuxer = &demux, .bl = &bl, .bsf = &bsf, .staging = &staging,
        .mode = DOVI_FILTER_P81,
    };
    unsigned char data = 1;
    struct demux_packet *base = packet_at(40);
    base->buffer = &data;
    base->avpacket = &input;
    last_sent_packet = NULL;
    mp_dovi_packet_pair_push(&split.pair, base, false);
    mp_dovi_packet_pair_push(&split.pair, packet_at(41), true);
    assert(!mp_dovi_split_read_layered_base(&split, false));
    assert(!last_sent_packet && !attached_rpus);
    mp_dovi_packet_pair_push(&split.pair, packet_at(40), true);
    base = mp_dovi_split_read_layered_base(&split, false);
    assert(base == &split_packet && base->stream == bl.index && base->pts == 40);
    assert(last_sent_packet == &input && attached_rpus == 1);
    mp_dovi_packet_pair_reset(&split.pair);

    // A drained picture without a matching RPU still goes through the BL filter.
    base = packet_at(41);
    base->buffer = &data;
    base->avpacket = &input;
    mp_dovi_packet_pair_push(&split.pair, base, false);
    last_sent_packet = NULL;
    base = mp_dovi_split_read_layered_base(&split, true);
    assert(base == &split_packet && base->pts == 41);
    assert(last_sent_packet == &input && attached_rpus == 1);
}

static void check_layered_rpu_pairing(void)
{
    struct mp_dovi_packet_pair pair = {0};
    struct demux_packet *bl, *rpu;

    // The base decoder order is 0, 2, 1, but the other track can deliver 1
    // before 2. A late RPU cannot cause BL 1 to bypass BL 2.
    mp_dovi_packet_pair_push(&pair, packet_at(0), false);
    mp_dovi_packet_pair_push(&pair, packet_at(2), false);
    mp_dovi_packet_pair_push(&pair, packet_at(1), false);
    mp_dovi_packet_pair_push(&pair, packet_at(1.00001), true);
    assert(!mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    mp_dovi_packet_pair_push(&pair, packet_at(0), true);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 0 && rpu && rpu->pts == 0);
    free_demux_packet(bl);
    free_demux_packet(rpu);
    assert(!mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    mp_dovi_packet_pair_push(&pair, packet_at(2), true);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 2 && rpu && rpu->pts == 2);
    free_demux_packet(bl);
    free_demux_packet(rpu);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 1 && rpu && rpu->pts == 1.00001);
    free_demux_packet(bl);
    free_demux_packet(rpu);

    mp_dovi_packet_pair_push(&pair, packet_at(4), true);
    for (int i = 0; i < 19; i++)
        mp_dovi_packet_pair_push(&pair, packet_at(3 + i), false);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 3 && !rpu);
    free_demux_packet(bl);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 4 && rpu && rpu->pts == 4);
    free_demux_packet(bl);
    free_demux_packet(rpu);

    mp_dovi_packet_pair_reset(&pair);

    // Fragmented MOV can deliver a full second of BL before its first EL.
    for (int i = 0; i <= 24; i++) {
        mp_dovi_packet_pair_push(&pair, packet_at(i / 24.0), false);
        assert(!mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    }
    mp_dovi_packet_pair_push(&pair, packet_at(0), true);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 0 && rpu && rpu->pts == 0);
    free_demux_packet(bl);
    free_demux_packet(rpu);
    mp_dovi_packet_pair_reset(&pair);

    // Missing decode timestamps still respect the packet limit.
    for (int i = 0; i < MP_DOVI_PAIR_CAPACITY; i++)
        mp_dovi_packet_pair_push(&pair, packet_at(0), false);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == 0 && !rpu);
    free_demux_packet(bl);

    // Seeking discards incomplete pairs even when the new position repeats.
    mp_dovi_packet_pair_push(&pair, packet_at(20), true);
    mp_dovi_packet_pair_reset(&pair);
    mp_dovi_packet_pair_push(&pair, packet_at(20), false);
    assert(!mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(mp_dovi_packet_pair_pop(&pair, true, &bl, &rpu));
    assert(bl->pts == 20 && !rpu);
    free_demux_packet(bl);

    mp_dovi_packet_pair_push(&pair, packet_at(MP_NOPTS_VALUE), true);
    mp_dovi_packet_pair_push(&pair, packet_at(MP_NOPTS_VALUE), false);
    assert(mp_dovi_packet_pair_pop(&pair, false, &bl, &rpu));
    assert(bl->pts == MP_NOPTS_VALUE && !rpu);
    free_demux_packet(bl);
    assert(!mp_dovi_packet_pair_pop(&pair, true, &bl, &rpu));
    mp_dovi_packet_pair_reset(&pair);
}

static void check_el_keyframe(void)
{
    unsigned char data = 1;
    AVPacket input = {0}, staging = {0};
    AVBSFContext bsf = {0};
    struct demuxer demuxer = {0};
    struct sh_stream el = {.index = 2};
    struct mp_dovi_split split = {
        .demuxer = &demuxer, .bsf = &bsf, .staging = &staging,
        .mode = DOVI_FILTER_SPLIT, .el = &el,
    };
    struct demux_packet bl = {
        .pts = 39, .dts = 38, .duration = 1, .stream = 1,
        .keyframe = true, .buffer = &data, .len = 1, .avpacket = &input,
    };
    split_output.flags = 0;
    struct demux_packet *packet = mp_dovi_split_dispatch(&split, &bl);
    assert(packet && !packet->keyframe && bl.keyframe);
    assert(packet->pts == bl.pts && packet->dts == bl.dts);
    assert(packet->duration == bl.duration && packet->stream == el.index);

    bl.keyframe = false;
    split_output.flags = AV_PKT_FLAG_KEY;
    packet = mp_dovi_split_dispatch(&split, &bl);
    assert(packet && packet->keyframe && !bl.keyframe);
}

enum fail_stage {
    FILTER, ALLOC, PARAMETERS, COPY, OPTION, COMPRESSION, INIT, NUM_STAGES,
};

static int failures[DOVI_FILTER_P81 + 1][NUM_STAGES];
static int attempts[DOVI_FILTER_P81 + 1], live_contexts, live_parameters;
static int checks;
static struct mp_dovi_split *active;

static int failure(enum fail_stage stage)
{
    return active ? failures[active->mode][stage] : 0;
}

static const AVBitStreamFilter *av_bsf_get_by_name(const char *name)
{
    static AVBitStreamFilter filter;
    assert(!strcmp(name, !active || active->mode == DOVI_FILTER_P81
                         ? "dovi_rpu" : "dovi_split"));
    if (active)
        attempts[active->mode]++;
    return failure(FILTER) ? NULL : &filter;
}

static int av_bsf_alloc(const AVBitStreamFilter *filter, AVBSFContext **out)
{
    assert(filter);
    if (failure(ALLOC))
        return failure(ALLOC);
    *out = calloc(1, sizeof(**out));
    assert(*out);
    (*out)->priv_data = *out;
    (*out)->par_in = calloc(1, sizeof(AVCodecParameters));
    assert((*out)->par_in);
    live_contexts++;
    return 0;
}

static void av_bsf_free(AVBSFContext **context)
{
    if (!*context)
        return;
    free((*context)->par_in);
    free(*context);
    *context = NULL;
    live_contexts--;
}

static AVCodecParameters *mp_codec_params_to_av(struct mp_codec_params *codec)
{
    assert(codec == active->bl->codec);
    if (failure(PARAMETERS))
        return NULL;
    AVCodecParameters *parameters = calloc(1, sizeof(*parameters));
    assert(parameters);
    live_parameters++;
    return parameters;
}

static int avcodec_parameters_copy(AVCodecParameters *to,
                                    const AVCodecParameters *from)
{
    assert(to && from);
    *to = *from;
    return failure(COPY);
}

static void avcodec_parameters_free(AVCodecParameters **parameters)
{
    assert(*parameters);
    free(*parameters);
    *parameters = NULL;
    live_parameters--;
}

static int mp_get_codec_timebase(struct mp_codec_params *codec)
{
    assert(codec == active->bl->codec);
    return 42;
}

static int av_opt_set(void *context, const char *option, const char *value,
                       int flags)
{
    assert(context);
    if (!active) {
        assert(!flags && !strcmp(option, "convert") && !strcmp(value, "hdr10plus"));
        return 0;
    }
    assert(flags == AV_OPT_SEARCH_CHILDREN);
    if (!strcmp(option, "compression")) {
        assert(active->mode == DOVI_FILTER_P81 && !strcmp(value, "none"));
        return failure(COMPRESSION);
    }
    assert(!strcmp(option, (active->mode == DOVI_FILTER_P81)
                           ? "convert" : "mode"));
    const char *expected = active->mode == DOVI_FILTER_P81 ? "p81"
                         : active->mode == DOVI_FILTER_HDR10 ? "bl" : "el_rpu";
    assert(!strcmp(value, expected));
    return failure(OPTION);
}

static int av_bsf_init(AVBSFContext *context)
{
    if (!active) {
        assert(context->par_in->codec_id == AV_CODEC_ID_AV1);
        return mock_av1_hdr10plus ? 0 : AVERROR_INVALIDDATA;
    }
    assert(context->time_base_in == 42);
    return failure(INIT);
}

static void check_hdr10plus(void)
{
    const int base = DEMUX_DOVI_PROFILE7_HDR10;
    const int preserve = DEMUX_DOVI_PROFILE7_PRESERVE;
    struct m_obj_settings vo[3] = {{.name = "mediacodec_embed"}};
    struct mp_vo_opts video = {.video_driver_list = vo};
    struct MPOpts config = {
        .vo = &video, .mock_direct = true, .mock_default_decoder = true,
    };
    struct demux_opts opts = {.dovi_profile7_mode = base};
    struct demuxer demux = {
        .opts = &opts, .global = &config, .log = &demux,
        .android_support = MP_ANDROID_HEVC_MAIN10 | MP_ANDROID_HEVC_HDR10PLUS,
    };
    AVCodecParameters par = {
        .codec_id = AV_CODEC_ID_HEVC, .width = 3840, .height = 2160,
        .color_trc = AVCOL_TRC_SMPTE2084,
    };
    struct mp_codec_params codec = {.codec = "hevc", .lav_codecpar = &par, .fps = 24};
    AVDOVIDecoderConfigurationRecord dovi = {
        .dv_profile = 7, .bl_present_flag = 1, .rpu_present_flag = 1,
    };

    active = NULL;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    opts.dovi_hdr10plus = true;
    mock_hdr10plus_option = false;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    mock_hdr10plus_option = true;
    assert(can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    video.android_dovi_fel = ANDROID_DOVI_FEL_REQUIRE;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    video.android_dovi_fel = 0;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, DEMUX_DOVI_PROFILE7_P81));
    vo[1].name = "gpu-next";
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    vo[1].name = NULL;
    vo[0].name = "gpu-next";
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    video.android_prefer_direct_video_output = true;
    assert(can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    demux.dovi_fel_policy = DEMUX_DOVI_FEL_BASE_ONLY;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    demux.dovi_fel_policy = DEMUX_DOVI_FEL_NONE;
    video.android_prefer_direct_video_output = false;
    vo[0].name = "mediacodec_embed";
    config.mock_direct = false;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    config.mock_direct = true;
    config.mock_default_decoder = false;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    config.mock_default_decoder = true;
    config.play_dir = -1;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    config.play_dir = 1;
    config.lavfi_complex = "graph";
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    config.lavfi_complex = NULL;
    demux.android_support = MP_ANDROID_HEVC_MAIN10;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    demux.android_support |= MP_ANDROID_HEVC_HDR10PLUS;

    dovi.dv_profile = 5;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, base));
    dovi.dv_profile = 8;
    dovi.dv_bl_signal_compatibility_id = 4;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    dovi.dv_bl_signal_compatibility_id = 1;
    par.color_trc = AVCOL_TRC_ARIB_STD_B67;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    par.color_trc = AVCOL_TRC_SMPTE2084;
    assert(can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    video.android_dovi_fel = ANDROID_DOVI_FEL_REQUIRE;
    assert(can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    video.android_dovi_fel = 0;
    opts.dovi_profile7_mode = preserve;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));

    par.codec_id = AV_CODEC_ID_AV1;
    codec.codec = "av1";
    dovi.dv_profile = 10;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    opts.dovi_profile7_mode = DEMUX_DOVI_PROFILE7_AUTO_HDR10;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    demux.android_support |= MP_ANDROID_AV1_HDR10PLUS;
    assert(can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    mock_av1_hdr10plus = false;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));
    mock_av1_hdr10plus = true;
    dovi.dv_bl_signal_compatibility_id = 4;
    assert(!can_convert_to_hdr10plus(&demux, &codec, &dovi, preserve));

    assert(!live_contexts && !live_parameters);
    checks++;
}

static void check_fel_auto(void)
{
    const int p7 = MP_ANDROID_DOVI_P7;
    const int p81 = MP_ANDROID_DOVI_P81;
    const int main10 = MP_ANDROID_HEVC_MAIN10 | MP_ANDROID_FEL_MAIN10;
    const int preserve = DEMUX_DOVI_PROFILE7_PRESERVE;
    const int hdr10 = DEMUX_DOVI_PROFILE7_HDR10;
    const int conversion = DEMUX_DOVI_PROFILE7_P81;
    const int automatic = DEMUX_DOVI_PROFILE7_AUTO;
    const int auto_hdr10 = DEMUX_DOVI_PROFILE7_AUTO_HDR10;
    const int gpu = DEMUX_DOVI_FEL_TRY_GPU;
    const int native = DEMUX_DOVI_FEL_TRY_NATIVE;
    const int native_only = DEMUX_DOVI_FEL_NATIVE_ONLY;
    const int compatible = DEMUX_DOVI_FEL_COMPATIBLE;
    const int base = DEMUX_DOVI_FEL_BASE_ONLY;
    const int none = DEMUX_DOVI_FEL_NONE;
    const struct {
        int requested, supported, policy;
        bool seekable, interleaved, separate;
        int expected;
        bool fel, native;
    } cases[] = {
        {automatic, MP_ANDROID_FEL_MAIN10, gpu, true, true, false, preserve, true, false},
        {automatic, MP_ANDROID_HEVC_MAIN10, gpu, true, true, false, hdr10, false, false},
        {automatic, p81 | main10, gpu,  true,  true,  false, preserve,   true,  false},
        {automatic, p81 | main10, none, true,  true,  false, conversion, false, false},
        {automatic, p81 | main10, gpu,  false, true,  false, conversion, false, false},
        {automatic, p81,          gpu,  true,  true,  false, conversion, false, false},
        {automatic, 0,            gpu,  true,  true,  false, hdr10,      false, false},
        {automatic, 0,         native,  true,  true,  false, hdr10,      false, false},
        {automatic, 0,            gpu, false,  true,  false, hdr10,      false, false},
        {automatic, 0,           none,  true,  true,  false, preserve,   false, false},
        {automatic, p7 | main10,  gpu,  true,  true,  false, preserve,   true,  false},
        {automatic, p7 | main10,  none, true,  true,  false, preserve,   false, false},
        {automatic, main10,       gpu,  true,  false, true,  preserve,   true,  false},
        {automatic, p81,          gpu,  true,  false, true,  conversion, false, false},
        {automatic, p81,   compatible,  true,  false, true,  conversion, false, false},
        {automatic, p81,          gpu,  true,  false, false, hdr10,      false, false},
        {auto_hdr10, p81,  compatible,  true,  false, true,  hdr10,      false, false},
        {automatic, main10,       gpu,  true,  false, false, hdr10,      false, false},
        {automatic, main10,       none, true,  false, true,  hdr10,      false, false},
        {preserve,  main10,       gpu,  true,  true,  false, preserve,   true,  false},
        {preserve,  p7,           gpu,  true,  true,  false, hdr10,      false, false},
        {preserve,  p7 | p81, compatible, true, true, false, conversion, false, false},
        {preserve,  p7,          none,  true,  true,  false, preserve,   false, false},
        {hdr10,     main10,       gpu,  true,  true,  false, hdr10,      false, false},
        {conversion, main10,     gpu,  true,  true,  false, conversion, false, false},
        {automatic, p7 | p81 | main10, native, true, true, false, preserve, true, true},
        {automatic, p7 | p81, native, true, true, false, preserve, false, true},
        {automatic, p7 | main10, native_only, true, true, false, preserve, false, true},
        {automatic, p7 | p81 | main10, compatible, true, true, false, conversion, false, false},
        {automatic, p7 | main10, compatible, true, true, false, hdr10, false, false},
        {automatic, p7, compatible, true, true, false, hdr10, false, false},
        {automatic, p7 | p81 | main10, base, true, true, false, hdr10, false, false},
        {conversion, p81, base, true, false, true, hdr10, false, false},
        {auto_hdr10, p7 | p81 | main10, gpu, true, true, false, preserve, true, false},
        {auto_hdr10, p7 | p81 | main10, compatible, true, true, false, hdr10, false, false},
    };
    for (int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct demux_opts opts = {.dovi_profile7_mode = cases[i].requested};
        struct demuxer demux = {
            .opts = &opts,
            .android_support = cases[i].supported,
            .seekable = cases[i].seekable,
            .dovi_fel_policy = cases[i].policy,
            .log = &demux,
        };
        struct mp_codec_params codec = {
            .dv_el_present = cases[i].interleaved,
            .disp_w = 3840,
            .disp_h = 2160,
            .fps = 24,
        };
        struct sh_stream el = {0};
        struct sh_stream bl = {.codec = &codec, .el = cases[i].separate ? &el : NULL};
        assert(mp_dovi_profile7_mode_for_stream(&demux, &bl, cases[i].interleaved,
                                               NULL) == cases[i].expected);
        assert(codec.try_android_dovi_fel == cases[i].fel);
        assert(codec.prefer_android_dovi_p7 == cases[i].native);
        assert(codec.dovi_p7_no_mediacodec_copy ==
               (cases[i].policy == base || (cases[i].policy != none &&
                cases[i].requested != hdr10 && cases[i].requested != conversion)));
        checks++;
    }
}

static void check_fel_auto_without_ffmpeg_support(void)
{
    struct demux_opts opts = {.dovi_profile7_mode = DEMUX_DOVI_PROFILE7_AUTO};
    struct demuxer demuxer = {
        .opts = &opts,
        .android_support = MP_ANDROID_DOVI_P81 | MP_ANDROID_HEVC_MAIN10 | MP_ANDROID_FEL_MAIN10,
        .seekable = true,
        .dovi_fel_policy = DEMUX_DOVI_FEL_TRY_GPU,
        .log = &demuxer,
    };
    struct mp_codec_params codec = {
        .dv_el_present = true, .disp_w = 3840, .disp_h = 2160, .fps = 24,
    };
    struct sh_stream bl = {.codec = &codec};
    mock_fel_option = false;
    assert(mp_dovi_profile7_mode_for_stream(&demuxer, &bl, true, NULL) ==
           DEMUX_DOVI_PROFILE7_P81);
    assert(!codec.try_android_dovi_fel && codec.dovi_p7_no_mediacodec_copy);
    checks++;

    demuxer.android_support = MP_ANDROID_DOVI_P7 | MP_ANDROID_HEVC_MAIN10 | MP_ANDROID_FEL_MAIN10;
    demuxer.dovi_fel_policy = DEMUX_DOVI_FEL_TRY_NATIVE;
    assert(mp_dovi_profile7_mode_for_stream(&demuxer, &bl, true, NULL) ==
           DEMUX_DOVI_PROFILE7_PRESERVE);
    assert(!codec.try_android_dovi_fel && codec.prefer_android_dovi_p7);
    checks++;
    mock_fel_option = true;
}

static void check_disc_fel_auto(void)
{
    mock_android_device = "G08";
    struct demux_opts opts = {.dovi_profile7_mode = DEMUX_DOVI_PROFILE7_AUTO_HDR10};
    struct demuxer_params params = {.seekable_by_parent = true};
    struct demuxer demux = {
        .opts = &opts, .params = &params, .log = &demux,
        .android_support = MP_ANDROID_HEVC_MAIN10 | MP_ANDROID_FEL_MAIN10,
        .dovi_fel_policy = DEMUX_DOVI_FEL_TRY_GPU,
    };
    struct mp_codec_params codec = {.disp_w = 3840, .disp_h = 2160, .fps = 24};
    struct sh_stream el = {0};
    struct sh_stream bl = {.codec = &codec, .el = &el};
    bool dual = sizeof(void *) != 4;
    assert(mp_dovi_profile7_mode_for_stream(&demux, &bl, false, NULL) ==
           (dual ? DEMUX_DOVI_PROFILE7_PRESERVE : DEMUX_DOVI_PROFILE7_HDR10));
    assert(codec.try_android_dovi_fel == dual && !codec.prefer_android_dovi_p7);
    checks++;

    codec.try_android_dovi_fel = false;
    params.seekable_by_parent = false;
    assert(mp_dovi_profile7_mode_for_stream(&demux, &bl, false, NULL) ==
           DEMUX_DOVI_PROFILE7_HDR10);
    assert(!codec.try_android_dovi_fel);
    checks++;

    params.seekable_by_parent = true;
    demux.dovi_fel_policy = DEMUX_DOVI_FEL_COMPATIBLE;
    assert(mp_dovi_profile7_mode_for_stream(&demux, &bl, false, NULL) ==
           DEMUX_DOVI_PROFILE7_HDR10);
    assert(!codec.try_android_dovi_fel);
    mock_android_device = NULL;
    checks++;
}

static void check_layered_dovi_group(bool g08)
{
    mock_android_device = g08 ? "G08" : NULL;
    const struct {
        const char *format;
        int el_codec;
        unsigned bl_profile, el_profile;
        bool has_fel, expected_fel, expected_hdr10;
        unsigned source_profile, source_level;
    } cases[] = {
        {"mpegts", AV_CODEC_ID_HEVC, 0, 0, true,  true,  false, 7, 0},
        {"mpegts", AV_CODEC_ID_HEVC, 0, 0, false, false, true,  7, 0},
        {"mpegts", AV_CODEC_ID_HEVC, 0, 7, true,  true,  false, 0, 0},
        {"mpegts", AV_CODEC_ID_HEVC, 0, 7, false, false, true,  7, 6},
        {"mov", AV_CODEC_ID_HEVC, 0, 7, true, true, false, 0, 0},
        {"matroska", AV_CODEC_ID_HEVC, 0, 7, true, true, false, 0, 0},
        {"matroska", AV_CODEC_ID_HEVC, 0, 0, true, false, false, 0, 0},
        {"mpegts", AV_CODEC_ID_HEVC, 8, 0, true,  false, false, 0, 0},
        {"mpegts", AV_CODEC_ID_HEVC, 0, 8, true,  false, false, 0, 0},
        {"mpegts", AV_CODEC_ID_H264, 0, 0, true,  false, false, 0, 0},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        AVCodecParameters bl_par = {.codec_id = AV_CODEC_ID_HEVC};
        AVCodecParameters el_par = {.codec_id = cases[i].el_codec};
        AVStream bl_st = {.index = 0, .codecpar = &bl_par};
        AVStream el_st = {.index = 1, .codecpar = &el_par};
        AVStreamGroupLayeredVideo layered = {.el_index = 1};
        AVStreamGroup group = {
            .params.layered_video = &layered,
            .nb_streams = 2,
            .streams = (AVStream *[]){&bl_st, &el_st},
        };
        struct mp_codec_params bl_codec = {
            .dv_profile = cases[i].bl_profile,
            .dovi = cases[i].bl_profile != 0,
            .disp_w = 3840, .disp_h = 2160, .fps = 24,
        };
        struct mp_codec_params el_codec = {
            .dv_profile = cases[i].el_profile,
            .dv_level = cases[i].el_profile ? 6 : 0,
            .dovi = cases[i].el_profile != 0,
        };
        struct sh_stream bl = {.codec = &bl_codec};
        struct sh_stream el = {.codec = &el_codec};
        struct stream_info bl_info = {.sh = &bl}, el_info = {.sh = &el};
        lavf_priv_t priv = {
            .format_name = cases[i].format,
            .num_streams = 2,
            .streams = (struct stream_info *[]){&bl_info, &el_info},
        };
        struct demux_opts opts = {.dovi_profile7_mode = DEMUX_DOVI_PROFILE7_AUTO_HDR10};
        struct demuxer demux = {
            .priv = &priv, .opts = &opts, .log = &demux, .seekable = true,
            .android_support = MP_ANDROID_HEVC_MAIN10 |
                (cases[i].has_fel ? MP_ANDROID_FEL_MAIN10 : 0),
            .dovi_fel_policy = DEMUX_DOVI_FEL_TRY_GPU,
        };

        handle_layered_video_group(&demux, &group);

        assert(bl.group == el.group && el.dependent_track);
        assert(sh_stream_dependent_sibling(&bl) == &el);
        bool limited = g08 && sizeof(void *) == 4 && cases[i].expected_fel;
        assert(bl_codec.try_android_dovi_fel == (cases[i].expected_fel && !limited));
        assert(bl_codec.dv_p7_hdr10_fallback == (cases[i].expected_hdr10 || limited));
        assert(bl_codec.source_dv_profile == (limited ? 7 : cases[i].source_profile));
        assert(bl_codec.source_dv_level ==
               (limited ? el_codec.dv_level : cases[i].source_level));
        assert(bl_codec.dv_profile == cases[i].bl_profile);
        free(bl.group);
        checks++;
    }
    mock_android_device = NULL;
}

static void check(int requested, bool auto_mode, bool hdr10, bool enhancement,
                  int expected_ret, int expected_mode,
                  int p81_attempts, int hdr10_attempts, int split_attempts)
{
    struct demux_opts opts = {
        .dovi_profile7_mode = auto_mode ? DEMUX_DOVI_PROFILE7_AUTO : requested,
    };
    struct demuxer demuxer = {.opts = &opts};
    struct mp_codec_params codec = {.dv_el_present = enhancement};
    struct sh_stream stream = {.codec = &codec};
    struct mp_dovi_split split = {.demuxer = &demuxer, .bl = &stream};
    active = &split;
    memset(attempts, 0, sizeof(attempts));

    int ret = init_profile7_bsf(&split, requested, hdr10);
    assert(ret == expected_ret);
    assert(attempts[DOVI_FILTER_P81] == p81_attempts);
    assert(attempts[DOVI_FILTER_HDR10] == hdr10_attempts);
    assert(attempts[DOVI_FILTER_SPLIT] == split_attempts);
    assert(codec.dv_el_present == enhancement);
    if (ret >= 0) {
        assert(split.bsf && split.mode == expected_mode);
        av_bsf_free(&split.bsf);
    } else {
        assert(!split.bsf);
    }
    assert(live_contexts == 0 && live_parameters == 0);
    memset(failures, 0, sizeof(failures));
    checks++;
}

static void check_separate_el_config(void)
{
    const AVDOVIDecoderConfigurationRecord original = {
        .dv_profile = 7,
        .bl_present_flag = 1,
        .el_present_flag = 1,
        .rpu_present_flag = 1,
    };
    AVDOVIDecoderConfigurationRecord decoder = original;
    AVPacketSideData side_data = {
        .data = &decoder,
        .size = sizeof(decoder) - 1,
        .type = AV_PKT_DATA_DOVI_CONF,
    };
    AVCodecParameters par = {
        .coded_side_data = &side_data,
        .nb_coded_side_data = 1,
    };
    struct mp_codec_params el = {.lav_codecpar = &par, .dv_el_present = true};

    normalize_dovi_el_config(&el);
    assert(decoder.bl_present_flag && el.dv_el_present);

    side_data.size = sizeof(decoder);
    normalize_dovi_el_config(&el);
    assert(!decoder.bl_present_flag && !el.dv_el_present);
    assert(decoder.el_present_flag && decoder.rpu_present_flag);
    assert(original.bl_present_flag);
    checks += 2;
}

static void check_dual_fel_device_limit(void)
{
    struct demux_opts opts = {.dovi_profile7_mode = DEMUX_DOVI_PROFILE7_AUTO};
    struct demuxer demuxer = {
        .opts = &opts, .seekable = true, .log = &demuxer,
        .dovi_fel_policy = DEMUX_DOVI_FEL_TRY_GPU,
        .android_support = MP_ANDROID_FEL_MAIN10 | MP_ANDROID_DOVI_P81,
    };
    struct mp_codec_params codec = {.dv_el_present = true, .disp_w = 3840, .disp_h = 2160, .fps = 24};
    struct sh_stream bl = {.codec = &codec};

    assert(allow_dual_mediacodec_fel(&demuxer, 3840, 2160));
    mock_android_device = "G08";
    assert(allow_dual_mediacodec_fel(&demuxer, 1920, 1080));
    assert(allow_dual_mediacodec_fel(&demuxer, 3840, 1080));
    assert(allow_dual_mediacodec_fel(&demuxer, 3840, 2160) == (sizeof(void *) != 4));
    bool dual = sizeof(void *) != 4;
    assert(mp_dovi_profile7_mode_for_stream(&demuxer, &bl, true, NULL) ==
           (dual ? DEMUX_DOVI_PROFILE7_PRESERVE : DEMUX_DOVI_PROFILE7_P81));
    assert(codec.try_android_dovi_fel == dual);
    mock_android_device = "other";
    assert(allow_dual_mediacodec_fel(&demuxer, 3840, 2160));
    mock_android_device = NULL;
    checks += 6;
}

int main(void)
{
    check_el_keyframe();
    check_layered_rpu_pairing();
    check_layered_p81_conversion();
    check_hdr10plus_decoder_dependency();
    check_hdr10plus();
    check_dual_fel_device_limit();
    check(DEMUX_DOVI_PROFILE7_PRESERVE, false, false, true,
          0, DOVI_FILTER_SPLIT, 0, 0, 1);
    check(DEMUX_DOVI_PROFILE7_HDR10, false, true, true,
          0, DOVI_FILTER_HDR10, 0, 1, 0);
    check(DEMUX_DOVI_PROFILE7_P81, false, true, true,
          0, DOVI_FILTER_P81, 1, 0, 0);

    // Missing conversion support retains the supported custom output paths.
    failures[DOVI_FILTER_P81][FILTER] = AVERROR(ENOENT);
    check(DEMUX_DOVI_PROFILE7_P81, false, false, true,
          0, DOVI_FILTER_HDR10, 1, 1, 0);
    failures[DOVI_FILTER_P81][OPTION] = AVERROR_OPTION_NOT_FOUND;
    check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
          0, DOVI_FILTER_HDR10, 1, 1, 0);
    failures[DOVI_FILTER_P81][COMPRESSION] = AVERROR_OPTION_NOT_FOUND;
    check(DEMUX_DOVI_PROFILE7_P81, true, false, true,
          0, DOVI_FILTER_SPLIT, 1, 0, 1);
    failures[DOVI_FILTER_P81][FILTER] = AVERROR(ENOENT);
    failures[DOVI_FILTER_HDR10][OPTION] = AVERROR_OPTION_NOT_FOUND;
    check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
          0, DOVI_FILTER_SPLIT, 1, 1, 1);
    failures[DOVI_FILTER_P81][FILTER] = AVERROR(ENOENT);
    check(DEMUX_DOVI_PROFILE7_P81, true, false, false,
          AVERROR(ENOENT), 0, 1, 0, 0);
    failures[DOVI_FILTER_P81][FILTER] = AVERROR(ENOENT);
    failures[DOVI_FILTER_HDR10][OPTION] = AVERROR_OPTION_NOT_FOUND;
    check(DEMUX_DOVI_PROFILE7_P81, false, true, true,
          AVERROR_OPTION_NOT_FOUND, 0, 1, 1, 0);

    // Initialization failures must stop instead of retrying a different mode.
    for (int stage = ALLOC; stage < NUM_STAGES; stage++) {
        failures[DOVI_FILTER_P81][stage] = AVERROR(ENOMEM);
        check(DEMUX_DOVI_PROFILE7_P81, false, true, true,
              AVERROR(ENOMEM), 0, 1, 0, 0);
        failures[DOVI_FILTER_P81][stage] = AVERROR(ENOMEM);
        check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
              AVERROR(ENOMEM), 0, 1, 0, 0);
    }
    for (int stage = COPY; stage < NUM_STAGES; stage++) {
        failures[DOVI_FILTER_P81][stage] = AVERROR_INVALIDDATA;
        check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
              AVERROR_INVALIDDATA, 0, 1, 0, 0);
    }
    failures[DOVI_FILTER_P81][FILTER] = AVERROR(ENOENT);
    failures[DOVI_FILTER_HDR10][COPY] = AVERROR(ENOMEM);
    check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
          AVERROR(ENOMEM), 0, 1, 1, 0);
    failures[DOVI_FILTER_P81][FILTER] = AVERROR(ENOENT);
    failures[DOVI_FILTER_HDR10][INIT] = AVERROR(EINVAL);
    check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
          AVERROR(EINVAL), 0, 1, 1, 0);
    failures[DOVI_FILTER_P81][INIT] = AVERROR(EINVAL);
    check(DEMUX_DOVI_PROFILE7_P81, true, true, true,
          AVERROR(EINVAL), 0, 1, 0, 0);
    failures[DOVI_FILTER_HDR10][ALLOC] = AVERROR(ENOMEM);
    check(DEMUX_DOVI_PROFILE7_HDR10, false, true, true,
          AVERROR(ENOMEM), 0, 0, 1, 0);
    failures[DOVI_FILTER_SPLIT][INIT] = AVERROR_INVALIDDATA;
    check(DEMUX_DOVI_PROFILE7_PRESERVE, false, false, true,
          AVERROR_INVALIDDATA, 0, 0, 0, 1);
    check_fel_auto();
    check_fel_auto_without_ffmpeg_support();
    check_disc_fel_auto();
    check_layered_dovi_group(false);
    check_layered_dovi_group(true);
    check_separate_el_config();
    printf("Dolby Vision BSF initialization and mode selection: "
           "%d cases passed\n",
           checks);
    return 0;
}
