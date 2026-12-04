#!/usr/bin/env python3
"""Run the Linux single-thread checkpoint regression with a native musl toolchain."""

import argparse
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tarfile
import tempfile


def run(command, *, env, code=0):
    with subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as worker:
        try:
            stdout, stderr = worker.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            worker.kill()
            worker.communicate()
            raise
        assert worker.returncode == code, (command, worker.returncode, stdout, stderr)
        return worker.pid, stdout, stderr


def build_fixture(source, output):
    repo = Path(__file__).resolve().parents[3]
    subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-UNDEBUG', '-Wall', '-Wextra', '-Werror', '-static-pie',
                    '-I', repo / 'runtime/legacy/linux', repo / 'tests/legacy/elf-runtime/fixtures' / source,
                    '-o', output], check=True)


def bundle_fixture(template, fixture, directory, env):
    archive = directory / 'guest.tar'
    with tarfile.open(archive, 'w', format=tarfile.USTAR_FORMAT) as tar:
        for name in ('bin', 'etc', 'root'):
            entry = tarfile.TarInfo(name)
            entry.type = tarfile.DIRTYPE
            entry.mode = 0o755
            tar.addfile(entry)
        tar.add(fixture, 'bin/sh')
        tar.add(fixture, 'bin/probe')
    vmia = directory / 'vmia'
    run([template, 'compile', '--rootfs', archive, '-o', vmia], env=env)
    return vmia


def check_checkpoint(template, fixture, directory):
    snapshot = directory / 'guest.snapshot'
    env = dict(os.environ, VMIA_HOME=str(directory / 'state'))
    vmia = bundle_fixture(template, fixture, directory, env)

    command = [vmia, 'checkpoint', snapshot, '--', '/bin/probe', 'resume']
    old_pid, out, err = run(command, env=env)
    before = re.fullmatch(r'before pid=(\d+) heap=(0x[0-9a-f]+)\n', out)
    assert not err and before and int(before[1]) == old_pid, (out, err)
    assert stat.S_IMODE(snapshot.stat().st_mode) == 0o600
    original = snapshot.read_bytes()

    for options in ([], ['--eager'], []):
        new_pid, out, err = run([vmia, 'restore', *options, snapshot], env=env)
        assert new_pid != old_pid, (old_pid, new_pid)
        assert not err and out == f'after pid={new_pid} heap={before[2]} value=42\n', (out, err)
    assert snapshot.read_bytes() == original

    _, _, err = run(command, env=env, code=125)
    assert 'File exists' in err and snapshot.read_bytes() == original, err
    assert not list(directory.glob('.vmia-checkpoint.*'))
    _, out, err = run([vmia, 'shell', '/bin/probe', 'unarmed'], env=env)
    assert out.startswith('before ') and not err, (out, err)

    skipped = directory / 'skipped.snapshot'
    _, out, err = run([vmia, 'checkpoint', skipped, '--', '/bin/probe', 'skip'], env=env, code=125)
    assert not out and 'exited before reaching the checkpoint' in err and not skipped.exists(), (out, err)

    for case in ('shared', 'extra-fd'):
        unsupported = directory / f'{case}.snapshot'
        _, out, err = run([vmia, 'checkpoint', unsupported, '--', '/bin/probe', case], env=env, code=125)
        assert out.startswith('before ') and 'save checkpoint' in err and not unsupported.exists(), (out, err)

    truncated = directory / 'truncated.snapshot'
    truncated.write_bytes(original[:-1])
    for malformed in (truncated, directory / 'trailing.snapshot'):
        if malformed != truncated:
            malformed.write_bytes(original + b'\0')
        for options in ([], ['--eager']):
            _, out, err = run([vmia, 'restore', *options, malformed], env=env, code=125)
            assert not out and 'read checkpoint' in err, (out, err)

    another_bundle = directory / 'another-vmia'
    shutil.copy2(vmia, another_bundle)
    _, out, err = run([another_bundle, 'restore', snapshot], env=env, code=125)
    assert not out and 'read checkpoint' in err, (out, err)
    print('Linux local checkpoint: lazy and eager workers resumed from the saved PC at the original heap address')


def check_xsave(template, fixture, directory, feature):
    snapshot = directory / 'xsave.snapshot'
    env = dict(os.environ, VMIA_HOME=str(directory / 'state'))
    vmia = bundle_fixture(template, fixture, directory, env)
    _, out, err = run([vmia, 'checkpoint', snapshot, '--', '/bin/probe', feature], env=env)
    assert not out and not err, (out, err)
    for options in ([], ['--eager']):
        _, out, err = run([vmia, 'restore', *options, snapshot], env=env)
        assert out == f'{feature} XSAVE state restored exactly\n' and not err, (out, err)
    print(f'Linux local checkpoint: non-default {feature} state restored exactly in both modes')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('--fixture', type=Path, help='use a prebuilt fixture instead of invoking cc')
    parser.add_argument('--xsave', choices=('avx512', 'amx'), help='test this x86-64 XSAVE feature on real hardware')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vmia-checkpoint-') as root:
        directory = Path(root)
        fixture = args.fixture or directory / 'checkpoint-local'
        if not args.fixture:
            build_fixture('checkpoint_xsave.c' if args.xsave else 'checkpoint_local.c', fixture)
        if args.xsave:
            check_xsave(args.template.resolve(), fixture, directory, args.xsave)
        else:
            check_checkpoint(args.template.resolve(), fixture, directory)


if __name__ == '__main__':
    main()
