#!/usr/bin/env python3
"""Build static PIEs from the pinned gVisor fixtures and upstream GoogleTest."""

import argparse
import json
from pathlib import Path
import re
import subprocess


ARCHES = {'aarch64': '16384', 'x86_64': '4096'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--gvisor-dir', type=Path, required=True)
    parser.add_argument('--googletest-dir', type=Path, required=True)
    parser.add_argument('--zig', default='zig')
    parser.add_argument('--arch', action='append', choices=ARCHES)
    args = parser.parse_args()

    compatibility = Path(__file__).resolve().parent
    manifest = json.loads((compatibility / 'common.json').read_text())
    source = args.gvisor_dir.resolve()
    revision = subprocess.check_output(['git', '-C', source, 'rev-parse', 'HEAD'], text=True).strip()
    if revision != manifest['revision']:
        parser.error(f"expected gVisor revision {manifest['revision']}, found {revision}")
    tests = [Path('test/syscalls/linux') / name for name in manifest['files']]
    subprocess.run(['git', '-C', source, 'diff', '--quiet', 'HEAD', '--', *tests], check=True)
    google = args.googletest_dir.resolve()
    config = (google / 'CMakeLists.txt').read_text()
    version = re.escape(manifest['googletest'])
    if not re.search(rf'^set\(GOOGLETEST_VERSION {version}\)$', config, re.M):
        parser.error(f"expected GoogleTest {manifest['googletest']}")
    googletest, googlemock = google / 'googletest', google / 'googlemock'
    libraries = [googletest / 'src/gtest-all.cc', googlemock / 'src/gmock-all.cc', googletest / 'src/gtest_main.cc']
    args.output.mkdir(parents=True, exist_ok=True)
    for arch in args.arch or ARCHES:
        flags = ['-ffixed-x18'] if arch == 'aarch64' else []
        subprocess.run([args.zig, 'c++', '-target', f'{arch}-linux-musl', '-std=c++20', '-O2',
                        '-fPIE', '-static', '-pie', f'-Wl,-z,max-page-size={ARCHES[arch]}',
                        *flags,
                        '-I', compatibility, '-I', googletest / 'include', '-I', googletest,
                        '-I', googlemock / 'include', '-I', googlemock,
                        *(source / path for path in tests), *libraries,
                        '-o', args.output / f'gvisor-common-{arch}.elf'], check=True)


if __name__ == '__main__':
    main()
