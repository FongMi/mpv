/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dovi_fel_types.h"

#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
#define IMGFMT_MEDIACODEC 1
#define MP_IMGFIELD_INTERLACED 1
#define PL_COLOR_SYSTEM_DOLBYVISION 1
#define CLOCK_MONOTONIC 1
#define MP_TIME_S_TO_NS(s) ((s) * 1000000000)
#define MPMAX(a, b) ((a) > (b) ? (a) : (b))

typedef struct { const void *buffer; } AVBufferRef;
typedef struct { int64_t requested_time; int status; } AVMediaCodecBuffer;

enum {HWDEC_ROLE_DEFAULT, HWDEC_ROLE_DOVI_BL, HWDEC_ROLE_DOVI_EL};
struct mp_hwdec_ctx { int role; };
struct mp_hwdec_devices {
    struct mp_hwdec_ctx **hwctxs;
    int num_hwctxs, lock;
};

static int lock_calls;
static void mp_mutex_lock(int *lock) { ++*lock; ++lock_calls; }
static void mp_mutex_unlock(int *lock) { --*lock; }

enum pl_chroma_location {
    PL_CHROMA_UNKNOWN, PL_CHROMA_LEFT, PL_CHROMA_CENTER, PL_CHROMA_BOTTOM_LEFT,
};

struct mp_image_params {
    bool no_dovi, no_enhancement_layer;
    enum pl_chroma_location chroma_location;
    struct { int sys; } repr;
};

struct mp_image {
    int imgfmt, w, h, fields;
    AVBufferRef *hw_device_ref;
    const void *dovi;
    struct mp_image_params params;
    double nominal_fps;
};

struct ra_hwdec {
    int imgfmt;
    AVBufferRef *av_device_ref;
    int role;
};

struct ra_hwdec_ctx {
    struct ra_hwdec **hwdecs;
    int num_hwdecs;
};

static bool ra_hwdec_test_format(struct ra_hwdec *hwdec, int imgfmt)
{
    return hwdec->imgfmt == imgfmt;
}

struct timespec { int64_t tv_sec, tv_nsec; };
struct priv_owner { int64_t last_render_timestamp_ns; };

static int clock_gettime(int clock, struct timespec *ts)
{
    *ts = (struct timespec){.tv_sec = 1, .tv_nsec = 1234};
    return 0;
}

static int av_mediacodec_render_buffer_at_time(AVMediaCodecBuffer *buffer,
                                               int64_t timestamp_ns)
{
    buffer->requested_time = timestamp_ns;
    return buffer->status;
}

#define MP_ERR(...) ((void)0)
enum {
    VK_FORMAT_UNDEFINED,
    VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
    VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16,
    VK_CHROMA_LOCATION_COSITED_EVEN,
    VK_CHROMA_LOCATION_MIDPOINT,
    VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
    VK_SAMPLER_YCBCR_RANGE_ITU_FULL,
};

enum {
    AHARDWAREBUFFER_FORMAT_YCbCr_P010 = 0x36,
    VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT = 0x00020000,
    VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT = 0x00800000,
};

typedef uint32_t VkFormatFeatureFlags;
typedef struct { uint32_t format; } AHardwareBuffer_Desc;
typedef struct { int left, top, right, bottom; } AImageCropRect;
typedef struct { int r, g, b, a; } VkComponentMapping;
typedef struct {
    int format;
    uint64_t externalFormat;
    VkFormatFeatureFlags formatFeatures;
    int suggestedXChromaOffset, suggestedYChromaOffset;
    int suggestedYcbcrModel, suggestedYcbcrRange;
    VkComponentMapping samplerYcbcrConversionComponents;
} VkAndroidHardwareBufferFormatPropertiesANDROID;

struct ra_hwdec_mapper {
    struct { int w, h; enum pl_chroma_location chroma_location; } src_params;
};

static void pl_chroma_location_offset(enum pl_chroma_location loc, float *x, float *y)
{
    *x = -0.5;
    *y = loc == PL_CHROMA_BOTTOM_LEFT ? 0.5 : 0;
}

enum {MP_FRAME_VIDEO, MP_FRAME_AUDIO};
struct mp_frame { int type; void *data; };
struct mp_aframe { int unused; };
struct priv {
    struct mp_image_params last_format, fixed_format;
    double fps;
    int play_dir;
    enum vo_dovi_output frame_dovi_output;
    uint64_t frame_fel_id, last_fel_frame_id;
};

struct vo {
    void *priv;
    int params_mutex;
    enum vo_dovi_output dovi_output;
    uint64_t dovi_fel_frames;
};

static void correct_video_pts(struct priv *p, struct mp_image *image) {}
static void correct_audio_pts(struct priv *p, struct mp_aframe *frame) {}
static bool mp_aframe_reverse(struct mp_aframe *frame) { return true; }

static bool mp_image_params_equal(const struct mp_image_params *a,
                                  const struct mp_image_params *b)
{
    return a->chroma_location == b->chroma_location;
}

static bool mp_image_params_static_equal(const struct mp_image_params *a,
                                         const struct mp_image_params *b)
{
    return true;
}

static void fix_image_params(struct priv *p, const struct mp_image_params *params,
                             bool quiet)
{
    p->last_format = *params;
    p->fixed_format = *params;
    p->fixed_format.chroma_location = PL_CHROMA_CENTER;
}

#include "dovi_fel_functions.h"

int main(void)
{
    struct mp_hwdec_ctx dovi_bl = {.role = HWDEC_ROLE_DOVI_BL};
    struct mp_hwdec_ctx dovi_el = {.role = HWDEC_ROLE_DOVI_EL};
    struct mp_hwdec_ctx ordinary = {.role = HWDEC_ROLE_DEFAULT};
    struct mp_hwdec_ctx *devices[] = {&dovi_bl, &ordinary, &dovi_el};
    struct mp_hwdec_devices devs = {.hwctxs = devices, .num_hwctxs = 3};
    CHECK(hwdec_devices_get_n(&devs, 0) == &ordinary);
    CHECK(!hwdec_devices_get_n(&devs, 1));
    CHECK(devs.lock == 0);

    char bl_id, el_id, retired_id;
    AVBufferRef bl_ref = {.buffer = &bl_id};
    AVBufferRef el_ref = {.buffer = &el_id};
    AVBufferRef el_frame_ref = {.buffer = &el_id};
    AVBufferRef retired_ref = {.buffer = &retired_id};
    struct ra_hwdec bl_endpoint = {IMGFMT_MEDIACODEC, &bl_ref, HWDEC_ROLE_DOVI_BL};
    struct ra_hwdec el_endpoint = {IMGFMT_MEDIACODEC, &el_ref, HWDEC_ROLE_DOVI_EL};
    struct ra_hwdec ordinary_endpoint = {.imgfmt = IMGFMT_MEDIACODEC};
    struct ra_hwdec *endpoints[] = {&bl_endpoint, &el_endpoint, &ordinary_endpoint};
    struct ra_hwdec_ctx ctx = {.hwdecs = endpoints, .num_hwdecs = 2};
    struct mp_image bl = {
        .imgfmt = IMGFMT_MEDIACODEC,
        .w = 3840, .h = 2160,
        .hw_device_ref = &bl_ref,
        .dovi = &bl_id,
        .params.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION,
    };
    struct mp_image el = {
        .imgfmt = IMGFMT_MEDIACODEC,
        .w = 1920, .h = 1080,
        .hw_device_ref = &el_frame_ref,
    };

    CHECK(ra_hwdec_get_for_image(&ctx, &bl) == &bl_endpoint);
    CHECK(ra_hwdec_get_for_image(&ctx, &el) == &el_endpoint);
    CHECK(valid_fel_surfaces(&bl, &el));
    el.hw_device_ref = &retired_ref;
    CHECK(!ra_hwdec_get_for_image(&ctx, &el));
    el.hw_device_ref = &bl_ref;
    CHECK(!valid_fel_surfaces(&bl, &el));
    el.hw_device_ref = 0;
    CHECK(!valid_fel_surfaces(&bl, &el));
    CHECK(!ra_hwdec_get_for_image(&ctx, &el));
    ctx.num_hwdecs++;
    CHECK(ra_hwdec_get_for_image(&ctx, &el) == &ordinary_endpoint);
    el.hw_device_ref = &el_frame_ref;
    el.w += 2;
    CHECK(!valid_fel_surfaces(&bl, &el));
    el.w = bl.w;
    el.h = bl.h;
    CHECK(valid_fel_surfaces(&bl, &el));
    el.fields = MP_IMGFIELD_INTERLACED;
    CHECK(!valid_fel_surfaces(&bl, &el));
    el.fields = 0;
    bl.params.no_dovi = true;
    CHECK(!valid_fel_surfaces(&bl, &el));

    struct priv decoder = {0};
    struct mp_frame video = {.type = MP_FRAME_VIDEO, .data = &bl};
    bl.params.chroma_location = PL_CHROMA_LEFT;
    process_output_frame(&decoder, video);
    CHECK(bl.params.chroma_location == PL_CHROMA_LEFT);
    process_output_frame(&decoder, video);
    CHECK(bl.params.chroma_location == PL_CHROMA_LEFT);
    bl.params.chroma_location = PL_CHROMA_UNKNOWN;
    process_output_frame(&decoder, video);
    CHECK(bl.params.chroma_location == PL_CHROMA_UNKNOWN);
    bl.hw_device_ref = NULL;
    process_output_frame(&decoder, video);
    CHECK(bl.params.chroma_location == PL_CHROMA_CENTER);

    struct priv_owner bl_reader = {0}, el_reader = {0};
    AVMediaCodecBuffer buffer = {0};
    int64_t stamp;
    CHECK(render_fel_output(&bl_reader, &buffer, &stamp) == 1);
    CHECK(stamp == 1000001000 && stamp == buffer.requested_time);
    CHECK(render_fel_output(&bl_reader, &buffer, &stamp) == 1);
    CHECK(stamp == 1000002000 && stamp == buffer.requested_time);
    CHECK(render_fel_output(&el_reader, &buffer, &stamp) == 1);
    CHECK(stamp == 1000001000);
    buffer.status = -1;
    CHECK(render_fel_output(&el_reader, &buffer, &stamp) < 0);

    struct ra_hwdec_mapper mapper = {.src_params = {1920, 1080, PL_CHROMA_LEFT}};
    VkAndroidHardwareBufferFormatPropertiesANDROID props = {
        .format = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
        .samplerYcbcrConversionComponents = {1, 2, 3, 4},
    };
    AHardwareBuffer_Desc desc = {.format = AHARDWAREBUFFER_FORMAT_YCbCr_P010};
    AImageCropRect crop = {0, 0, 1920, 1080};
    CHECK(aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    CHECK(props.suggestedYcbcrModel == VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY);
    CHECK(props.suggestedYcbcrRange == VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
    CHECK(props.suggestedXChromaOffset == VK_CHROMA_LOCATION_COSITED_EVEN);
    CHECK(props.suggestedYChromaOffset == VK_CHROMA_LOCATION_MIDPOINT);
    CHECK(props.samplerYcbcrConversionComponents.r == 0);
    mapper.src_params.chroma_location = PL_CHROMA_BOTTOM_LEFT;
    CHECK(!aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    mapper.src_params.chroma_location = PL_CHROMA_UNKNOWN;
    CHECK(!aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    mapper.src_params.chroma_location = PL_CHROMA_LEFT;
    crop.left = 1;
    crop.right++;
    CHECK(!aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    crop = (AImageCropRect){0, 0, 1920, 1080};
    props.format = VK_FORMAT_UNDEFINED;
    CHECK(!aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    props.externalFormat = 1;
    props.formatFeatures = VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT;
    CHECK(!aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    props.formatFeatures |= VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
    CHECK(aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));
    desc.format = 0;
    CHECK(!aimagereader_vk_fel_format(&mapper, &props, &desc, &crop));

    struct priv renderer = {0};
    struct vo vo = {.priv = &renderer};
    int initial_lock_calls = lock_calls;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_output == VO_DOVI_NONE && vo.dovi_fel_frames == 0);
    CHECK(lock_calls == initial_lock_calls);

    renderer.frame_dovi_output = VO_DOVI_FEL;
    renderer.frame_fel_id = 8;
    publish_dovi_fel_info(&vo, false);
    CHECK(vo.dovi_output == VO_DOVI_NONE && vo.dovi_fel_frames == 0);
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_output == VO_DOVI_FEL && vo.dovi_fel_frames == 1);
    publish_dovi_fel_info(&vo, true);
    renderer.frame_fel_id = 7;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_fel_frames == 1);

    renderer.frame_fel_id = 9;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_fel_frames == 2);
    renderer.frame_dovi_output = VO_DOVI_P81;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_output == VO_DOVI_P81 && vo.dovi_fel_frames == 2);
    renderer.frame_dovi_output = VO_DOVI_HDR10;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_output == VO_DOVI_HDR10 && vo.dovi_fel_frames == 2);
    renderer.frame_dovi_output = VO_DOVI_ZERO_RESIDUAL;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_output == VO_DOVI_ZERO_RESIDUAL && vo.dovi_fel_frames == 2);
    renderer.frame_dovi_output = VO_DOVI_FEL;
    renderer.frame_fel_id = 10;
    publish_dovi_fel_info(&vo, true);
    CHECK(vo.dovi_output == VO_DOVI_FEL && vo.dovi_fel_frames == 3);
    return 0;
}
