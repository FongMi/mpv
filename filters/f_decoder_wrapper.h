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

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "filter.h"

struct sh_stream;
struct mp_codec_params;
struct mp_image_params;
struct mp_aframe;
struct mp_decoder_list;
struct demux_packet;

// (free with talloc_free(mp_decoder_wrapper.f)
struct mp_decoder_wrapper {
    // Filter with no input and 1 output, which returns the decoded data.
    struct mp_filter *f;

    // Can be set by user.
    struct mp_recorder_sink *recorder_sink;
};

// Create the decoder wrapper for the given stream, plus underlying decoder.
// The src stream must be selected, and remain valid and selected until the
// wrapper is destroyed.
struct mp_decoder_wrapper *mp_decoder_wrapper_create(struct mp_filter *parent,
                                                     struct sh_stream *src);

// Number of extra hw surfaces the player retains on top of the default budget.
// Video only.
void mp_decoder_wrapper_set_extra_hw_frames(struct mp_decoder_wrapper *d, int n);

// Legacy decoder framedrop control.
void mp_decoder_wrapper_set_frame_drops(struct mp_decoder_wrapper *d, int num);
int mp_decoder_wrapper_get_frames_dropped(struct mp_decoder_wrapper *d);

double mp_decoder_wrapper_get_container_fps(struct mp_decoder_wrapper *d);

// Whether to prefer spdif wrapper over real decoders on next reinit.
void mp_decoder_wrapper_set_spdif_flag(struct mp_decoder_wrapper *d, bool spdif);

// Acknowledge the passthrough format after the AO accepts it. Rejected formats
// can be reinitialized without losing the input packets that produced them.
void mp_decoder_wrapper_accept_passthrough(struct mp_decoder_wrapper *d,
                                           struct mp_aframe *format);
// failed_format is the format rejected by the AO, or AF_FORMAT_UNKNOWN when
// passthrough is disabled by a filter rather than an output initialization.
bool mp_decoder_wrapper_fallback_passthrough(struct mp_decoder_wrapper *d,
                                            int failed_format, bool *passthrough,
                                            bool force_pcm);

// Whether to decode only 1 frame and then stop, and cache the frame across resets.
void mp_decoder_wrapper_set_coverart_flag(struct mp_decoder_wrapper *d, bool c);

// True if a pts reset was observed (audio only, heuristic).
bool mp_decoder_wrapper_get_pts_reset(struct mp_decoder_wrapper *d);

void mp_decoder_wrapper_set_play_dir(struct mp_decoder_wrapper *d, int dir);

struct mp_decoder_list *video_decoder_list(void);
struct mp_decoder_list *audio_decoder_list(void);

// For precise seeking: if possible, try to drop frames up until the given PTS.
// This is automatically unset if the target is reached, or on reset.
void mp_decoder_wrapper_set_start_pts(struct mp_decoder_wrapper *d, double pts);

enum vd_hdr10plus_state {
    VD_HDR10PLUS_SYNTHESIZING,
    VD_HDR10PLUS_AUTHORED,
    VD_HDR10PLUS_FAILED,
};

enum dec_ctrl {
    VDCTRL_FORCE_HWDEC_FALLBACK, // force software decoding fallback
    VDCTRL_GET_HWDEC,
    // Apply fallback-only changes without recreating an active hardware decoder.
    VDCTRL_UPDATE_HWDEC_POLICY,
    VDCTRL_REINIT,
    VDCTRL_GET_BFRAMES,
    // framedrop mode: 0=none, 1=standard, 2=hrseek
    VDCTRL_SET_FRAMEDROP,
    // int*: extra hw surfaces retained
    VDCTRL_SET_EXTRA_HW_FRAMES,
    VDCTRL_CHECK_FORCED_EOF,
    VDCTRL_GET_MEDIACODEC_PENDING, // unsigned int *, packets since last frame
    VDCTRL_GET_HDR10PLUS_STATE, // enum vd_hdr10plus_state *
    VDCTRL_FALLBACK_HDR10PLUS,
    VDCTRL_GET_CODEC_NAME, // const char **, initialized decoder implementation
};

int mp_decoder_wrapper_control(struct mp_decoder_wrapper *d,
                               enum dec_ctrl cmd, void *arg);

const char *mp_decoder_wrapper_get_codec_name(struct mp_decoder_wrapper *d);

// Keep an asynchronous decoder from consuming packets while the caller seeks
// and reinitializes it. Resume it before playback continues, unless the wrapper
// is destroyed as part of the reinitialization.
void mp_decoder_wrapper_suspend(struct mp_decoder_wrapper *d);
void mp_decoder_wrapper_resume(struct mp_decoder_wrapper *d);

// Force it to reevaluate output parameters (for overrides like aspect).
void mp_decoder_wrapper_reset_params(struct mp_decoder_wrapper *d);

void mp_decoder_wrapper_get_video_dec_params(struct mp_decoder_wrapper *d,
                                             struct mp_image_params *p);

// Select the metadata mode before initializing a video decoder.
void mp_decoder_wrapper_set_hdr10plus_authored_only(struct mp_decoder_wrapper *d);

bool mp_decoder_wrapper_reinit(struct mp_decoder_wrapper *d);

struct mp_decoder {
    // Bidirectional filter; takes MP_FRAME_PACKET for input.
    struct mp_filter *f;

    // Passthrough input packets consumed by the next nonempty audio output,
    // and startup packets discarded without output. Read/reset by the wrapper.
    int passthrough_consumed;
    int passthrough_discarded;

    // Can be set by decoder impl. on init for "special" functionality.
    int (*control)(struct mp_filter *f, enum dec_ctrl cmd, void *arg);
};

struct mp_decoder_fns {
    struct mp_decoder *(*create)(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder);
    void (*add_decoders)(struct mp_decoder_list *list);
};

extern const struct mp_decoder_fns vd_lavc;
extern const struct mp_decoder_fns ad_lavc;
extern const struct mp_decoder_fns ad_spdif;
extern const struct mp_decoder_fns ad_passthrough;
extern const struct mp_decoder_fns ad_dsd;

bool ad_lavc_is_software_decoder(const char *decoder);
enum mp_decoder_mode {
    MP_DECODER_MODE_AUTO,
    MP_DECODER_MODE_HARDWARE,
    MP_DECODER_MODE_SOFTWARE,
    MP_DECODER_MODE_FFMPEG,
};

struct mp_decoder *ad_lavc_create_mediacodec(struct mp_filter *parent,
                                            struct mp_codec_params *codec,
                                            const char *decoder,
                                            const char *name,
                                            const char *mode);
bool mp_decoder_supports_mediacodec_name(const char *decoder);
const char *mp_get_mediacodec_name(char **names, const char *codec);
const char *mp_get_mediacodec_mode(int mode);

// Convenience wrapper for lavc based decoders. Treat lavc_state as private;
// init to all-0 on init and resets.
struct lavc_state {
    bool eof_returned;
    bool packets_sent;
};
void lavc_process(struct mp_filter *f, struct lavc_state *state,
                  int (*send)(struct mp_filter *f, struct demux_packet *pkt),
                  int (*receive)(struct mp_filter *f, struct mp_frame *res));

// ad_spdif.c
struct mp_decoder_list *select_spdif_codec(const char *codec, const char *pref);

// ad_passthrough.c
struct mp_decoder_list *select_passthrough_codec(const char *codec,
                                                const char *pref);

// ad_dsd.c
struct mp_decoder_list *select_dsd_codec(const char *codec, const char *pref);
