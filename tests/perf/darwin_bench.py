"""Interleave native macOS and VMIA builds on the same local workload."""

import argparse
import json
import math
import os
import platform
import statistics
import subprocess
import tempfile
from pathlib import Path


def measure(command, direct, cases):
    env = os.environ.copy()
    env.pop("ELFRUN_UNSANDBOXED", None)
    if direct:
        env["ELFRUN_UNSANDBOXED"] = "1"
    text = subprocess.check_output(command, text=True, timeout=90, env=env)
    results = {}
    for line in text.splitlines():
        case, *numbers = line.split()
        values = [float(number) for number in numbers]
        if case in results or len(values) != 10 or not all(math.isfinite(v) and v > 0 for v in values):
            raise ValueError(f"invalid timings: {line}")
        results[case] = values
    if set(results) != cases:
        raise ValueError(f"unexpected cases: {text}")
    return results


def run(source_file, cases, unit, *, probe_args=(), crowded_cases=None):
    source = Path(source_file).with_suffix(".c")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vmia", type=Path, help="build being measured")
    parser.add_argument("--before", type=Path, help="previous vmia build")
    parser.add_argument("--rounds", type=int, default=6)
    parser.add_argument("--direct-unsandboxed", action="store_true",
                        help="run this trusted probe with direct directory access and no worker sandbox")
    parser.add_argument("--out", type=Path, help="write machine details and all samples as JSON")
    if crowded_cases:
        parser.add_argument("--crowded", action="store_true")
    args = parser.parse_args()
    if crowded_cases and args.crowded:
        cases = crowded_cases
        probe_args = (*probe_args, "--crowded")
    if args.rounds < 1:
        parser.error("rounds must be positive")
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        parser.error("requires Apple Silicon macOS")
    machine = {
        "probe": source.stem,
        "mode": "direct-unsandboxed" if args.direct_unsandboxed else "proxy",
        "model": subprocess.check_output(["sysctl", "-n", "hw.model"], text=True).strip(),
        "cpu": subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip(),
        "macos": platform.mac_ver()[0],
    }
    if crowded_cases and args.crowded:
        machine["crowded"] = True
    samples = []
    with tempfile.TemporaryDirectory(prefix=f"{source.stem}-") as tmp:
        base = Path(tmp).resolve()
        probe = base / "probe"
        subprocess.run(["xcrun", "clang", "-Wall", "-Wextra", "-Werror", "-O2", source, "-o", probe], check=True)
        commands = {"native": [probe, *probe_args]}
        sandbox = ["--sandbox", "none"] if args.direct_unsandboxed else []
        for name, binary in (("before", args.before), ("after", args.vmia)):
            if binary:
                upper = base / name
                (upper / "System").mkdir(parents=True)
                commands[name] = [binary.resolve(), "run", *sandbox, "--engine", "shadow", "--egress", "deny",
                                  "--root", "/:ro", "--upper", upper, probe, *probe_args]
        for i in range(args.rounds):
            order = list(commands)
            if i % 2:
                order.reverse()
            samples.append({name: measure(commands[name], args.direct_unsandboxed and name != "native", cases)
                            for name in order})
    print(machine)
    print(f"Median {unit}, ratio to native, paired wins vs before")
    for case in samples[0]["native"]:
        values = {name: [statistics.median(row[name][case]) for row in samples] for name in commands}
        times = {name: statistics.median(series) for name, series in values.items()}
        wins = ""
        if args.before:
            count = sum(a < b for a, b in zip(values["after"], values["before"]))
            wins = f"{count}/{args.rounds} faster"
        print(case, *(f"{k} {v:.0f} ({v / times['native']:.1f}x)" for k, v in times.items()), wins)
    if args.out:
        args.out.write_text(json.dumps({"machine": machine, "unit": unit, "samples": samples}, indent=2) + "\n")
