#!/usr/bin/env python3
"""Test production rendered-subtitle offsets with a host C compiler."""

from pathlib import Path

from vo_android_frame import function, run_fixture


def generate(root, output):
    source = (root / "sub/img_convert.c").read_text(encoding="utf-8")
    output.write_text(function(source, "mp_sub_bitmaps_bb")
                      + function(source, "mp_sub_bitmaps_shift_y"), encoding="utf-8")


def main():
    run_fixture(Path(__file__), __doc__, generate,
                "subtitle_offset_functions.h", "mpv-subtitle-offset-")


if __name__ == "__main__":
    main()
