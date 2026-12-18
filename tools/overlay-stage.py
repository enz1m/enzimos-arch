#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage a fresh export and integration tree with explicitly retained runtime files."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


def files(root):
    return {p.relative_to(root) for p in root.rglob('*') if p.is_symlink() or not p.is_dir()}


def assemble(base, export, integration, out, carried):
    manifest = json.loads((export/'usr/share/enzimos-desktop/manifest.json').read_text())
    if manifest['schema'] != 1 or manifest['source_tree_dirty']:
        raise ValueError('unclean desktop export')
    layout = manifest['layout']
    bins, comp = layout['bin'], layout['compositor']
    new = files(export)
    config = {p for p in files(integration) if '__pycache__' not in p.parts}
    if not config or new & config:
        raise ValueError(f'empty integration or duplicate desktop paths: {new & config}')
    out.mkdir()
    subprocess.run(['cp', '-a', '--reflink=auto', str(export) + '/.', out], check=True)
    links = {}
    for rel in sorted((carried - new) | config):
        if rel.is_absolute() or '..' in rel.parts:
            raise ValueError(f'invalid desktop path: {rel}')
        source = (integration if rel in config else base)/rel
        target = out/rel
        if target.parent.resolve() != target.absolute().parent:
            raise ValueError(f'symlinked desktop parent: {rel}')
        target.parent.mkdir(parents=True, exist_ok=True)
        if source.is_symlink():
            target.symlink_to(os.readlink(source))
        elif source.is_file():
            info = source.stat()
            first = links.setdefault((info.st_dev, info.st_ino), target)
            if first != target:
                os.link(first, target)
            else:
                shutil.copy2(source, target)
                if rel in config:
                    target.chmod(0o755 if info.st_mode & 0o111 else 0o644)
        else:
            raise ValueError(f'missing desktop member: {rel}')
    programs = [(p.name, bins + '/' + p.name) for p in sorted((export/bins.lstrip('/')).iterdir())
                if p.is_file() and p.name != 'SOURCE_REVISION']
    programs.extend([('enzimos-hyprland', comp + '/hyprland-current-build/enzimos-hyprland'),
                     ('enzimos-hyprctl', comp + '/hyprland-current-build/hyprctl/enzimos-hyprctl')])
    for name, program in programs:
        if not (out/program.lstrip('/')).is_file():
            raise ValueError(f'missing launcher target {program}')
        path = out/'usr/bin'/name
        with path.open('x') as stream:
            stream.write('#!/bin/sh\nLD_LIBRARY_PATH=' + comp +
                         '/prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH} exec ' + program + ' "$@"\n')
        path.chmod(0o755)
    with (out/'usr/share/enzimos-desktop/SOURCE-REVISION').open('x') as receipt:
        receipt.write(manifest['source_revision'] + '\n')
    # The recovery refresh replaces this directory with a copy of the stripped compositor.
    (out/'usr/lib/enzimos-recovery-compositor').mkdir()
    (out/'usr/share/enzimos').mkdir(exist_ok=True)


if __name__ == '__main__':
    inventory = Path(__file__).with_name('desktop-carried.txt').read_text().splitlines()
    assemble(*map(Path, sys.argv[1:]), set(map(Path, inventory)))
