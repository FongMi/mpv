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

#include "demux.h"

struct demuxer;
struct sh_stream;
struct demux_packet;

// Dolby Vision Profile 7 enhancement-layer splitter for HEVC streams that
// carry the EL bitstream interleaved as HEVC_NAL_UNSPEC63.
//
// Preserve mode creates a virtual EL sh_stream and binds it to the BL via
// sh_stream_group. Conversion modes filter the input without exposing an EL.
struct mp_dovi_split;

enum demux_dovi_profile7_mode mp_dovi_profile7_mode_for_stream(
    struct demuxer *demuxer, struct sh_stream *bl,
    bool interleaved_base_and_rpu, bool *hdr10_hardware_supported);

// Create a splitter on `bl`. Preserve mode adds the virtual EL sh_stream to
// `demuxer`; fallback modes keep a single base-layer packet stream.
//
// Returns NULL if the BSF is unavailable or initialization fails. The
// returned context is talloc-attached to `demuxer`.
struct mp_dovi_split *mp_dovi_split_create(struct demuxer *demuxer,
                                           struct sh_stream *bl,
                                           bool allow_hdr10plus);

void mp_dovi_split_reset(struct mp_dovi_split *s);

// Return the virtual EL sh_stream created by mp_dovi_split_create. The
// returned pointer remains valid for the lifetime of the splitter.
struct sh_stream *mp_dovi_split_el_stream(struct mp_dovi_split *s);

// Replace `*bl_dp` with a filtered base-layer packet. This is a no-op in
// preserve mode. Returns false on filtering errors; the caller retains
// ownership of the original packet in that case. A
// successful filter may set `*bl_dp` to NULL when an access unit contains no
// selected NAL units.
bool mp_dovi_split_filter_base(struct mp_dovi_split *s,
                               struct demux_packet **bl_dp);

// Apply the BSF to `bl_dp` and produce a companion EL demux_packet, if any.
// Caller owns the returned packet. Returns NULL if the access unit contained
// no EL NALs or on any non-fatal BSF error.
//
// The packet keeps the BL timestamps for pairing, and its keyframe flag
// describes the extracted enhancement layer.
struct demux_packet *mp_dovi_split_dispatch(struct mp_dovi_split *s,
                                            struct demux_packet *bl_dp);

// Optional conversion for a container-verified pair of independent BL/EL tracks.
struct mp_dovi_split *mp_dovi_split_create_layered_hdr10plus(
    struct demuxer *demuxer, struct sh_stream *bl, struct sh_stream *el,
    enum demux_dovi_profile7_mode mode);
struct sh_stream *mp_dovi_split_layered_base(struct mp_dovi_split *s);

// Takes ownership of a packet from either track. Drain converted packets
// before reading again. Only BL packets leave this queue.
void mp_dovi_split_queue_layer(struct mp_dovi_split *s, struct demux_packet *dp);
struct demux_packet *mp_dovi_split_read_layered_base(struct mp_dovi_split *s,
                                                    bool drain);
