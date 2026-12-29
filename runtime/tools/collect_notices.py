"""Refresh bundled notices from the pinned Zig distribution and vendored virglrenderer."""
import argparse
from collections import defaultdict
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
VIRGL = ROOT / "runtime/third_party/virglrenderer/src"


def virgl_notices():
    groups = defaultdict(list)
    for path in sorted(VIRGL.rglob("*")):
        if not path.is_file():
            continue
        source = path.read_text(encoding="utf-8-sig")
        name = path.relative_to(VIRGL).as_posix()
        if name in ("gallium/auxiliary/util/u_dual_blend.h", "gallium/auxiliary/util/u_format.yaml") \
                and "Copyright" not in source:
            continue  # No file-specific header. The package COPYING is distributed separately.
        if name == "vrend/iov.c":
            text = source[source.index("// Copyright"):source.index("#include")]
        elif path.suffix == ".csv":
            text = source.split("\n\n", 1)[0]
        else:
            headers = re.findall(r"/\*(.*?)\*/", source, re.S)
            text = "\n".join(h for h in headers if re.search(r"copyright|SPDX-License-Identifier", h, re.I))
        text = "\n".join(line.lstrip(" \t*/#").rstrip() for line in text.splitlines()).strip()
        if "copyright" not in text.lower():
            raise ValueError(f"review the license header in {name}")
        groups[text].append(name)
    yield "virglrenderer 1.3.0 — notices by upstream path under src/"
    for text, paths in groups.items():
        yield "\n".join(paths) + "\n\n" + text


def zig_notices():
    zig = os.environ.get("ZIG", "zig")
    if subprocess.check_output([zig, "version"], text=True).strip() != "0.15.2":
        raise ValueError("review runtime licensing before updating Zig 0.15.2")
    env = subprocess.check_output([zig, "env"], text=True)
    lib = Path(re.search(r'^\s*\.lib_dir = "(.+)",$', env, re.M)[1])
    yield "Zig 0.15.2 — runtime notices across VMIA targets"
    for name in ("../LICENSE", "libc/musl/COPYRIGHT", "libc/mingw/COPYING", "libc/wasi/LICENSE",
                 "libc/wasi/LICENSE-APACHE-LLVM", "libc/wasi/LICENSE-APACHE", "libc/wasi/LICENSE-MIT",
                 "libc/wasi/libc-bottom-half/cloudlibc/LICENSE", "libunwind/LICENSE.TXT"):
        path = lib / name
        label = "Zig LICENSE" if name == "../LICENSE" else name
        yield label + "\n\n" + "\n".join(line.rstrip() for line in path.read_text().strip().splitlines())
    if (lib / "libc/musl/COPYRIGHT").read_bytes() != (lib / "libc/wasi/libc-top-half/musl/COPYRIGHT").read_bytes():
        raise ValueError("review the separate WASI musl notices")
    for name in ("libc/musl/src/regex/regcomp.c", "libc/musl/src/stdlib/qsort.c",
                 "libc/musl/src/string/aarch64/memset.S", "libc/musl/src/math/__rem_pio2.c",
                 "libc/mingw/gdtoa/gdtoa.c"):
        comments = re.findall(r"/\*(.*?)\*/", (lib / name).read_text(), re.S)
        license_text = next(c for c in comments if "copyright" in c.lower())
        yield name + "\n\n" + "\n".join(line.lstrip(" *").rstrip()
                                         for line in license_text.splitlines()).strip()
    yield "libc/wasi/emmalloc/emmalloc.c\nCopyright 2018 The Emscripten Authors. All rights reserved.\n" \
          "Distributed under the MIT license reproduced above."


def web_notices(sdk=None):
    """Plain text for static sites and the self-contained HTML export."""
    manifest = (ROOT / "runtime/tools/release_notices.txt").read_text().splitlines()
    sections = []
    for name in ("LICENSE", "THIRD_PARTY_NOTICES.md", *manifest):
        text = (ROOT / name).read_text()
        sections.append(f"=== {name} ===\n\n{text}\n")
        # Keep the checkout's notices for the shell and for older SDKs that
        # omitted file-level attributions. Preserve SDK-specific terms too.
        if sdk and (sdk / name).is_file():
            packaged = (sdk / name).read_text()
            if packaged != text:
                sections.append(f"=== SDK: {name} ===\n\n{packaged}\n")
    return "\n".join(sections)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--check", action="store_true")
    args = cli.parse_args()
    for name, notices in (("virglrenderer.txt", virgl_notices()), ("zig.txt", zig_notices())):
        path = ROOT / "LICENSES" / name
        content = ("\n\n" + "-" * 72 + "\n\n").join(notices) + "\n"
        if args.check:
            if path.read_bytes() != content.encode():
                raise SystemExit(f"stale {path.name}, review and run runtime/tools/collect_notices.py")
        else:
            path.write_text(content, encoding="utf-8")


if __name__ == "__main__":
    main()
