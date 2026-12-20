#!/usr/bin/env python3
"""Build VO frame-retention contracts using the production core functions."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def function(source, name):
    signature = rf"(?m)^[A-Za-z_][\w *]*\b{re.escape(name)}\([^;{{}}]*?\)\s*\{{"
    match = re.search(signature, source)
    if not match:
        raise ValueError(f"Missing production function: {name}")
    start = match.start()
    body = match.end() - 1
    end = body + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def generate(root, output):
    vo = (root / "video/out/vo.c").read_text(encoding="utf-8")
    public = (root / "video/out/vo.h").read_text(encoding="utf-8")
    begin = public.index("enum vo_refresh_kind {")
    types = public[begin:public.index("\n};", begin) + 3]
    begin = public.rfind("enum {", 0, public.index("VO_EVENT_EXPOSE"))
    types += "\n" + public[begin:public.index("\n};", begin) + 3]
    types += "\n" + re.search(r"^#define VO_MAX_SWAPCHAIN_DEPTH .*", public, re.M)[0]
    for name in ("present_record", "timed_lateness"):
        begin = vo.index("struct " + name + " {")
        types += "\n" + vo[begin:vo.index("\n};", begin) + 3]
    begin = public.index("struct vo_vsync_info {")
    types += "\n" + public[begin:public.index("\n};", begin) + 3]
    output.with_name("vo_android_frame_types.h").write_text(types, encoding="utf-8")
    source = ""
    for name in ("restart_lateness", "set_presentation_delay",
                 "predict_display_time", "late_frame_catches_up",
                 "check_timed_frame_late", "record_present", "update_vsync_grid",
                 "read_opts", "forget_frames", "run_reconfig", "vo_queue_frame",
                 "vo_seek_reset", "inherit_video_frame", "vo_has_video_frame",
                 "vo_get_video_frame_wid", "advance_vsyncs", "schedule_vsync_slot",
                 "render_frame", "do_redraw"):
        source += function(vo, name)
    playloop = (root / "player/playloop.c").read_text(encoding="utf-8")
    source += function(playloop, "handle_force_window")
    output.write_text(source, encoding="utf-8")


def run_fixture(script, description, generate, header, prefix):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--cc", nargs="+", default=["cc"])
    parser.add_argument("--cflag", action="append", default=[])
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--output", type=Path)
    output.add_argument("--generate", type=Path)
    args = parser.parse_args()
    root = script.resolve().parents[1]
    if args.generate:
        generate(root, args.generate)
        return
    with tempfile.TemporaryDirectory(prefix=prefix) as directory:
        work = Path(directory)
        generate(root, work / header)
        output = args.output.resolve() if args.output else work / (
            "test.exe" if os.name == "nt" else "test")
        fixture = script.with_suffix(".c").resolve()
        compiler = Path(args.cc[0]).stem.lower()
        if compiler in ("cl", "clang-cl"):
            flags = ["/nologo", "/std:c11", "/W4", "/WX", f"/I{work}",
                     str(fixture), f"/Fe:{output}", f"/Fo:{work / 'test.obj'}"]
        else:
            flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(work),
                     str(fixture), "-o", str(output), "-lm"]
        subprocess.run(args.cc + flags + args.cflag, cwd=work, check=True)
        if not args.output:
            subprocess.run([str(output)], cwd=work, check=True)


def main():
    run_fixture(Path(__file__), __doc__, generate,
                "vo_android_frame_functions.h", "mpv-vo-android-frame-")


if __name__ == "__main__":
    main()
