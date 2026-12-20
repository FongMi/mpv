#!/usr/bin/env python3
"""Extract Dolby Vision bitstream-filter initialization and mode selection."""

import argparse
from pathlib import Path
import re

from vo_android_frame import function


def generate(root, output):
    source = (root / "demux/dovi_split.c").read_text(encoding="utf-8")
    header = (root / "demux/demux.h").read_text(encoding="utf-8")
    code = ""
    for declaration in ("enum demux_dovi_profile7_mode", "enum demux_dovi_fel_policy"):
        code += re.search(declaration + r" \{.*?\n\};", header, re.S)[0] + "\n"
    options = (root / "options/options.h").read_text(encoding="utf-8")
    code += re.search(r"enum android_dovi_fel \{.*?\n\};", options, re.S)[0] + "\n"
    streams = (root / "demux/stheader.h").read_text(encoding="utf-8")
    code += function(streams, "sh_stream_decoder_dependent_sibling")
    for declaration in ("enum dovi_filter_mode", "enum dovi_packet_result",
                        "struct mp_dovi_split"):
        code += re.search(declaration + r" \{.*?\n\};", source, re.S)[0] + "\n"
    for name in ("init_bsf", "init_profile7_bsf", "allow_dual_mediacodec_fel",
                 "mediacodec_has_dovi_fel",
                 "mp_dovi_profile7_mode_for_stream", "supports_hdr10plus_conversion",
                 "can_convert_to_hdr10plus", "filter_packet", "mp_dovi_split_filter_base",
                 "mp_dovi_split_dispatch"):
        code += function(source, name)
    mkv = (root / "demux/demux_mkv.c").read_text(encoding="utf-8")
    code += function(mkv, "normalize_dovi_el_config")
    lavf = (root / "demux/demux_lavf.c").read_text(encoding="utf-8")
    code += function(lavf, "handle_layered_video_group")
    pair = (root / "demux/dovi_packet_pair.c").read_text(encoding="utf-8")
    code += "\n" + pair[pair.index("#define MAX_BASE_BYTES"):]
    code += function(source, "mp_dovi_split_read_layered_base")
    output.write_text(code, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generate", required=True, type=Path)
    args = parser.parse_args()
    generate(Path(__file__).resolve().parents[1], args.generate)
