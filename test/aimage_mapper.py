#!/usr/bin/env python3
"""Extract the AImageReader mapper, including submission and pending ownership."""
import argparse
from pathlib import Path
import re


def generate(source, output, acquire=False):
    text = source.read_text(encoding="utf-8")
    names = ("delete_image", "acquire_image") if acquire else ("mapper_map",)
    functions = []
    for name in names:
        match = re.search(r"^static (?:void|int|media_status_t) " + name +
                          r"\(.*?^}\n", text, re.M | re.S)
        if not match:
            raise ValueError("Missing production function: " + name)
        functions.append(match[0])
    output.write_text("\n".join(functions), encoding="utf-8")


def generate_vulkan(source, output):
    from vo_gpu_next import extract_function, extract_structure

    text = source.read_text(encoding="utf-8")
    hwdec = (source.parents[1] / "gpu/hwdec.h").read_text(encoding="utf-8")
    types = [re.search(r"^#define FRAME_COUNT .*", text, re.M)[0],
             extract_structure(hwdec, "ra_hwdec_surface"),
             extract_structure(text, "vk_frame")]
    output.with_name("aimage_vulkan_types.h").write_text("\n".join(types), encoding="utf-8")
    functions = [extract_function(text, name) for name in
                 ("supports_direct_sampling", "matches_yuv_repr",
                  "remove_ready_acquire", "mark_acquire_cache_ready",
                  "cache_acquire_semaphore", "input_ready",
                  "purge_removed_inputs", "select_input_slot", "export_release_fence",
                  "finish_frame", "retire_imports",
                  "aimagereader_vk_direct_destroy", "release_surface",
                  "expose_input", "aimagereader_vk_direct_reuse", "next_frame")]
    output.write_text("\n\n".join(functions), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path)
    parser.add_argument("--generate", type=Path, required=True)
    parser.add_argument("--acquire", action="store_true")
    parser.add_argument("--vulkan", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1] / "video/out/hwdec"
    if args.vulkan:
        generate_vulkan(args.source or root / "hwdec_aimagereader_vk_direct.c", args.generate)
    else:
        generate(args.source or root / "hwdec_aimagereader.c", args.generate, args.acquire)


if __name__ == "__main__":
    main()
