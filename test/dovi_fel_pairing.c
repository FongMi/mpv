/* SPDX-License-Identifier: LGPL-2.1-or-later */
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define QUEUE_MAX 16
#define MP_NOPTS_VALUE (-1e20)
#define VDCTRL_CHECK_FORCED_EOF 1
#define MP_ERR(...) ((void)0)
#define MP_VERBOSE(...) ((void)0)
#define MP_TARRAY_APPEND(ctx, array, num, val) do { \
    (array) = realloc((array), sizeof(*(array)) * ((num) + 1)); \
    assert(array); \
    (array)[(num)++] = (val); \
} while (0)

struct mp_image {
    double pts;
    struct { bool no_enhancement_layer; } params;
    struct mp_image *enhancement_layer;
};

enum { MP_FRAME_VIDEO, MP_FRAME_EOF };
struct mp_frame { int type; struct mp_image *data; };
#define MP_EOF_FRAME ((struct mp_frame){ .type = MP_FRAME_EOF })
#define MAKE_FRAME(kind, img) ((struct mp_frame){ .type = kind, .data = img })

struct mp_pin {
    struct mp_image *frames[8];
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
    return MAKE_FRAME(MP_FRAME_VIDEO, pin->frames[pin->next++]);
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
static void inherit_dovi_from_el(struct mp_image *bl, struct mp_image *el) {}
static bool dovi_needs_el_pixels(const struct mp_image *bl) { return true; }
static bool valid_fel_pair(const struct mp_image *bl, const struct mp_image *el) { return true; }

#include "dovi_fel_pairing_functions.h"

static void queue_frame(struct mp_pin *pin, double pts)
{
    assert(pin->count < (int)(sizeof(pin->frames) / sizeof(pin->frames[0])));
    struct mp_image *img = calloc(1, sizeof(*img));
    assert(img);
    img->pts = pts;
    pin->frames[pin->count++] = img;
}

static void expect_pair(struct mp_filter *f, struct mp_pin *out, double pts)
{
    for (int n = 0; n < 8 && !out->written && !f->failed; n++)
        pair_process(f);
    assert(!f->failed && out->written && out->output.type == MP_FRAME_VIDEO);
    struct mp_image *img = out->output.data;
    assert(img && img->enhancement_layer);
    assert(img->pts == pts && img->enhancement_layer->pts == pts);
    talloc_free(img);
    out->written = false;
}

int main(void)
{
    struct mp_pin bl = {0}, el = {0}, out = {0};
    struct priv state = {.el_in = &el, .require_fel = true};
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
    expect_pair(&f, &out, 39.498);

    pair_reset(&f);
    queue_frame(&bl, 79.079);
    queue_frame(&bl, 79.204);
    queue_frame(&el, 79.204);
    expect_pair(&f, &out, 79.204);
    assert(state.fel_pairs == 3);

    // Once paired, even a 100 us offset exceeds the production tolerance.
    queue_frame(&bl, 79.246);
    queue_frame(&el, 79.2461);
    pair_process(&f);
    assert(f.failed && !out.written);
    pair_reset(&f);
    free(state.bl_pending);
    free(state.el_pending);
    return 0;
}
