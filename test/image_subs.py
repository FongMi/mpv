#!/usr/bin/env python3
"""Test image subtitle palette styling and cached-event refresh contracts."""

from pathlib import Path

from vo_android_frame import function, run_fixture


def generate(root, output):
    decoder = (root / "sub/sd_lavc.c").read_text(encoding="utf-8")
    source = ""
    for name in ("convert_pal", "rerender_queued_subs", "control"):
        source += function(decoder, name)
    output.write_text(source, encoding="utf-8")


def main():
    run_fixture(Path(__file__), __doc__, generate,
                "image_subs_functions.h", "mpv-image-subs-")


if __name__ == "__main__":
    main()
