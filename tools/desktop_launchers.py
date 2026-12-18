# SPDX-License-Identifier: MIT
"""Validate the installed desktop and recovery launcher targets."""
from pathlib import Path
import re


def verify_launchers(root):
    root = Path(root).resolve(strict=True)
    wrappers = list((root / "usr/bin").iterdir())
    recovery = root / "usr/lib/enzimos-recovery-compositor"
    if recovery.is_dir():
        wrappers.extend([recovery / "Hyprland", recovery / "hyprctl"])
    for wrapper in wrappers:
        if wrapper.is_symlink() or not wrapper.is_file():
            continue
        with wrapper.open("rb") as stream:
            header = stream.read(4096)
        if not header.startswith(b"#!/bin/sh\nLD_LIBRARY_PATH="):
            continue
        match = re.search(rb' exec (/usr/lib/[^ ]+) "\$@"\n', header)
        if not match:
            raise ValueError(f"Malformed launcher: {wrapper}")
        target = root / match[1].decode().lstrip("/")
        if (not target.is_file() or not target.resolve().is_relative_to(root)
                or target.samefile(wrapper) or not target.stat().st_mode & 0o111):
            raise ValueError(f"Invalid launcher target: {wrapper} -> {target}")
        with target.open("rb") as stream:
            if stream.read(4) != b"\x7fELF":
                raise ValueError(f"Expected ELF: {wrapper} -> {target}")
