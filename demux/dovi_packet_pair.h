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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct demux_packet;

// Bound memory even for missing timestamps or heavily skewed tracks.
#define MP_DOVI_PAIR_CAPACITY 257

struct mp_dovi_packet_pair {
    struct demux_packet *base[MP_DOVI_PAIR_CAPACITY];
    struct demux_packet *rpu[MP_DOVI_PAIR_CAPACITY];
    int num_base;
    int num_rpu;
    uint64_t base_bytes;
};

// Takes ownership of the packet. Drain after each push. Enhancement packets
// contain only the extracted RPU NAL and retain their original PTS.
void mp_dovi_packet_pair_push(struct mp_dovi_packet_pair *pair,
                              struct demux_packet *packet, bool enhancement);

// Returns the next BL in decode order and its matching RPU, if available.
// When draining or outside the pairing window, BL can leave alone.
bool mp_dovi_packet_pair_pop(struct mp_dovi_packet_pair *pair, bool drain,
                             struct demux_packet **base,
                             struct demux_packet **rpu);

void mp_dovi_packet_pair_reset(struct mp_dovi_packet_pair *pair);
