#ifndef MPGL_HWDEC_H_
#define MPGL_HWDEC_H_

#include <libavutil/hwcontext.h>

#include "video/mp_image.h"
#include "context.h"
#include "ra.h"
#include "video/hwdec.h"

// The external producer has not made this frame available yet. Callers may
// defer it without treating the mapper as permanently broken.
#define RA_HWDEC_MAP_RETRY (-2)

// Helper to organize/load hwdecs dynamically
struct ra_hwdec_ctx {
    // Set these before calling `ra_hwdec_ctx_init`
    struct mp_log *log;
    struct mpv_global *global;
    struct ra_ctx *ra_ctx;

    bool loading_done;
    struct ra_hwdec **hwdecs;
    int num_hwdecs;
};

OPT_STRING_VALIDATE_FUNC(ra_hwdec_validate_opt);
OPT_STRING_VALIDATE_FUNC(ra_hwdec_validate_drivers_only_opt);

void ra_hwdec_ctx_init(struct ra_hwdec_ctx *ctx, struct mp_hwdec_devices *devs,
                       const char *opt, bool load_all_by_default);
void ra_hwdec_ctx_uninit(struct ra_hwdec_ctx *ctx);

void ra_hwdec_ctx_load_fmt(struct ra_hwdec_ctx *ctx, struct mp_hwdec_devices *devs,
                           struct hwdec_imgfmt_request *params);

// Gets the right `ra_hwdec` for a format, if any
struct ra_hwdec *ra_hwdec_get(struct ra_hwdec_ctx *ctx, int imgfmt);
struct ra_hwdec *ra_hwdec_get_for_image(struct ra_hwdec_ctx *ctx,
                                        const struct mp_image *image);

struct ra_hwdec {
    const struct ra_hwdec_driver *driver;
    struct mp_log *log;
    struct mpv_global *global;
    struct ra_ctx *ra_ctx;
    struct mp_hwdec_devices *devs;
    enum mp_hwdec_role role;
    // Borrowed from the driver for endpoint lookup on the VO thread.
    AVBufferRef *av_device_ref;
    // GLSL extensions required to sample textures from this.
    const char **glsl_extensions;
    // For free use by hwdec driver
    void *priv;
    // For working around the vdpau vs. vaapi mess.
    bool probing;
    // Used in overlay mode only.
    float overlay_colorkey[4];
};

// The current and previous sources can span a mapper replacement.
#define RA_HWDEC_MAX_RETAINED_SURFACES 2

// A mapper may lend a mapped texture to one queued source beyond unmap
// and even mapper destruction. Only the VO thread retains and releases it.
struct ra_hwdec_surface {
    bool retained;
    void (*release)(struct ra_hwdec_surface *surface);
};

struct ra_hwdec_mapper {
    const struct ra_hwdec_mapper_driver *driver;
    struct mp_log *log;
    struct ra *ra;
    void *priv;
    struct ra_hwdec *owner;
    // Input frame parameters, set before init(). The format is immutable;
    // renderers may update pixel aspect ratio and dynamic color metadata.
    struct mp_image_params src_params;
    // Output frame parameters (represents the format the textures return).
    // Normally set by init(), with display metadata updated as for src_params.
    // A mapper may clear dst_params_ready in init() if the output format cannot
    // be selected until the first source image has been inspected. The first
    // successful map then finalizes dst_params.
    struct mp_image_params dst_params;
    bool dst_params_ready;
    // Preserve the mapper-provided color representation across generic
    // imgfmt inference. Used when a carrier texture exposes non-RGB samples.
    bool dst_params_preserve_repr;
    // Map source crop coordinates into dst_params.crop instead of assuming
    // the mapped texture has the same geometry as the decoded frame.
    bool dst_params_map_coordinates;
    // Optional semantic mapping for a single carrier texture. Zero components
    // uses the normal mapping inferred from dst_params.imgfmt.
    int dst_num_components;
    int dst_component_mapping[4];

    // The currently mapped source image (or the image about to be mapped in
    // ->map()). NULL if unmapped. The mapper can also clear this reference if
    // the mapped textures contain a full copy.
    struct mp_image *src;

    // The mapped textures and metadata about them. These fields change if a
    // new frame is mapped (or unmapped), but otherwise remain constant.
    // The common code won't mess with these, so you can e.g. set them in the
    // .init() callback.
    struct ra_tex *tex[4];
    struct ra_hwdec_surface *surface;
};

// This can be used to map frames of a specific hw format as GL textures.
struct ra_hwdec_mapper_driver {
    // Used to create ra_hwdec_mapper.priv.
    size_t priv_size;

    // Map the first new frame while gpu-next processes a render queue reset,
    // before it acquires a new output target. This lets mappers which wait for
    // an external producer defer presentation without replacing the currently
    // displayed frame with an error color.
    bool map_on_reset;

    // Mapping consumes a one-shot decoder output. A render queue must retain
    // its sampled planes before mapping another source, rather than remap an
    // entry after the mapper has evicted it.
    bool consumes_source;

    // Whether this mapper needs the first source frame to determine dst_params
    // for the current rendering API.
    bool (*needs_dst_params_probe)(struct ra *ra);

    // Init the mapper implementation. At this point, the field src_params,
    // fns, devs, priv are initialized.
    int (*init)(struct ra_hwdec_mapper *mapper);
    // Destroy the mapper. unmap is called before this.
    void (*uninit)(struct ra_hwdec_mapper *mapper);

    // Map mapper->src as texture, and set mapper->frame to textures using it.
    // It is expected that the textures remain valid until the next unmap
    // or uninit call.
    // The function is allowed to unref mapper->src if it's not needed (i.e.
    // this function creates a copy).
    // The underlying format can change, so you might need to do some form
    // of change detection. You also must reject unsupported formats with an
    // error.
    // On error, returns negative value on error and remains unmapped.
    int (*map)(struct ra_hwdec_mapper *mapper);
    // Unmap the frame. Does nothing if already unmapped. Optional.
    void (*unmap)(struct ra_hwdec_mapper *mapper);

    // Optional. Group each use of the mapped textures by the renderer. A
    // frame can stay mapped across several renders, so drivers whose mapping
    // hands the image over to an external API for every use do that handover
    // here instead of in map/unmap.
    int (*begin_access)(struct ra_hwdec_mapper *mapper);
    void (*end_access)(struct ra_hwdec_mapper *mapper);
};

struct ra_hwdec_driver {
    // Name of the interop backend. This is used for informational purposes and
    // for use with debugging options.
    const char *name;
    // Used to create ra_hwdec.priv.
    size_t priv_size;
    // One of the hardware surface IMGFMT_ that must be passed to map_image later.
    // Terminated with a 0 entry. (Extend the array size as needed.)
    const int imgfmts[3];

    // The underlying ffmpeg hw device type this hwdec corresponds to.
    enum AVHWDeviceType device_type;

    // Create the hwdec device. It must add it to hw->devs, if applicable.
    int (*init)(struct ra_hwdec *hw);
    void (*uninit)(struct ra_hwdec *hw);

    // This will be used to create a ra_hwdec_mapper from ra_hwdec.
    const struct ra_hwdec_mapper_driver *mapper;

    // The following function provides an alternative API. Each ra_hwdec_driver
    // must have either provide a mapper or overlay_frame (not both or none), and
    // if overlay_frame is set, it operates in overlay mode. In this mode,
    // OSD etc. is rendered via OpenGL, but the video is rendered as a separate
    // layer below it.
    // Non-overlay mode is strictly preferred, so try not to use overlay mode.
    // Set the given frame as overlay, replacing the previous one. This can also
    // just change the position of the overlay.
    // hw_image==src==dst==NULL is passed to clear the overlay.
    int (*overlay_frame)(struct ra_hwdec *hw, struct mp_image *hw_image,
                         struct mp_rect *src, struct mp_rect *dst, bool newframe);
};

extern const struct ra_hwdec_driver *const ra_hwdec_drivers[];

void ra_hwdec_uninit(struct ra_hwdec *hwdec);

bool ra_hwdec_test_format(struct ra_hwdec *hwdec, int imgfmt);

struct ra_hwdec_mapper *ra_hwdec_mapper_create(struct ra_hwdec *hwdec,
                                               const struct mp_image_params *params);
void ra_hwdec_mapper_free(struct ra_hwdec_mapper **mapper);
void ra_hwdec_mapper_unmap(struct ra_hwdec_mapper *mapper);
int ra_hwdec_mapper_map(struct ra_hwdec_mapper *mapper, struct mp_image *img);
int ra_hwdec_mapper_begin_access(struct ra_hwdec_mapper *mapper);
void ra_hwdec_mapper_end_access(struct ra_hwdec_mapper *mapper);

// Get the primary image format for the given driver name.
// Returns IMGFMT_NONE if the name doesn't get matched.
int ra_hwdec_driver_get_imgfmt_for_name(const char *name);

// Get the primary hw device type for the given driver name.
// Returns AV_HWDEVICE_TYPE_NONE if the name doesn't get matched.
enum AVHWDeviceType ra_hwdec_driver_get_device_type_for_name(const char *name);

#endif
