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

struct MPOpts;
struct mp_codec_params;
struct mp_decoder;
struct mp_filter;

struct mp_decoder *vd_lavc_create(struct mp_filter *parent,
                                  struct mp_codec_params *codec, const char *decoder,
                                  bool hdr10plus_authored_only);

bool vd_lavc_hwdec_selection_changed(const struct MPOpts *opts,
                                     const void *opt);
bool vd_lavc_mediacodec_software_requested(const struct MPOpts *opts);
bool vd_lavc_default_mediacodec_requested(const struct MPOpts *opts,
                                         const char *codec);

// Whether the ordered --hwdec list prefers a direct method from this API.
// This follows selection order without probing device availability.
bool vd_lavc_hwdec_api_preferred(const struct MPOpts *opts, const char *api,
                                 const char *codec);
