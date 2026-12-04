#!/usr/bin/env python3
"""Build the Linux Go ELFs shared by the native and runtime regression backends."""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import shlex
import subprocess


HERE = Path(__file__).resolve().parent
GO_PREEMPT = 'app.go-preempt'
GO_STRESS = 'app.go-stress'
ARCHES = {'x86_64': ('amd64', 'GOAMD64', 'v1'), 'aarch64': ('arm64', 'GOARM64', 'v8.0')}


@dataclass(frozen=True)
class Workload:
    source: Path
    stdout: bytes
    timeout: int


GO_WORKLOADS = {
    GO_PREEMPT: Workload(HERE / 'fixtures/go_preempt.go', b'Go async preemption and GC OK\n', 90),
    GO_STRESS: Workload(HERE.parent / 'apps/guest/stress.go',
                       b'go-stress total=20000223000 http=5e7578182c6c7948\n', 600),
}
GO_ENV = {'GOMAXPROCS': '2', 'GODEBUG': 'asyncpreemptoff=0'}


def fixture_path(directory, case, architecture):
    stem = case.removeprefix('app.').replace('-', '_')
    return directory / f'{stem}_{architecture}.elf'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--arch', action='append', choices=ARCHES, required=True)
    parser.add_argument('--case', action='append', choices=GO_WORKLOADS, help='default: build both workloads')
    parser.add_argument('--zig', default=os.environ.get('ZIG', 'zig'))
    args = parser.parse_args()
    directory = args.directory.resolve()
    directory.mkdir(parents=True, exist_ok=True)

    for architecture in dict.fromkeys(args.arch):
        go_arch, feature_key, feature_level = ARCHES[architecture]
        environment = dict(os.environ, GOOS='linux', GOARCH=go_arch, CGO_ENABLED='1', GOFLAGS='',
                           CC=shlex.join([args.zig, 'cc', '-target', f'{architecture}-linux-musl']))
        environment[feature_key] = feature_level
        for case in dict.fromkeys(args.case or GO_WORKLOADS):
            output = fixture_path(directory, case, architecture)
            subprocess.run(['go', 'build', '-buildmode=pie', '-ldflags=-linkmode=external -extldflags=-static-pie',
                            '-trimpath', '-o', output, GO_WORKLOADS[case].source], env=environment, check=True)
            print(f'Built {output}', flush=True)


if __name__ == '__main__':
    main()
