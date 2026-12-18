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

#include <math.h>
#include <string.h>

#include "common/common.h"
#include "dovi_packet_pair.h"
#include "packet.h"

#define MAX_BASE_BYTES (32 * 1024 * 1024)
#define MAX_RPU_BYTES (64 * 1024)
#define HEVC_REORDER_PICTURES 16
// MOV may read up to one second ahead in DTS to maintain file order.
#define DEMUX_INTERLEAVE_SECONDS 1.0
// Distinct container time scales can round the two PTS values differently.
#define PTS_TOLERANCE (1.0 / 2000)

static struct demux_packet *take_packet(struct demux_packet **packets,
                                         int *count, int index)
{
    struct demux_packet *packet = packets[index];
    (*count)--;
    memmove(packets + index, packets + index + 1,
            (*count - index) * sizeof(*packets));
    return packet;
}

void mp_dovi_packet_pair_push(struct mp_dovi_packet_pair *pair,
                              struct demux_packet *packet, bool enhancement)
{
    if (!enhancement) {
        mp_assert(pair->num_base < MP_ARRAY_SIZE(pair->base));
        pair->base[pair->num_base++] = packet;
        pair->base_bytes += packet->len;
        return;
    }

    if (packet->len > MAX_RPU_BYTES || packet->pts == MP_NOPTS_VALUE || !isfinite(packet->pts)) {
        free_demux_packet(packet);
        return;
    }
    if (pair->num_rpu == MP_ARRAY_SIZE(pair->rpu))
        free_demux_packet(take_packet(pair->rpu, &pair->num_rpu, 0));
    pair->rpu[pair->num_rpu++] = packet;
}

static double packet_decode_time(struct demux_packet *packet)
{
    return packet->dts != MP_NOPTS_VALUE && isfinite(packet->dts)
        ? packet->dts : packet->pts;
}

static bool can_wait_for_rpu(const struct mp_dovi_packet_pair *pair)
{
    if (pair->num_base >= MP_ARRAY_SIZE(pair->base) ||
        pair->base_bytes > MAX_BASE_BYTES)
        return false;

    // The EL may additionally present pictures out of BL decode order.
    int edge = pair->num_base - HEVC_REORDER_PICTURES - 1;
    if (edge <= 0)
        return true;
    double first = packet_decode_time(pair->base[0]);
    double latest = packet_decode_time(pair->base[edge]);
    return !isfinite(latest) || latest == MP_NOPTS_VALUE ||
           latest - first <= DEMUX_INTERLEAVE_SECONDS + PTS_TOLERANCE;
}

bool mp_dovi_packet_pair_pop(struct mp_dovi_packet_pair *pair, bool drain,
                             struct demux_packet **base,
                             struct demux_packet **rpu)
{
    *base = NULL;
    *rpu = NULL;
    if (!pair->num_base)
        return false;

    double pts = pair->base[0]->pts;
    if (pts != MP_NOPTS_VALUE && isfinite(pts)) {
        int match = -1;
        double distance = PTS_TOLERANCE;
        for (int i = 0; i < pair->num_rpu; i++) {
            double diff = fabs(pair->rpu[i]->pts - pts);
            if (diff <= PTS_TOLERANCE && (match < 0 || diff < distance)) {
                match = i;
                distance = diff;
            }
        }
        if (match >= 0) {
            *rpu = take_packet(pair->rpu, &pair->num_rpu, match);
            // Remove duplicate times so a later BL cannot consume a second
            // enhancement from the same presentation instant.
            for (int i = 0; i < pair->num_rpu;) {
                struct demux_packet *candidate = pair->rpu[i];
                if (fabs(candidate->pts - pts) <= PTS_TOLERANCE) {
                    free_demux_packet(take_packet(pair->rpu, &pair->num_rpu, i));
                } else {
                    i++;
                }
            }
        } else if (!drain && can_wait_for_rpu(pair)) {
            return false;
        }
    }

    *base = take_packet(pair->base, &pair->num_base, 0);
    pair->base_bytes -= (*base)->len;
    return true;
}

void mp_dovi_packet_pair_reset(struct mp_dovi_packet_pair *pair)
{
    for (int i = 0; i < pair->num_base; i++)
        free_demux_packet(pair->base[i]);
    for (int i = 0; i < pair->num_rpu; i++)
        free_demux_packet(pair->rpu[i]);
    *pair = (struct mp_dovi_packet_pair){0};
}
