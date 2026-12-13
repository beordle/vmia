#!/usr/bin/env python3
"""Build a reusable VMIA image, run it under Wasm, or export it as HTML."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile

import build_html
from oci2html import prepare_rootfs


NODE_RUNNER = Path(__file__).resolve().parent.parent / "embed" / "js" / "node.mjs"
PLATFORMS = ("linux/arm64", "linux/amd64")


def build(args):
    if not args.image and not args.tar:
        raise ValueError("provide an OCI image reference or --tar FILE")
    if args.tar and args.image:
        raise ValueError("choose an OCI image reference or --tar FILE")
    output = args.output.absolute()
    if output.exists() or output.is_symlink():
        raise ValueError(f"image directory already exists: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".vmia-image-", dir=output.parent) as temporary:
        stage = Path(temporary) / "image"
        arch = args.platform.removeprefix("linux/")
        config, arch, label, digest, identity = prepare_rootfs(
            stage / "rootfs.pack", args.image, args.tar, arch, resolve_user=True,
        )
        settings = config.get("config") or {}
        manifest = {
            "version": 1,
            "source": label,
            "digest": digest,
            "platform": f"linux/{arch}",
            "entrypoint": settings.get("Entrypoint") or [],
            "cmd": settings.get("Cmd") or [],
            "env": settings.get("Env") or [],
            "workdir": settings.get("WorkingDir") or "/",
            "user": settings.get("User") or "",
            "identity": identity,
        }
        validate_manifest(manifest)
        (stage / "image.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        stage.rename(output)
    print(f"Built {output} ({manifest['platform']})")
    return 0


def validate_manifest(manifest):
    if not isinstance(manifest, dict) or manifest.get("version") != 1:
        raise ValueError("unsupported image.json version")
    if manifest.get("platform") not in PLATFORMS:
        raise ValueError("image.json requires a supported Linux platform")
    for field in ("entrypoint", "cmd", "env"):
        values = manifest.get(field)
        if not isinstance(values, list) or any(not isinstance(value, str) or "\0" in value for value in values):
            raise ValueError(f"invalid image.json field: {field}")
    if any(not value.partition("=")[0] or "=" not in value for value in manifest["env"]):
        raise ValueError("image environment entries must be KEY=VALUE")
    workdir = manifest.get("workdir")
    if not isinstance(workdir, str) or not workdir.startswith("/") or "\0" in workdir:
        raise ValueError("image working directory must be an absolute guest path")
    identity = manifest.get("identity")
    if not isinstance(identity, str) or (identity and not re.fullmatch(r"[0-9]+:[0-9]+", identity)):
        raise ValueError("resolved image identity must be UID:GID")


def launch_config(args):
    pack = args.bundle / "rootfs.pack"
    with pack.open("rb") as source:
        if source.read(8) != b"ELFROOT3":
            raise ValueError(f"invalid ELFROOT3 image: {pack}")
    manifest = json.loads((args.bundle / "image.json").read_text(encoding="utf-8"))
    validate_manifest(manifest)
    command = args.command
    if command[:1] == ["--"]:
        command = command[1:]
    command = manifest["entrypoint"] + (command or manifest["cmd"])
    if not command or not command[0]:
        raise ValueError("image has no startup command; supply one after the image directory")
    options = ["-w", manifest["workdir"], "--egress", "deny"]
    if manifest["identity"]:
        options.extend(("--user", manifest["identity"]))
    for env in manifest["env"]:
        options.extend(("-e", env))
    if args.wasm is not None and not args.wasm.is_file():
        raise ValueError(f"Wasm runtime not found: {args.wasm}")
    return pack, options, command


def run(args):
    pack, options, command = launch_config(args)
    if args.tty:
        options.insert(0, "-t")
    runtime = ["--wasm", str(args.wasm)] if args.wasm else ["--sdk"]
    result = subprocess.run([
        "node", str(NODE_RUNNER), *runtime, "--image-file", f"image={pack}",
        "run", *options, "image", "--", *command,
    ])
    return result.returncode if result.returncode >= 0 else 128 - result.returncode


def export(args):
    pack, options, command = launch_config(args)
    output = args.output.absolute()
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.resolve() in (args.wasm.resolve(), pack.resolve(), (args.bundle / "image.json").resolve()):
        raise ValueError("HTML output would replace one of its inputs")
    with tempfile.TemporaryDirectory(prefix=".vmia-html-", dir=output.parent) as temporary:
        staged_html = Path(temporary) / output.name
        html_args = argparse.Namespace(
            wasm=args.wasm, rootfs=None if args.rootfs_url else pack, rootfs_url=args.rootfs_url,
            title=f"VMIA — {args.bundle.name}", wisp="", snapshot=None, snap_url="",
            aot_url="", gui="", output=staged_html,
        )
        build_html.cmd_build(html_args, command=command, run_options=options)
        staged_html.replace(output)
    print(f"Exported {output}")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    builder = actions.add_parser("build", help="prepare a reusable rootfs and OCI config")
    builder.add_argument("image", nargs="?", help="OCI image reference")
    builder.add_argument("--tar", type=Path, help="local image archive or rootfs tar")
    builder.add_argument("--platform", choices=("auto", *PLATFORMS), default="auto")
    builder.add_argument("-o", "--output", type=Path, required=True)
    builder.set_defaults(handler=build)

    runner = actions.add_parser("run", help="run a prepared image under the Node Wasm host")
    runner.add_argument("-t", "--tty", action="store_true")
    runner.add_argument("--wasm", type=Path, help="override the installed @vmia/runtime with a local Wasm build")
    runner.set_defaults(handler=run)
    exporter = actions.add_parser("export", help="make a standalone or HTTP Range-backed HTML page")
    exporter.add_argument("-o", "--output", type=Path, required=True)
    exporter.add_argument("--wasm", type=Path, required=True, help="path to vmia.wasm built from this checkout")
    exporter.add_argument("--rootfs-url", default="", help="serve rootfs.pack separately with HTTP Range")
    exporter.set_defaults(handler=export)
    for action in (runner, exporter):
        action.add_argument("bundle", type=Path, help="directory produced by build")
        action.add_argument("command", nargs=argparse.REMAINDER, help="replace the image Cmd")

    args = parser.parse_args()
    try:
        return args.handler(args)
    except KeyboardInterrupt:
        return 130
    except (OSError, ValueError, RuntimeError, KeyError, tarfile.TarError, subprocess.SubprocessError) as error:
        print(f"vmia-image: {error}", file=sys.stderr)
        return 125


if __name__ == "__main__":
    sys.exit(main())
