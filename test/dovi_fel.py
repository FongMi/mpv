#!/usr/bin/env python3
"""Extract the production functions for the Profile 7 FEL host fixture."""

import argparse
from pathlib import Path
import re

from vo_android_frame import function


def generate(root, output):
    vo = (root / "video/out/vo.h").read_text(encoding="utf-8")
    output.with_name("dovi_fel_types.h").write_text(
        re.search(r"enum vo_dovi_output \{.*?\n\};", vo, re.S)[0], encoding="utf-8")
    sources = (
        ("video/hwdec.c", "hwdec_devices_get_n"),
        ("video/out/gpu/hwdec.c", "ra_hwdec_get"),
        ("video/out/gpu/hwdec.c", "ra_hwdec_get_for_image"),
        ("filters/f_enhancement_pair.c", "valid_fel_surfaces"),
        ("filters/f_decoder_wrapper.c", "process_output_frame"),
        ("video/out/vo_gpu_next.c", "publish_dovi_fel_info"),
        ("video/out/hwdec/hwdec_aimagereader.c", "render_fel_output"),
        ("video/out/hwdec/hwdec_aimagereader_vk.c", "aimagereader_vk_fel_format"),
    )
    code = [
        function((root / path).read_text(encoding="utf-8"), name)
        for path, name in sources
    ]
    output.write_text("".join(code), encoding="utf-8")


def generate_pairing(root, output):
    source = (root / "filters/f_enhancement_pair.c").read_text(encoding="utf-8")
    header = (root / "filters/f_enhancement_pair.h").read_text(encoding="utf-8")
    code = re.search(r"^#define MP_ENHANCEMENT_PAIR_QUEUE_MAX .+", header, re.M)[0] + "\n"
    code += re.search(r"^#define QUEUE_MAX .+", source, re.M)[0] + "\n"
    for name in ("PTS_MATCH_TOLERANCE", "FEL_BL_QUEUE_MAX"):
        code += re.search(r"^#define " + name + r" .+", source, re.M)[0] + "\n"
    code += re.search(r"(?ms)^struct priv \{.*?^\};", source)[0] + "\n"
    for name in ("pts_cmp", "drain_pin", "pop_head", "take_frame",
                 "is_hdr10_base_layer", "pair_process", "pair_reset",
                 "mp_enhancement_pair_waiting",
                 "mp_enhancement_pair_begin_seek", "mp_enhancement_pair_recover_gap",
                 "mp_enhancement_pair_failure"):
        code += function(source, name)
    video = (root / "player/video.c").read_text(encoding="utf-8")
    code += function(video, "dovi_fel_wait_expired")
    output.write_text(code, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    output = parser.add_mutually_exclusive_group(required=True)
    output.add_argument("--generate", type=Path)
    output.add_argument("--generate-pairing", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    if args.generate_pairing:
        generate_pairing(root, args.generate_pairing)
    else:
        generate(root, args.generate)
