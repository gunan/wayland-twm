#!/usr/bin/env python3
"""Prove named twm colors resolve without an X server."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run_compositor import Control
from run_overlay_stacking import read_ppm_pixel


SLATEGREY = (112, 128, 144)


def wait_menu(control: Control, present: bool) -> dict[str, object]:
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        state = control.state()
        if (state["menu"] is not None) == present:
            return state
    raise RuntimeError(
        f"timed out waiting for menu present={present}: {control.state()!r}")


def assert_color(control: Control, path: Path, point: tuple[int, int],
                 expected: tuple[int, int, int], description: str) -> None:
    deadline = time.monotonic() + 10
    actual = (-1, -1, -1)
    while time.monotonic() < deadline:
        control.command("WAIT 2")
        control.command(f"CAPTURE {path}")
        actual = read_ppm_pixel(path, *point)
        if actual == expected:
            return
    raise RuntimeError(
        f"{description} at {point} is {actual}, expected {expected}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--compositor", required=True)
    arguments = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="wtwm-color-names-") as temporary:
        directory = Path(temporary)
        runtime = directory / "runtime"
        runtime.mkdir(mode=0o700)
        config = directory / "names.twmrc"
        config.write_text(
            'Color\n'
            '{\n'
            ' MenuBorderColor "slategrey"\n'
            ' MenuBackground "black"\n'
            ' MenuTitleBackground "black"\n'
            '}\n'
            'Button3 = : root : f.menu "names"\n'
            'Menu "names" { "Row" f.nop }\n',
            encoding="utf-8",
        )
        control_path = directory / "control.sock"
        environment = os.environ.copy()
        environment.update({
            "LC_ALL": "C.UTF-8",
            "XDG_RUNTIME_DIR": str(runtime),
            "WLR_RENDERER": "pixman",
            "WLR_XWAYLAND": str(directory / "missing-Xwayland"),
        })
        compositor = subprocess.Popen(
            [
                arguments.compositor, "-f", str(config),
                "--test-control", str(control_path),
                "--test-backend", "headless",
            ],
            env=environment, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            control = Control(control_path, compositor)
            control.command("SET ANIMATION_MS 0")
            control.command("OUTPUT 320 200")
            control.command("POINTER 100 80")
            control.command("BUTTON 273 press")
            menu = wait_menu(control, True)["menu"]
            assert_color(
                control, directory / "menu.ppm",
                (int(menu["x"]) + 1, int(menu["y"]) + int(menu["height"]) // 2),
                SLATEGREY, "menu border")
            control.command("BUTTON 273 release")
            wait_menu(control, False)
        finally:
            compositor.terminate()
            compositor.wait(timeout=10)
            stderr = compositor.stderr.read() if compositor.stderr else ""
        if "unable to resolve X11 color" in stderr:
            raise RuntimeError(f"compositor reported unresolved colors: {stderr}")

    print("named color resolution without Xwayland: pass")


if __name__ == "__main__":
    main()
