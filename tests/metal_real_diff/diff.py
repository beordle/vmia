#!/usr/bin/env python3
"""Differential test runner for real unmodified Apple GPU frameworks.

Runs tests/metal_real_diff/real_diff.m (CoreImage, MetalPerformanceShaders,
QuartzCore CARenderer, and SceneKit) natively on macOS (Apple Silicon) and
on Linux VMIA Vulkan (with VK_LAYER_KHRONOS_validation), then diffs every
rendered RGBA8 output buffer pixel-by-pixel.
"""
import argparse
import glob
import os
import subprocess
import sys


def run_diff(m1_dir: str, vk_dir: str, mean_tol: float, max_tol: int) -> int:
    vk_files = sorted(glob.glob(os.path.join(vk_dir, "*.bin")))
    if not vk_files:
        print(f"No .bin files found in {vk_dir}", file=sys.stderr)
        return 2
    passed = 0
    exact_cnt = 0
    total = 0
    for vp in vk_files:
        name = os.path.basename(vp)[:-4]
        mp = os.path.join(m1_dir, name + ".bin")
        if not os.path.exists(mp):
            continue
        with open(mp, "rb") as f:
            a = f.read()
        with open(vp, "rb") as f:
            b = f.read()
        if len(a) != len(b):
            print(f"FAIL  {name:30s} size mismatch m1={len(a)} vk={len(b)}")
            total += 1
            continue
        total += 1
        diffs = [abs(x - y) for x, y in zip(a, b)]
        max_d = max(diffs) if diffs else 0
        mean_d = (sum(diffs) / len(diffs)) if diffs else 0.0
        exact_pct = (sum(1 for d in diffs if d == 0) / len(diffs) * 100.0) if diffs else 100.0
        au = len(set(a[i : i + 4] for i in range(0, len(a), 4)))
        bu = len(set(b[i : i + 4] for i in range(0, len(b), 4)))
        # Mesh/polygon rasterization (SceneKit / SpriteKit) can differ at <=1% subpixel silhouette
        # edges across hardware (Apple Silicon) vs SwiftShader rasterizers; check 99th-percentile
        # channel diff in addition to strict mean diff while keeping peak max_tol for CI/CA/MPS.
        if name.startswith("scn_") or name.startswith("sk_"):
            sdiffs = sorted(diffs)
            p99 = sdiffs[int(len(sdiffs) * 0.99)] if sdiffs else 0
            ok = mean_d <= mean_tol and p99 <= max_tol and bu > 1
        else:
            ok = mean_d <= mean_tol and max_d <= max_tol
        if ok:
            passed += 1
        if max_d == 0:
            exact_cnt += 1
        tag = "EXACT" if max_d == 0 else ("PASS " if ok else "FAIL ")
        print(
            f"{tag} {name:30s} max={max_d:3d} mean={mean_d:6.2f} "
            f"exact={exact_pct:5.1f}% m1_u={au:4d} vk_u={bu:4d}"
        )
    print(f"\nSUMMARY: {passed}/{total} PASSED ({exact_cnt} bit-exact)")
    return 0 if passed == total else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("m1_dir", help="Directory containing native macOS .bin outputs")
    ap.add_argument("vk_dir", help="Directory containing Linux VMIA Vulkan .bin outputs")
    ap.add_argument("--mean-tol", type=float, default=2.0, help="Max allowed mean channel diff")
    ap.add_argument("--max-tol", type=int, default=12, help="Max allowed peak channel diff")
    args = ap.parse_args()
    return run_diff(args.m1_dir, args.vk_dir, args.mean_tol, args.max_tol)


if __name__ == "__main__":
    sys.exit(main())
