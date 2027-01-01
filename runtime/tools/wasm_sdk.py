#!/usr/bin/env python3
"""Stage matching VMIA JavaScript and WebAssembly for the web page or an npm tarball."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from collect_notices import web_notices
from wasm_strip_debug import strip

ROOT = Path(__file__).resolve().parents[2]
EMBED = ROOT / "runtime/embed"
# A module the SDK ships is one sdk.mjs reaches by a relative specifier: a static or dynamic import,
# or new URL('./x.mjs', import.meta.url) (the threads' worker). They are found by following those
# from sdk.mjs, not listed: a list fell behind once (js/wasm_dylink.mjs), and the page and the
# package then failed to load.
COMMENT = re.compile(r"/\*[\s\S]*?\*/|^[ \t]*//[^\n]*", re.M)
REFERENCE = re.compile(r"""(?:\bfrom\s*|\bimport\s*\(\s*|\bnew\s+URL\s*\(\s*)(['"])(\.{1,2}/[^'"]+\.mjs)\1""")


def modules(root=EMBED, entry="sdk.mjs"):
    found, pending = [], [entry]
    while pending:
        name = pending.pop()
        if name in found:
            continue
        path = (root / name).resolve()
        if root.resolve() not in path.parents or not path.is_file():
            raise SystemExit(f"wasm_sdk: {name}: not a module under {root}")
        found.append(name)
        code = COMMENT.sub("", path.read_text())
        for _, spec in REFERENCE.findall(code):
            pending.append((path.parent / spec).resolve().relative_to(root.resolve()).as_posix())
    return sorted(found)


MODULES = tuple(modules())


def stage(out, source, binaries):
    for name in MODULES:
        (out / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / name, out / name)
    for name in ("vmia.wasm", "vmia-mt.wasm"):
        (out / name).write_bytes(strip((binaries / name).read_bytes()))


def page_needs(source):
    """The page's own modules (web/) use some of the SDK's by themselves: an installed package may be older."""
    needs = {spec[2:] for page in (EMBED / "web").glob("*.mjs")
             for _, spec in REFERENCE.findall(COMMENT.sub("", page.read_text())) if spec[2:] in MODULES}
    missing = sorted(name for name in needs if not (source / name).is_file())
    if missing:
        raise SystemExit(f"wasm_sdk: {source} is older than this page: it has no {', '.join(missing)}")


def pack(out, version):
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    manifest = json.loads((EMBED / "package.json").read_text())
    # A tag maps directly to the npm version. Arbitrary dry-run labels stay private.
    if version.startswith("v"):
        if not re.fullmatch(r"v(0|[1-9][0-9]*)(\.(0|[1-9][0-9]*)){2}(-[0-9A-Za-z-]+(\.[0-9A-Za-z-]+)*)?", version):
            raise SystemExit("Expected a version tag such as v0.1.0-alpha.1")
        manifest["version"] = version[1:]
        del manifest["private"]
    else:
        manifest["version"] = f"0.0.0-dev.{commit[:12]}"
    manifest["gitHead"] = commit
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        shutil.unpack_archive(out / "vmia-wasm.tar.gz", work, "gztar", filter="data")
        wasm = work / "vmia-wasm"
        if (wasm / "BUILD-INFO").read_text() != f"vmia {version} ({commit})\n":
            raise SystemExit("Wasm archive version or commit differs from the SDK source")
        package = work / "package"
        stage(package, EMBED, wasm)
        notices = (ROOT / "runtime/tools/release_notices.txt").read_text().splitlines()
        for name in ("BUILD-INFO", "LICENSE", "SECURITY.md", "THIRD_PARTY_NOTICES.md", *notices):
            (package / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(wasm / name, package / name)
        shutil.copyfile(EMBED / "README.md", package / "README.md")
        (package / "package.json").write_text(json.dumps(manifest, indent=2) + "\n")
        subprocess.run(["npm", "pack", "--offline", "--ignore-scripts", "--silent"], cwd=package, check=True)
        # Stable release asset name, also accepted by the download mirror.
        shutil.copyfile(next(package.glob("*.tgz")), out / "vmia-runtime.tar.gz")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    commands = cli.add_subparsers(required=True, dest="command")
    web = commands.add_parser("web")
    web.add_argument("out", type=Path)
    source = web.add_mutually_exclusive_group(required=True)
    source.add_argument("--build", type=Path)
    source.add_argument("--sdk", type=Path)
    npm = commands.add_parser("pack")
    npm.add_argument("version")
    npm.add_argument("out", type=Path)
    args = cli.parse_args()
    if args.command == "web":
        if args.sdk and json.loads((args.sdk / "package.json").read_text())["name"] != "@vmia/runtime":
            cli.error("--sdk must point to an installed @vmia/runtime package")
        page_needs(args.sdk or EMBED)
        stage(args.out, args.sdk or EMBED, args.sdk or args.build)
        (args.out / "LICENSES.txt").write_text(web_notices(args.sdk), encoding="utf-8")
    else:
        pack(args.out, args.version)


if __name__ == "__main__":
    main()
