#!/usr/bin/env python3
"""Extract the production functions for the Profile 7 FEL host fixture."""

import argparse
from pathlib import Path

from vo_android_frame import function


def generate(root, output):
    sources = (
        ("video/hwdec.c", "hwdec_devices_get_n"),
        ("video/out/gpu/hwdec.c", "ra_hwdec_get"),
        ("video/out/gpu/hwdec.c", "ra_hwdec_get_for_image"),
        ("filters/f_enhancement_pair.c", "valid_fel_pair"),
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generate", required=True, type=Path)
    args = parser.parse_args()
    generate(Path(__file__).resolve().parents[1], args.generate)
