/* SPDX-License-Identifier: LGPL-2.1-or-later */
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MP_NOPTS_VALUE (-1e20)
#define VDCTRL_CHECK_FORCED_EOF 1
#define MP_ERR(...) ((void)0)
#define MP_VERBOSE(...) ((void)0)
#define MP_TARRAY_APPEND(ctx, array, num, val) do { \
    (array) = realloc((array), sizeof(*(array)) * ((num) + 1)); \
    assert(array); \
    (array)[(num)++] = (val); \
} while (0)

enum { PL_COLOR_SYSTEM_BT_2020_NC = 1, PL_COLOR_SYSTEM_DOLBYVISION };
enum { PL_COLOR_LEVELS_LIMITED = 1, PL_COLOR_LEVELS_FULL };
enum { PL_COLOR_PRIM_BT_2020 = 1 };
enum { PL_COLOR_TRC_PQ = 1 };

struct mp_image_params {
    bool no_enhancement_layer;
    struct { int sys, levels; } repr;
    struct { int primaries, transfer; } color;
};

struct mp_image {
    double pts;
    bool p81, dovi;
    struct mp_image_params params;
    struct mp_image *enhancement_layer;
};

enum { MP_FRAME_VIDEO, MP_FRAME_EOF };
struct mp_frame { int type; struct mp_image *data; };
#define MP_EOF_FRAME ((struct mp_frame){ .type = MP_FRAME_EOF })
#define MAKE_FRAME(kind, img) ((struct mp_frame){ .type = kind, .data = img })

struct mp_pin {
    struct mp_image *frames[32];
    int count, next;
    struct mp_frame output;
    bool written;
};

struct mp_filter {
    void *priv;
    struct mp_pin *ppins[2];
    bool failed;
};

static bool mp_pin_out_request_data(struct mp_pin *pin)
{
    return pin->next < pin->count;
}

static struct mp_frame mp_pin_out_read(struct mp_pin *pin)
{
    struct mp_image *img = pin->frames[pin->next++];
    return img ? MAKE_FRAME(MP_FRAME_VIDEO, img) : MP_EOF_FRAME;
}

static void talloc_free(struct mp_image *img)
{
    free(img->enhancement_layer);
    free(img);
}

static void mp_frame_unref(struct mp_frame *frame) { talloc_free(frame->data); }
static bool mp_pin_in_needs_data(struct mp_pin *pin) { return !pin->written; }

static void mp_pin_in_write(struct mp_pin *pin, struct mp_frame frame)
{
    pin->output = frame;
    pin->written = true;
}

static void mp_decoder_wrapper_control(void *dec, int op, bool *failed)
{
    *failed = false;
}

static void mp_filter_internal_mark_failed(struct mp_filter *f) { f->failed = true; }
static void mp_filter_internal_mark_progress(struct mp_filter *f) {}
static void mp_filter_wakeup(struct mp_filter *f) {}
static void inherit_dovi_from_el(struct mp_image *bl, struct mp_image *el)
{
    bl->dovi |= el->dovi;
    if (bl->dovi)
        bl->params.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
}
static bool dovi_needs_el_pixels(const struct mp_image *bl) { return true; }
static bool valid_fel_surfaces(const struct mp_image *bl, const struct mp_image *el)
{
    return !bl->params.no_enhancement_layer;
}
static bool mp_image_convert_dovi_to_p81(struct mp_image *image)
{
    if (!image->dovi)
        return false;
    image->p81 = true;
    return true;
}

struct mp_output_chain { struct mp_filter *pair; };
struct demux_reader_state { bool underrun; int64_t fw_bytes; };
struct demuxer { struct demux_reader_state state; };
struct track { struct demuxer *demuxer; };
struct vo_chain {
    struct mp_output_chain *filter;
    struct track *track;
    double dovi_fel_wait_deadline;
    unsigned int dovi_fel_pairs;
};
struct MPOpts { bool pause; };
enum { STATUS_SYNCING, STATUS_READY, STATUS_PLAYING };
struct MPContext { struct MPOpts *opts; double timeout; int video_status; };
static double now;
static double mp_time_sec(void) { return now; }
static void mp_set_timeout(struct MPContext *ctx, double timeout)
{
    ctx->timeout = timeout;
}
static void demux_get_reader_state(struct demuxer *d, struct demux_reader_state *state)
{
    *state = d->state;
}
bool mp_enhancement_pair_waiting(struct mp_filter *f, unsigned int *paired);
bool mp_enhancement_pair_recover_gap(struct mp_filter *f);
static bool mp_output_chain_recover_fel_gap(struct mp_output_chain *chain)
{
    return mp_enhancement_pair_recover_gap(chain->pair);
}

static bool mp_output_chain_waiting_for_el(struct mp_output_chain *chain,
                                          unsigned int *paired)
{
    return mp_enhancement_pair_waiting(chain->pair, paired);
}

#include "dovi_fel_pairing_functions.h"

static void queue_frame(struct mp_pin *pin, double pts)
{
    assert(pin->count < (int)(sizeof(pin->frames) / sizeof(pin->frames[0])));
    struct mp_image *img = calloc(1, sizeof(*img));
    assert(img);
    img->pts = pts;
    img->dovi = true;
    pin->frames[pin->count++] = img;
}

static void queue_hdr10_frame(struct mp_pin *pin, double pts)
{
    queue_frame(pin, pts);
    struct mp_image *img = pin->frames[pin->count - 1];
    img->dovi = false;
    img->params.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
    img->params.repr.levels = PL_COLOR_LEVELS_LIMITED;
    img->params.color.primaries = PL_COLOR_PRIM_BT_2020;
    img->params.color.transfer = PL_COLOR_TRC_PQ;
}

static void fill_el_queue(struct priv *state, struct mp_pin *el)
{
    for (int n = state->num_el_pending + el->count - el->next; n < QUEUE_MAX; n++)
        queue_frame(el, 1000 + el->count);
}

static void expect_base_layer(struct mp_filter *f, struct mp_pin *out,
                              double pts, bool p81)
{
    pair_process(f);
    assert(!f->failed && out->written && out->output.type == MP_FRAME_VIDEO);
    struct mp_image *img = out->output.data;
    assert(img->pts == pts && img->p81 == p81 && !img->enhancement_layer);
    if (!p81) {
        assert(!img->dovi && img->params.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC);
        assert(img->params.color.primaries == PL_COLOR_PRIM_BT_2020);
        assert(img->params.color.transfer == PL_COLOR_TRC_PQ);
    }
    talloc_free(img);
    out->written = false;
}

static void expect_pair(struct mp_filter *f, struct mp_pin *out, double pts)
{
    for (int n = 0; n < 8 && !out->written && !f->failed; n++)
        pair_process(f);
    assert(!f->failed && out->written && out->output.type == MP_FRAME_VIDEO);
    struct mp_image *img = out->output.data;
    assert(img && img->dovi && img->enhancement_layer);
    assert(!img->p81);
    assert(img->pts == pts && img->enhancement_layer->pts == pts);
    talloc_free(img);
    out->written = false;
}

int main(void)
{
    struct mp_pin bl = {0}, el = {0}, out = {0};
    struct priv state = {
        .el_in = &el,
        .require_fel = true,
        .seek_pts = MP_NOPTS_VALUE,
    };
    struct mp_filter f = {.priv = &state, .ppins = {&bl, &out}};

    queue_frame(&bl, 0);
    queue_frame(&el, 0);
    expect_pair(&f, &out, 0);

    // The ISO has a BL access point at 39.039 and the next EL at 39.498.
    pair_reset(&f);
    queue_frame(&bl, 39.039);
    queue_frame(&bl, 39.081);
    queue_frame(&bl, 39.498);
    queue_frame(&el, 39.498);
    queue_frame(&el, 39.54);
    fill_el_queue(&state, &el);
    expect_pair(&f, &out, 39.498);

    pair_reset(&f);
    queue_frame(&bl, 79.079);
    queue_frame(&bl, 79.204);
    queue_frame(&el, 79.204);
    queue_frame(&el, 79.2461);
    fill_el_queue(&state, &el);
    expect_pair(&f, &out, 79.204);
    assert(state.fel_pairs == 3);

    // Once paired, even a 100 us offset exceeds the production tolerance.
    queue_frame(&bl, 79.246);
    queue_frame(&el, 79.288);
    pair_process(&f);
    assert(f.failed && !out.written);
    assert(!strcmp(mp_enhancement_pair_failure(&f), "Missing enhancement picture"));
    pair_reset(&f);
    free(state.bl_pending);
    free(state.el_pending);

    // A missing EL leaves BL held and schedules a wake even without input.
    bl = el = out = (struct mp_pin){0};
    state = (struct priv){
        .el_in = &el,
        .require_fel = true,
        .seek_pts = MP_NOPTS_VALUE,
    };
    f.failed = false;
    struct mp_output_chain output = {.pair = &f};
    struct demuxer demux = {0};
    struct track track = {.demuxer = &demux};
    struct vo_chain video = {.filter = &output, .track = &track};
    struct MPOpts opts = {0};
    struct MPContext ctx = {.opts = &opts, .video_status = STATUS_PLAYING};
    queue_frame(&bl, 40);
    pair_process(&f);
    assert(!dovi_fel_wait_expired(&ctx, &video) && ctx.timeout == 5);
    now = 4;
    assert(!dovi_fel_wait_expired(&ctx, &video) && ctx.timeout == 1);
    now = 5;
    assert(dovi_fel_wait_expired(&ctx, &video));
    opts.pause = true;
    assert(!dovi_fel_wait_expired(&ctx, &video) && !video.dovi_fel_wait_deadline);
    opts.pause = false;
    demux.state.underrun = true;
    assert(!dovi_fel_wait_expired(&ctx, &video) && !video.dovi_fel_wait_deadline);
    demux.state.fw_bytes = 1;
    assert(!dovi_fel_wait_expired(&ctx, &video) && ctx.timeout == 5);
    queue_frame(&el, 40);
    expect_pair(&f, &out, 40);
    assert(!dovi_fel_wait_expired(&ctx, &video) && !video.dovi_fel_wait_deadline);
    pair_reset(&f);
    queue_frame(&bl, 10);
    queue_frame(&el, 10.04);
    queue_frame(&el, 10.08);
    fill_el_queue(&state, &el);
    pair_process(&f);
    assert(!out.written && !f.failed);
    assert(!dovi_fel_wait_expired(&ctx, &video) && !video.dovi_fel_wait_deadline);
    queue_frame(&bl, 10.04);
    expect_pair(&f, &out, 10.04);

    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    state.allow_bl_fallback = true;
    mp_enhancement_pair_begin_seek(&f, 40);
    queue_frame(&bl, 40);
    queue_frame(&el, 40);
    expect_pair(&f, &out, 40);
    assert(state.seek_pts == MP_NOPTS_VALUE && !state.bl_only);

    pair_reset(&f);
    mp_enhancement_pair_begin_seek(&f, 80);
    queue_frame(&bl, 79.92);
    queue_frame(&el, 79.92);
    expect_pair(&f, &out, 79.92);
    assert(state.seek_pts == 80 && !state.bl_only);
    queue_frame(&bl, 79.96); // preroll before the requested position
    queue_frame(&bl, 80);
    queue_frame(&el, 80.04);
    queue_frame(&el, 80.08);
    fill_el_queue(&state, &el);
    expect_base_layer(&f, &out, 80, true);
    queue_frame(&bl, 80.04);
    expect_pair(&f, &out, 80.04);
    assert(state.seek_pts == MP_NOPTS_VALUE && !state.bl_only);

    // MediaCodec can return two later EL frames before the matching one.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    queue_frame(&bl, 0.042);
    queue_frame(&bl, 0.083);
    queue_frame(&el, 0.083);
    queue_frame(&el, 0.125);
    pair_process(&f);
    assert(!out.written && !f.failed);
    queue_frame(&el, 0.042);
    expect_pair(&f, &out, 0.042);
    expect_pair(&f, &out, 0.083);
    queue_frame(&bl, 0.125);
    expect_pair(&f, &out, 0.125);

    pair_reset(&f);
    mp_enhancement_pair_begin_seek(&f, 10);
    queue_frame(&bl, 10);
    pair_process(&f);
    assert(!out.written && mp_enhancement_pair_recover_gap(&f));
    expect_base_layer(&f, &out, 10, true);
    queue_frame(&bl, 10.04);
    queue_frame(&el, 10.04);
    expect_pair(&f, &out, 10.04);

    // The separate EL carries the RPU and returns later than the seek target.
    for (int preroll = 0; preroll < 2; preroll++) {
        pair_reset(&f);
        bl = el = out = (struct mp_pin){0};
        mp_enhancement_pair_begin_seek(&f, 40.50);
        if (preroll) {
            queue_hdr10_frame(&bl, 39.48);
            queue_frame(&el, 39.48);
            expect_pair(&f, &out, 39.48);
        }
        unsigned int pairs = state.fel_pairs;
        queue_frame(&el, 42.042);
        queue_frame(&el, 42.084);
        fill_el_queue(&state, &el);
        queue_hdr10_frame(&bl, 40.50);
        expect_base_layer(&f, &out, 40.50, false);
        queue_hdr10_frame(&bl, 40.54);
        expect_base_layer(&f, &out, 40.54, false);
        assert(state.fel_pairs == pairs);
        queue_hdr10_frame(&bl, 42.042);
        expect_pair(&f, &out, 42.042);
        assert(!state.bl_only && state.fel_pairs == pairs + 1);
        queue_hdr10_frame(&bl, 42.084);
        expect_pair(&f, &out, 42.084);
        assert(state.fel_pairs == pairs + 2);
    }

    // With no EL decoded yet, wait before outputting the first HDR10 frame.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    mp_enhancement_pair_begin_seek(&f, 40.50);
    queue_hdr10_frame(&bl, 40.50);
    pair_process(&f);
    assert(!out.written && mp_enhancement_pair_recover_gap(&f));
    expect_base_layer(&f, &out, 40.50, false);
    queue_hdr10_frame(&bl, 40.54);
    expect_base_layer(&f, &out, 40.54, false);
    queue_hdr10_frame(&bl, 42.042);
    queue_frame(&el, 40.50); // late EL for a BL frame already emitted
    queue_frame(&el, 42.042);
    expect_pair(&f, &out, 42.042);

    // A second seek discards the future EL kept during HDR10 playback.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    mp_enhancement_pair_begin_seek(&f, 40.50);
    queue_hdr10_frame(&bl, 40.50);
    queue_frame(&el, 42.042);
    queue_frame(&el, 42.084);
    fill_el_queue(&state, &el);
    expect_base_layer(&f, &out, 40.50, false);
    assert(state.num_el_pending == QUEUE_MAX);
    pair_reset(&f);
    assert(state.seek_pts == MP_NOPTS_VALUE && !state.bl_only &&
           !state.num_el_pending);
    mp_enhancement_pair_begin_seek(&f, 30);
    queue_hdr10_frame(&bl, 30);
    queue_frame(&el, 30);
    expect_pair(&f, &out, 30);

    // Each gap in the MKV can fall back, even after the first FEL recovery.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    unsigned int pairs = state.fel_pairs;
    mp_enhancement_pair_begin_seek(&f, 73.073);
    queue_hdr10_frame(&bl, 73.073);
    queue_frame(&el, 73.865);
    queue_frame(&el, 74.074);
    fill_el_queue(&state, &el);
    expect_base_layer(&f, &out, 73.073, false);
    queue_hdr10_frame(&bl, 73.865);
    expect_pair(&f, &out, 73.865);
    queue_frame(&bl, 74.074);
    expect_pair(&f, &out, 74.074);
    queue_hdr10_frame(&bl, 75.075);
    queue_frame(&el, 75.617);
    queue_frame(&el, 75.701);
    expect_base_layer(&f, &out, 75.075, false);
    queue_hdr10_frame(&bl, 75.617);
    expect_pair(&f, &out, 75.617);
    queue_frame(&bl, 75.701);
    expect_pair(&f, &out, 75.701);

    // An unfilled EL queue still waits for the existing deadline.
    queue_frame(&bl, 75.743);
    pair_process(&f);
    assert(!out.written && !f.failed);
    assert(!dovi_fel_wait_expired(&ctx, &video) && ctx.timeout == 5);
    now += 5;
    assert(!dovi_fel_wait_expired(&ctx, &video));
    expect_base_layer(&f, &out, 75.743, true);
    queue_frame(&bl, 76.076);
    queue_frame(&el, 76.076);
    expect_pair(&f, &out, 76.076);
    assert(state.fel_pairs == pairs + 5);

    // A paused seek still needs one frame. Keep both decoders across a
    // subsequent pair without metadata and reconstruct the next valid pair.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    opts.pause = true;
    ctx.video_status = STATUS_SYNCING;
    mp_enhancement_pair_begin_seek(&f, 73.073);
    queue_hdr10_frame(&bl, 73.073);
    pair_process(&f);
    assert(!dovi_fel_wait_expired(&ctx, &video) && ctx.timeout == 5);
    now += 5;
    assert(!dovi_fel_wait_expired(&ctx, &video));
    expect_base_layer(&f, &out, 73.073, false);
    opts.pause = false;
    ctx.video_status = STATUS_PLAYING;
    pairs = state.fel_pairs;
    queue_hdr10_frame(&bl, 73.115);
    queue_hdr10_frame(&el, 73.115);
    expect_base_layer(&f, &out, 73.115, false);
    assert(state.fel_pairs == pairs && state.num_el_pending == 0);
    queue_frame(&bl, 73.157);
    queue_frame(&el, 73.157);
    expect_pair(&f, &out, 73.157);
    assert(state.fel_pairs == pairs + 1 && !state.bl_only);

    // Matching timestamps cannot make a full-range picture an HDR10 base layer.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    queue_hdr10_frame(&bl, 75);
    bl.frames[0]->params.repr.levels = PL_COLOR_LEVELS_FULL;
    queue_hdr10_frame(&el, 75);
    pair_process(&f);
    assert(f.failed && !out.written);
    assert(!strcmp(mp_enhancement_pair_failure(&f), "Invalid enhancement pair"));
    f.failed = false;

    // A frame without RPU still needs valid HDR10 signaling to be emitted.
    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    mp_enhancement_pair_begin_seek(&f, 40.50);
    queue_frame(&bl, 40.50);
    bl.frames[0]->dovi = false;
    pair_process(&f);
    assert(!out.written && mp_enhancement_pair_recover_gap(&f));
    pair_process(&f);
    assert(f.failed && !out.written);
    assert(!strcmp(mp_enhancement_pair_failure(&f), "Missing enhancement picture"));
    pair_reset(&f);

    // At replay, an exhausted EL must not mark the first BL as unpaired.
    bl = el = out = (struct mp_pin){0};
    f.failed = false;
    pairs = state.fel_pairs;
    queue_frame(&bl, 0);
    queue_frame(&el, 0);
    expect_pair(&f, &out, 0);
    queue_frame(&bl, 0.042);
    el.frames[el.count++] = NULL; // EOF immediately after the last paired frame
    expect_base_layer(&f, &out, 0.042, true);
    bl.frames[bl.count++] = NULL;
    pair_process(&f);
    assert(out.written && out.output.type == MP_FRAME_EOF);
    assert(state.bl_eof && state.el_eof && state.bl_only);

    pair_reset(&f);
    bl = el = out = (struct mp_pin){0};
    mp_enhancement_pair_begin_seek(&f, 0);
    queue_frame(&bl, 0);
    pair_process(&f);
    assert(!out.written && !f.failed);
    queue_frame(&el, 0);
    expect_pair(&f, &out, 0);
    assert(state.fel_pairs == pairs + 2 && !state.bl_only);
    pair_reset(&f);
    free(state.bl_pending);
    free(state.el_pending);
    return 0;
}
