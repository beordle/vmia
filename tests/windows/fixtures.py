#!/usr/bin/env python3
"""Build the x86-64 Windows worker and the Linux ELF fixtures and rootfs images its tests use.

The worker is runtime/tools/build_windows.sh's; this adds the fixtures (tests/elf-runtime/suite.py
--windows-dir) and packs rootfs images (runtime/tools/pack_rootfs.py).
"""

import argparse
from pathlib import Path
import subprocess
import sys

RUNTIME = Path(__file__).resolve().parent.parent.parent / 'runtime'
sys.path.insert(0, str(RUNTIME / 'tools'))
from pack_rootfs import pack_rootfs  # noqa: E402



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build_dir', type=Path)
    parser.add_argument('--zig', default='zig')
    parser.add_argument('--lld', default='ld.lld', help='ELF linker, either ld.lld or rust-lld')
    parser.add_argument('--engine-test', action='store_true',
                        help='also build a separate fixture-only executable for compatibility testing')
    parser.add_argument('--go-preempt', action='store_true', help='build the Go async-preemption static PIE')
    parser.add_argument('--alpine-rootfs', type=Path,
                        help='an Alpine 3.21.3 x86-64 rootfs: link the musl fixture against its loader')
    parser.add_argument('--nodejs', action='store_true', help='pack the rootfs\'s Node libraries as node-rootfs.bin')
    parser.add_argument('--python3', action='store_true', help='pack the rootfs as python-rootfs.bin')
    parser.add_argument('--cli-tools', action='store_true', help='pack the rootfs as cli-rootfs.bin')
    args = parser.parse_args()
    if (args.nodejs or args.python3 or args.cli_tools) and not args.alpine_rootfs:
        parser.error('--nodejs, --python3 and --cli-tools require --alpine-rootfs with their packages installed')
    directory = args.build_dir.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    fixtures = RUNTIME.parent / 'tests/elf-runtime/fixtures'
    elf_linker = [args.lld]
    if Path(args.lld).stem == 'rust-lld':
        elf_linker += ['-flavor', 'gnu']
    c_fixtures = {'fd_events_x86_64': 'fd_events.c', 'vdso_x86_64': 'vdso.c', 'tcp_http_x86_64': 'tcp_http.c'}
    for name in ('static_entry_x86_64', 'exec_target_x86_64', 'thread_tls_x86_64', 'red_zone_x86_64',
                 'generated_code_x86_64', *c_fixtures):
        obj, elf = directory / f'{name}.o', directory / f'{name}.elf'
        source = fixtures / c_fixtures.get(name, f'{name}.S')
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu', '-c', '-ffreestanding',
                        '-fno-stack-protector', '-fPIE', '-O2', str(source),
                        '-o', str(obj)], check=True)
        subprocess.run([*elf_linker, '-pie', '--no-dynamic-linker', '-z', 'max-page-size=4096',
                        str(obj), '-o', str(elf)], check=True)
    subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-musl', '-O2', '-static', '-fPIE', '-pie', '-pthread',
                    str(fixtures / 'signal_thread.c'), '-o', str(directory / 'signal_thread_x86_64.elf')], check=True)
    if args.go_preempt:
        subprocess.run([sys.executable, str(fixtures.parent / 'go_fixtures.py'), str(directory),
                        '--arch', 'x86_64', '--case', 'app.go-preempt', '--zig', args.zig], check=True)
    if args.alpine_rootfs:
        crt = directory / 'musl_start_x86_64.o'
        obj = directory / 'pthread_tls_musl_x86_64.o'
        elf = directory / 'pthread_tls_musl_x86_64.elf'
        compiler = [args.zig, 'cc', '-target', 'x86_64-linux-musl', '-fPIE', '-O2', '-c']
        for source, output in ((fixtures / 'musl_start_x86_64.S', crt), (fixtures / 'pthread_tls.c', obj)):
            subprocess.run([*compiler, str(source), '-o', str(output)], check=True)
        interpreter = '/lib/ld-musl-x86_64.so.1'
        subprocess.run([*elf_linker, '-pie', '--dynamic-linker', interpreter, '-z', 'max-page-size=4096',
                        str(crt), str(obj), str(args.alpine_rootfs / interpreter[1:]), '-o', str(elf)], check=True)
    if args.nodejs:
        root = args.alpine_rootfs.resolve()
        if not (root / 'usr/bin/node').is_file():
            raise SystemExit(f'no Node in {root}')
        pack_rootfs(root, directory / 'node-rootfs.bin', ('lib', 'usr/lib', 'etc', 'usr/share/icu'))
    if args.python3:
        pack_rootfs(args.alpine_rootfs.resolve(), directory / 'python-rootfs.bin', ('.',))
    if args.cli_tools:
        pack_rootfs(args.alpine_rootfs.resolve(), directory / 'cli-rootfs.bin', ('.',))

    command = ['sh', str(RUNTIME / 'tools/build_windows.sh'), str(directory), '--zig', args.zig]
    subprocess.run([*command, *(['--engine-test'] if args.engine_test else [])], check=True)


if __name__ == '__main__':
    main()
