#!/usr/bin/env python3
"""Deterministic SPIR-V emitter stability & structural validation gate.

Compiles every shader in tests/metal_vk_diff/shaders.metallib through VMIA's AIR->SPIR-V
translator (Route A and/or Route B), checks:
  1. Built-in air_spirv_validate_basic() (SSA uniqueness, block framing, merge rules)
  2. Zero unrecognized air.* fallback intrinsics
  3. Khronos spirv-val --target-env vulkan1.1 (when spirv-val is on PATH or --require-spirv-val)
  4. Exact SHA-256 match against tests/metal_vk_diff/golden_hashes.json (use --update on
     intentional emitter changes)
"""
import argparse
import gzip
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile


def run(cmd, **kwargs):
    r = subprocess.run(cmd, text=True, capture_output=True, **kwargs)
    if r.returncode != 0:
        if r.stdout:
            sys.stderr.write(r.stdout)
        if r.stderr:
            sys.stderr.write(r.stderr)
        raise SystemExit(r.returncode)
    return r


def resolve_sources_from_manifest(repo_root, wanted_basenames):
    manifest = os.path.join(repo_root, "runtime", "sources.txt")
    found = {}
    with open(manifest) as f:
        for raw in f:
            line = raw.strip()
            if not line or line.startswith("#") or line.startswith("["):
                continue
            base = os.path.basename(line)
            if base in wanted_basenames and base not in found:
                found[base] = os.path.join(repo_root, "runtime", line)
    return [found[b] for b in wanted_basenames if b in found]


def build_tool(repo_root, tmpdir):
    exe = os.path.join(tmpdir, "verify_spirv")
    cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc") or "cc"
    rt_srcs = resolve_sources_from_manifest(repo_root, ("air_spirv.c", "air_mtlb.c", "air_llvm.c"))
    cmd = [
        cc, "-O0", "-I" + os.path.join(repo_root, "runtime"),
        os.path.join(repo_root, "tests/metal_vk_diff/verify_spirv.c"),
        *rt_srcs,
        "-o", exe, "-lm",
    ]
    if sys.platform.startswith("linux"):
        cmd.append("-ldl")
    run(cmd)
    return exe


def build_metallib(repo_root, tmpdir, save_gz=False):
    air = os.path.join(tmpdir, "shaders.air")
    mtlb = os.path.join(tmpdir, "shaders.metallib")
    src = os.path.join(repo_root, "tests/metal_vk_diff/shaders.metal")
    run(["xcrun", "-sdk", "macosx", "metal", "-c", src, "-o", air])
    run(["xcrun", "-sdk", "macosx", "metallib", air, "-o", mtlb])
    if save_gz:
        gz_path = os.path.join(repo_root, "tests/metal_vk_diff/shaders.metallib.gz")
        with open(mtlb, "rb") as fin, open(gz_path, "wb") as raw_out:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw_out, compresslevel=9, mtime=0) as gz:
                shutil.copyfileobj(fin, gz)
        print(f"[metallib] updated {gz_path} ({os.path.getsize(gz_path)} bytes)")
    return mtlb


def load_checked_in_metallib(repo_root, tmpdir):
    gz_path = os.path.join(repo_root, "tests/metal_vk_diff/shaders.metallib.gz")
    if not os.path.exists(gz_path):
        return None
    mtlb = os.path.join(tmpdir, "shaders.metallib")
    with gzip.open(gz_path, "rb") as fin, open(mtlb, "wb") as fout:
        shutil.copyfileobj(fin, fout)
    return mtlb


def main():
    ap = argparse.ArgumentParser(description="Verify SPIR-V determinism & spirv-val across metal_vk_diff")
    ap.add_argument("--route", choices=["auto", "a", "b"], default="auto")
    ap.add_argument("--metallib", help="Prebuilt shaders.metallib (default: checked-in shaders.metallib.gz, or xcrun on macOS)")
    ap.add_argument("--rebuild-metallib", action="store_true", help="Recompile shaders.metal via xcrun and update shaders.metallib.gz")
    ap.add_argument("--golden", default=None, help="Path to golden_hashes.json")
    ap.add_argument("--update", action="store_true", help="Update golden_hashes.json for the tested route")
    ap.add_argument("--require-spirv-val", action="store_true", help="Fail if spirv-val is not on PATH")
    args = ap.parse_args()

    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    golden_path = args.golden or os.path.join(repo_root, "tests/metal_vk_diff/golden_hashes.json")

    with tempfile.TemporaryDirectory(prefix="vmia_verify_spirv_") as tmpdir:
        exe = build_tool(repo_root, tmpdir)
        if args.metallib:
            mtlb = args.metallib
        elif args.rebuild_metallib:
            mtlb = build_metallib(repo_root, tmpdir, save_gz=True)
        else:
            mtlb = load_checked_in_metallib(repo_root, tmpdir) or build_metallib(repo_root, tmpdir)
        spv_dir = os.path.join(tmpdir, "spv")
        os.makedirs(spv_dir, exist_ok=True)

        cmd = [exe, mtlb, spv_dir]
        if args.route != "auto":
            cmd += ["--route", args.route]
        r = run(cmd)
        if r.stderr:
            sys.stderr.write(r.stderr)

        route_key = None
        entries = {}
        for line in r.stdout.splitlines():
            parts = line.split("\t")
            if parts[0] == "ROUTE":
                route_key = parts[1]
            elif parts[0] == "FN":
                name, stage, words = parts[1], parts[2], int(parts[3])
                spv_path = os.path.join(spv_dir, f"{name}.spv")
                data = open(spv_path, "rb").read()
                entries[name] = {
                    "stage": stage,
                    "words": words,
                    "sha256": hashlib.sha256(data).hexdigest(),
                }

        if not route_key or not entries:
            print("verify_spirv: no shaders emitted", file=sys.stderr)
            return 1

        # Optional / required Khronos spirv-val check
        spirv_val = shutil.which("spirv-val")
        if spirv_val:
            spv_fail = 0
            for name in sorted(entries.keys()):
                spv_path = os.path.join(spv_dir, f"{name}.spv")
                vr = subprocess.run([spirv_val, "--target-env", "vulkan1.1", spv_path],
                                    text=True, capture_output=True)
                if vr.returncode != 0:
                    first = vr.stderr.strip().splitlines()[0] if vr.stderr else "error"
                    print(f"SPIRV-VAL FAIL {name}: {first}", file=sys.stderr)
                    spv_fail += 1
            print(f"[{route_key}] spirv-val: {len(entries) - spv_fail}/{len(entries)} PASS")
            if spv_fail:
                return 1
        elif args.require_spirv_val:
            print("verify_spirv: spirv-val not found on PATH", file=sys.stderr)
            return 1
        else:
            print(f"[{route_key}] spirv-val: skipped (not on PATH)")

        # Golden hash check / update
        golden = {}
        if os.path.exists(golden_path):
            golden = json.load(open(golden_path))

        if args.update:
            golden[route_key] = dict(sorted(entries.items()))
            with open(golden_path, "w") as gf:
                json.dump(golden, gf, indent=2, sort_keys=True)
                gf.write("\n")
            print(f"[{route_key}] updated {golden_path} ({len(entries)} shaders)")
            return 0

        if route_key not in golden:
            print(f"[{route_key}] missing from {golden_path}; run with --update", file=sys.stderr)
            return 1

        ref = golden[route_key]
        added = sorted(set(entries) - set(ref))
        removed = sorted(set(ref) - set(entries))
        changed = sorted(
            k for k in (set(entries) & set(ref))
            if entries[k]["sha256"] != ref[k]["sha256"]
        )
        if added or removed or changed:
            print(f"[{route_key}] GOLDEN HASH DRIFT: added={len(added)} removed={len(removed)} changed={len(changed)}",
                  file=sys.stderr)
            for k in added[:10]:
                print(f"  + {k} ({entries[k]['words']}w)", file=sys.stderr)
            for k in removed[:10]:
                print(f"  - {k}", file=sys.stderr)
            for k in changed[:20]:
                print(f"  ~ {k}: {ref[k]['words']}w -> {entries[k]['words']}w "
                      f"({ref[k]['sha256'][:12]} -> {entries[k]['sha256'][:12]})", file=sys.stderr)
            print("If intentional, rerun with --update.", file=sys.stderr)
            return 1

        print(f"[{route_key}] golden hashes: {len(entries)}/{len(entries)} EXACT MATCH")
        return 0


if __name__ == "__main__":
    sys.exit(main())
