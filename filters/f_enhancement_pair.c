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

#include <libavutil/buffer.h>

#include "common/common.h"
#include "common/msg.h"
#include "demux/stheader.h"
#include "f_decoder_wrapper.h"
#include "f_enhancement_pair.h"
#include "filter_internal.h"
#include "video/mp_image.h"

// PTS-match tolerance, in seconds.
#define PTS_MATCH_TOLERANCE 1e-6

// Number of frames to hold for matching.
#define QUEUE_MAX MP_ENHANCEMENT_PAIR_QUEUE_MAX
#define FEL_QUEUE_MAX 2

struct priv {
    struct mp_decoder_wrapper *el_dec;
    struct mp_pin *el_in; // el_dec->f->pins[0]

    // BL/EL frames decoded but not yet emitted as a pair.
    struct mp_image **bl_pending;
    int num_bl_pending;
    struct mp_image **el_pending;
    int num_el_pending;

    bool bl_eof;
    bool el_eof;
    bool el_seen;
    bool paired;
    bool require_fel;
    unsigned int fel_pairs;
    unsigned int mel_pairs;
    unsigned int stale_el;
};

static int pts_cmp(double a, double b)
{
    if (a == MP_NOPTS_VALUE || b == MP_NOPTS_VALUE)
        return 0;
    if (a < b - PTS_MATCH_TOLERANCE) return -1;
    if (a > b + PTS_MATCH_TOLERANCE) return  1;
    return 0;
}

// Pull available frames from `pin` into `queue` until either no data is
// ready or the queue is full. Sets *eof if the upstream signaled EOF.
static void drain_pin(struct mp_filter *f, struct mp_pin *pin,
                      struct mp_image ***queue, int *num, bool *eof, int limit)
{
    while (!*eof && *num < limit) {
        if (!mp_pin_out_request_data(pin))
            return;
        struct mp_frame fr = mp_pin_out_read(pin);
        if (fr.type == MP_FRAME_EOF) {
            *eof = true;
            return;
        }
        if (fr.type != MP_FRAME_VIDEO) {
            mp_frame_unref(&fr);
            continue;
        }
        MP_TARRAY_APPEND(f->priv, *queue, *num, fr.data);
    }
}

static void pop_head(struct mp_image ***queue, int *num)
{
    talloc_free((*queue)[0]);
    int remain = *num - 1;
    if (remain > 0)
        memmove(&(*queue)[0], &(*queue)[1], remain * sizeof((*queue)[0]));
    *num = remain;
}

static struct mp_image *take_head(struct mp_image ***queue, int *num)
{
    struct mp_image *img = (*queue)[0];
    int remain = *num - 1;
    if (remain > 0)
        memmove(&(*queue)[0], &(*queue)[1], remain * sizeof((*queue)[0]));
    *num = remain;
    return img;
}

// Downstream code expects the DV RPU and the related color/repr/HDR fields on
// the BL frame. In dual-track sources these are carried on the EL stream, so
// mirror them onto the BL here. This keeps DV bookkeeping local.
static void inherit_dovi_from_el(struct mp_image *bl, struct mp_image *el)
{
    if (bl->params.no_dovi || bl->dovi || !el->dovi)
        return;
    bl->dovi = av_buffer_ref(el->dovi);
    if (!bl->dovi)
        return;
    bl->params.repr.dovi = (void *)bl->dovi->data;
    bl->params.repr.sys = el->params.repr.sys;
    bl->params.color.primaries = el->params.color.primaries;
    bl->params.color.transfer = el->params.color.transfer;
    bl->params.color.hdr.min_luma = el->params.color.hdr.min_luma;
    bl->params.color.hdr.max_luma = el->params.color.hdr.max_luma;
    bl->params.color.hdr.max_pq_y = el->params.color.hdr.max_pq_y;
    bl->params.color.hdr.avg_pq_y = el->params.color.hdr.avg_pq_y;
}

static bool dovi_needs_el_pixels(const struct mp_image *img)
{
#if PL_API_VER >= 366
    return !img->params.repr.dovi || img->params.repr.dovi->nlq_active;
#else
    return true;
#endif
}

static bool valid_fel_pair(const struct mp_image *bl, const struct mp_image *el)
{
    if (bl->imgfmt != IMGFMT_MEDIACODEC || !bl->hw_device_ref ||
        el->imgfmt != IMGFMT_MEDIACODEC || !el->hw_device_ref ||
        bl->hw_device_ref->buffer == el->hw_device_ref->buffer ||
        ((bl->fields | el->fields) & MP_IMGFIELD_INTERLACED) ||
        bl->params.no_dovi || bl->params.no_enhancement_layer ||
        bl->params.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION || !bl->dovi)
        return false;

    // The renderer supports a whole-size or a half-size residual grid.
    return (bl->w == el->w && bl->h == el->h) ||
           (bl->w % 2 == 0 && bl->h % 2 == 0 &&
            bl->w / 2 == el->w && bl->h / 2 == el->h);
}

static void pair_process(struct mp_filter *f)
{
    struct priv *p = f->priv;
    struct mp_pin *in = f->ppins[0];
    struct mp_pin *out = f->ppins[1];

    if (p->require_fel && !mp_pin_in_needs_data(out))
        return;
    int limit = p->require_fel ? FEL_QUEUE_MAX : QUEUE_MAX;
    drain_pin(f, in, &p->bl_pending, &p->num_bl_pending, &p->bl_eof, limit);
    drain_pin(f, p->el_in, &p->el_pending, &p->num_el_pending, &p->el_eof, limit);
    if (p->require_fel && p->el_eof) {
        bool failed = false;
        mp_decoder_wrapper_control(p->el_dec, VDCTRL_CHECK_FORCED_EOF, &failed);
        if (failed) {
            MP_ERR(f, "Profile 7 FEL enhancement decoder stopped.\n");
            mp_filter_internal_mark_failed(f);
            return;
        }
    }
    if (p->num_el_pending > 0)
        p->el_seen = true;

    while (mp_pin_in_needs_data(out)) {
        if (p->num_bl_pending == 0) {
            if (p->bl_eof) {
                while (p->num_el_pending)
                    pop_head(&p->el_pending, &p->num_el_pending);
                mp_pin_in_write(out, MP_EOF_FRAME);
            }
            return;
        }

        struct mp_image *bl = p->bl_pending[0];
        int cmp = p->num_el_pending > 0
                ? pts_cmp(p->el_pending[0]->pts, bl->pts) : 0;

        if (p->require_fel &&
            (bl->pts == MP_NOPTS_VALUE || (p->num_el_pending > 0 &&
             p->el_pending[0]->pts == MP_NOPTS_VALUE))) {
            MP_ERR(f, "Profile 7 FEL frame is missing its PTS.\n");
            mp_filter_internal_mark_failed(f);
            return;
        }

        // EL older than BL: its BL partner already left or never arrived.
        if (p->num_el_pending > 0 && cmp < 0) {
            p->stale_el++;
            MP_VERBOSE(f, "dropping stale EL %.6f (oldest BL %.6f)\n",
                       p->el_pending[0]->pts, bl->pts);
            pop_head(&p->el_pending, &p->num_el_pending);
            // A full queue might have stopped requesting EL frames.
            mp_filter_internal_mark_progress(f);
            continue;
        }

        if (p->num_el_pending > 0 && cmp == 0) {
            struct mp_image *el = take_head(&p->el_pending, &p->num_el_pending);
            take_head(&p->bl_pending, &p->num_bl_pending);
            inherit_dovi_from_el(bl, el);
            if (p->require_fel && !valid_fel_pair(bl, el)) {
                MP_ERR(f, "Invalid Profile 7 FEL pair at PTS %.6f\n", bl->pts);
                talloc_free(bl);
                talloc_free(el);
                mp_filter_internal_mark_failed(f);
                return;
            }
            if (bl->params.no_enhancement_layer || !dovi_needs_el_pixels(bl)) {
                p->mel_pairs++;
                talloc_free(el);
            } else {
                p->fel_pairs++;
                bl->enhancement_layer = el;
            }
            p->paired = true;
            mp_pin_in_write(out, MAKE_FRAME(MP_FRAME_VIDEO, bl));
            continue;
        }

        // No EL match for the oldest BL. Hold BL unless we have affirmative
        // evidence no EL is coming.
        bool give_up = p->el_eof ||
                       (p->num_el_pending > 0 && cmp > 0) ||
                       (!p->require_fel && p->num_bl_pending >= limit &&
                        p->el_seen);
        if (!give_up)
            return;

        if (p->require_fel) {
            // After a seek, separate layers can reach their first decodable
            // picture at different PTS. Output starts at the first pair.
            if (!p->paired && p->num_el_pending > 0 && cmp > 0) {
                pop_head(&p->bl_pending, &p->num_bl_pending);
                mp_filter_internal_mark_progress(f);
                continue;
            }
            MP_ERR(f, "Profile 7 FEL residual missing at PTS %.6f\n", bl->pts);
            mp_filter_internal_mark_failed(f);
            return;
        }

        MP_VERBOSE(f, "emitting BL %.6f alone (%s; bl_pending=%d el_pending=%d"
                   " el head %.6f)\n", bl->pts,
                   p->el_eof ? "el_eof" :
                   (p->num_el_pending > 0 && cmp > 0) ? "el_newer" : "queue_full",
                   p->num_bl_pending, p->num_el_pending,
                   p->num_el_pending > 0 ? p->el_pending[0]->pts : -1.0);

        take_head(&p->bl_pending, &p->num_bl_pending);
        bl->enhancement_layer = NULL;
        mp_pin_in_write(out, MAKE_FRAME(MP_FRAME_VIDEO, bl));
    }
}

static void pair_reset(struct mp_filter *f)
{
    struct priv *p = f->priv;
    while (p->num_bl_pending)
        pop_head(&p->bl_pending, &p->num_bl_pending);
    while (p->num_el_pending)
        pop_head(&p->el_pending, &p->num_el_pending);
    p->bl_eof = false;
    p->el_eof = false;
    p->el_seen = false;
    p->paired = false;
}

static void pair_destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;
    while (p->num_bl_pending)
        pop_head(&p->bl_pending, &p->num_bl_pending);
    while (p->num_el_pending)
        pop_head(&p->el_pending, &p->num_el_pending);
    if (p->require_fel)
        MP_VERBOSE(f, "Profile 7 pairing: FEL=%u MEL=%u stale EL=%u\n",
                   p->fel_pairs, p->mel_pairs, p->stale_el);
    // el_dec->f is a child filter, freed by the framework after this returns.
}

static const struct mp_filter_info pair_filter = {
    .name = "enhancement_pair",
    .priv_size = sizeof(struct priv),
    .process = pair_process,
    .reset = pair_reset,
    .destroy = pair_destroy,
};

const char *mp_enhancement_pair_get_decoder_name(struct mp_filter *f)
{
    struct priv *p = f->priv;
    return mp_decoder_wrapper_get_codec_name(p->el_dec);
}

struct mp_filter *mp_enhancement_pair_create(struct mp_filter *parent,
                                             struct sh_stream *el_sh,
                                             bool force_swdec,
                                             bool require_fel)
{
    if (!el_sh)
        return NULL;

    struct mp_filter *f = mp_filter_create(parent, &pair_filter);
    if (!f)
        return NULL;
    mp_filter_add_pin(f, MP_PIN_IN,  "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");

    struct priv *p = f->priv;
    p->require_fel = require_fel;
    if (force_swdec || require_fel) {
        struct mp_stream_info *parent_info = mp_filter_find_stream_info(f);
        struct mp_stream_info *info = talloc_zero(f, struct mp_stream_info);
        if (parent_info)
            *info = *parent_info;
        info->force_swdec = force_swdec;
        info->hwdec_role = require_fel ? HWDEC_ROLE_DOVI_EL : HWDEC_ROLE_DEFAULT;
        f->stream_info = info;
        if (force_swdec) {
            MP_INFO(f, "Using software decoding for the Dolby Vision "
                       "enhancement layer to avoid sharing a MediaCodec "
                       "output surface.\n");
        }
    }
    p->el_dec = mp_decoder_wrapper_create(f, el_sh);
    if (p->el_dec && !require_fel)
        mp_decoder_wrapper_set_extra_hw_frames(p->el_dec, QUEUE_MAX);
    if (!p->el_dec || !mp_decoder_wrapper_reinit(p->el_dec)) {
        if (!require_fel) {
            MP_WARN(f, "Failed to set up enhancement-layer decoder; "
                    "rendering base layer only.\n");
        }
        talloc_free(f);
        return NULL;
    }
    if (require_fel)
        MP_VERBOSE(f, "Profile 7 FEL EL stream=%d queued frames per layer=%d\n",
                   el_sh->index, FEL_QUEUE_MAX);
    p->el_in = p->el_dec->f->pins[0];
    mp_pin_set_manual_connection_for(p->el_in, f);

    return f;
}
