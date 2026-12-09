#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate ELF dependencies for a staging tree or check final pacman archives."""

import argparse
import posixpath
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from functools import cache
from pathlib import Path, PurePosixPath

DYNAMIC = re.compile(r"\((NEEDED|SONAME|RPATH|RUNPATH)\).*\[(.*)\]")
VERSIONED = re.compile(r"(.+\.so)\.([0-9]+(?:\.[0-9]+)*)")
# Libraries whose every exported symbol carries the upstream release as its version node,
# mapped to the provide that names that release, so any pkgrel of the release links.
RELEASE_SYMBOLS = {"libonnxruntime.so.1": "onnxruntime"}
# Arch builds glibc from its stable branch as 2.44+r95+g<commit>: snapshots of one release.
BRANCH_SNAPSHOT = re.compile(r"\+r[0-9]+\+g[0-9a-f]+$")


def upstream(version):
    """The upstream release an Arch version builds, without pkgrel or a branch snapshot.
    Rebuilds and snapshots of one release keep its library ABI, so the floor accepts all of them."""
    return BRANCH_SNAPSHOT.sub("", version.rsplit("-", 1)[0])


def elf(path, name):
    output = subprocess.check_output(["readelf", "-h", "-d", "--", str(path)], text=True)
    bits = re.search(r"Class:\s+ELF(32|64)\b", output)[1]
    tags = {}
    for key, value in DYNAMIC.findall(output):
        tags.setdefault(key, []).append(value)
    return name, bits, tags


def mapped(files, links):
    objects = []
    paths = {"/" + name: target for name, target in links}
    for source, destination, _ in files:
        name = "/" + destination
        paths[name] = None
        with Path(source).open("rb") as stream:
            if stream.read(4) == b"\x7fELF":
                objects.append(elf(source, name))
    return objects, paths


def staged(root):
    objects, paths = [], {}
    for path in sorted(root.rglob("*")):
        name = "/" + path.relative_to(root).as_posix()
        if path.is_symlink():
            paths[name] = path.readlink().as_posix()
        elif path.is_file():
            paths[name] = None
            with path.open("rb") as stream:
                if stream.read(4) == b"\x7fELF":
                    objects.append(elf(path, name))
    return objects, paths


def packaged(path):
    info, objects, paths = {}, [], {}
    with tempfile.TemporaryDirectory(prefix="package-elf-") as tmp:
        scratch = Path(tmp) / "object"
        with subprocess.Popen(["zstd", "-dc", "--", str(path.resolve(strict=True))], stdout=subprocess.PIPE) as decoder:
            with tarfile.open(fileobj=decoder.stdout, mode="r|") as archive:
                for member in archive:
                    name = "/" + str(PurePosixPath(member.name)).lstrip("/")
                    if member.issym():
                        paths[name] = member.linkname
                    elif member.islnk():
                        paths[name] = "/" + str(PurePosixPath(member.linkname)).lstrip("/")
                    elif member.isfile():
                        paths[name] = None
                        with archive.extractfile(member) as stream:
                            if name == "/.PKGINFO":
                                for line in stream.read().decode().splitlines():
                                    key, sep, value = line.partition(" = ")
                                    if sep:
                                        info.setdefault(key, []).append(value)
                            elif stream.read(4) == b"\x7fELF":
                                with scratch.open("wb") as output:
                                    output.write(b"\x7fELF")
                                    shutil.copyfileobj(stream, output)
                                objects.append(elf(scratch, name))
            while decoder.stdout.read(1024 * 1024):
                pass
            if decoder.wait():
                raise ValueError(f"{path}: cannot decompress package")
    return info, objects, paths


def private(candidate, bits, paths, objects):
    seen = set()
    while candidate in paths and candidate not in seen:
        seen.add(candidate)
        link = paths[candidate]
        if link is None:
            return objects.get(candidate) == bits
        candidate = posixpath.normpath(posixpath.join(posixpath.dirname(candidate), link))
    return False


def external(objects, paths):
    classes = {name: bits for name, bits, _ in objects}
    for binary, bits, tags in objects:
        origin = posixpath.dirname(binary)
        libdir = "/usr/lib" if bits == "64" else "/usr/lib32"
        runpath = tags.get("RUNPATH", tags.get("RPATH", []))
        search = [
            directory.replace("${ORIGIN}", origin).replace("$ORIGIN", origin)
            for value in runpath for directory in value.split(":")
        ] + [libdir]
        for name in tags.get("NEEDED", []):
            if "/" in name:
                candidates = [name] if name.startswith("/") else []
            else:
                candidates = [posixpath.normpath(posixpath.join(directory, name))
                              for directory in search if directory.startswith("/")]
            if not any(private(candidate, bits, paths, classes) for candidate in candidates):
                yield binary, name, bits


@cache
def offers(databases):
    values, seen = set(), set()
    for path in databases:
        with tarfile.open(path, mode="r:*") as db:
            for member in db:
                if member.isfile() and member.name.endswith("/desc"):
                    body = db.extractfile(member).read().decode()
                    fields = {field.splitlines()[0]: field.splitlines()[1:]
                              for field in body.split("\n\n") if field.strip()}
                    package = fields["%NAME%"][0]
                    if package in seen:
                        continue
                    seen.add(package)
                    values.add(f'{package}={fields["%VERSION%"][0]}')
                    values.update(fields.get("%PROVIDES%", ()))
    return values


@cache
def versions(databases):
    found = {}
    for value in offers(databases):
        package, sep, version = value.partition("=")
        if sep and "<" not in package and ">" not in package and not package.endswith(".so"):
            found.setdefault(package, []).append(version)
    return found


def vercmp(left, right):
    return int(subprocess.check_output(["vercmp", left, right], text=True))


@cache
def owner(name, bits):
    libdir = Path("/usr/lib" if bits == "64" else "/usr/lib32")
    library = libdir / name
    if "/" in name or not library.is_file():
        return None
    command = subprocess.run(["pacman", "-Qoq", "--", str(library)], text=True, capture_output=True)
    if command.returncode:
        return None
    package = command.stdout.strip()
    package, version = subprocess.check_output(["pacman", "-Q", package], text=True).split()
    return f"{package}={version}"


@cache
def installed(dep):
    return subprocess.run(["pacman", "-T", dep], stdout=subprocess.DEVNULL).returncode == 0


def dependencies_for(name, bits, databases):
    match = VERSIONED.fullmatch(name)
    if match:
        legacy = f"{match[1]}={match[2]}-{bits}"
        modern = f"{'lib' if bits == '64' else 'lib32'}:{name}"
        advertised = (lambda value: value in offers(databases)) if databases else installed
        matches = tuple(value for value in (legacy, modern) if advertised(value))
        if matches:
            return matches
    fallback = owner(name, bits)
    if fallback is None:
        return ()
    package, version = fallback.split("=", 1)
    # The owner exports no SONAME provide, so its upstream release is a floor: an exact pin
    # would block every later upgrade of the owner, and a pkgrel or snapshot floor would
    # refuse a mirror or derivative that still carries an earlier build of the same release.
    minimum = upstream(version)
    floor = f"{package}>={minimum}"
    if databases and not any(vercmp(offered, minimum) >= 0
                             for offered in versions(databases).get(package, ())):
        return ()
    # Archives built with the earlier exact pin still cover the edge while that owner is offered.
    exact = (fallback,) if (fallback in offers(databases) if databases else installed(fallback)) else ()
    provide = RELEASE_SYMBOLS.get(name)
    if provide:
        release = f"{provide}={version.rsplit('-', 1)[0]}"
        if (release in offers(databases)) if databases else installed(release):
            return (release, floor, *exact)
    return (floor, *exact)


def requirements(objects, paths, databases=()):
    databases = tuple(databases)
    dependencies, missing = set(), set()
    for binary, name, bits in external(objects, paths):
        wanted = dependencies_for(name, bits, databases)
        if not wanted:
            missing.add(f"{binary}: {name}")
        else:
            dependencies.add(wanted[0])
    if missing:
        raise ValueError("No package provider for ELF dependencies:\n" + "\n".join(sorted(missing)))
    return dependencies


def floor_covers(declared, allowed, databases):
    """A declared owner floor from an earlier build still covers the edge while the target meets it."""
    package, sep, version = declared.partition(">=")
    if not sep or f"{package}>=" not in {value.partition(">=")[0] + ">=" for value in allowed if ">=" in value}:
        return False
    if databases:
        return any(vercmp(offered, version) >= 0 for offered in versions(databases).get(package, ()))
    return installed(declared)


def check_package(path, databases=(), audit=False):
    databases = tuple(databases)
    info, objects, paths = packaged(path)
    declared = set(info.get("depend", []))
    package = info["pkgname"][0]
    passed = True
    for binary, name, bits in sorted(set(external(objects, paths))):
        allowed = dependencies_for(name, bits, databases)
        matched = next((value for value in allowed if value in declared), None)
        if matched is None:
            matched = next((value for value in declared if floor_covers(value, allowed, databases)), None)
        expected = matched or (allowed[0] if allowed else None)
        covered = matched is not None
        if audit:
            print(path.name, package, binary, name, bits, expected or "unknown",
                  "ok" if covered else "gap", sep="\t")
        elif not covered:
            print(f"{path.name}: {binary} needs {name} (expected {expected or 'a provider'})",
                  file=sys.stderr)
        passed &= covered
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target-db", type=Path, action="append", default=[])
    action = parser.add_subparsers(dest="mode", required=True)
    generate = action.add_parser("generate")
    generate.add_argument("root", type=Path)
    check = action.add_parser("check")
    check.add_argument("--audit", action="store_true", help="print all external ELF edges as TSV")
    check.add_argument("packages", type=Path, nargs="+")
    args = parser.parse_args()
    databases = tuple(args.target_db)
    if args.mode == "generate":
        dependencies = requirements(*staged(args.root), databases)
        for needed in sorted(dependencies):
            print(needed)
        return 0
    results = [check_package(path, databases, args.audit) for path in args.packages]
    return int(not all(results))


if __name__ == "__main__":
    sys.exit(main())
