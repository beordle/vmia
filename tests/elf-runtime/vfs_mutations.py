#!/usr/bin/env python3
"""Run the same file-mutation assertions on native Linux and embedded Alpine."""

import argparse
from contextlib import contextmanager
import io
from pathlib import Path
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import time

from suite import CrossOver, clean_environment, expect


def add_link_fixture(archive):
    directory = tarfile.TarInfo('vmia_vfs_links')
    directory.type = tarfile.DIRTYPE
    directory.mode = 0o755
    archive.addfile(directory)
    link = tarfile.TarInfo('vmia_vfs_links/link')
    link.type = tarfile.SYMTYPE
    link.linkname = 'missing/target'
    archive.addfile(link)
    data = b'ordinary'
    regular = tarfile.TarInfo('vmia_vfs_links/regular')
    regular.size = len(data)
    archive.addfile(regular, io.BytesIO(data))


def windows_command(args, executable, state, guest_args):
    guest = ['shell', '/vfs_mutations', *guest_args]
    if args.crossover_wine:
        command = CrossOver(args.crossover_wine, args.crossover_bottle, executable).command(guest)
        windows_home = 'Z:' + str(state).replace('/', '\\')
        command[3:3] = ['--env', shlex.quote('VMIA_HOME=' + windows_home)]
        return command, clean_environment(WINEDEBUG='-all')
    return [executable, *guest], clean_environment(VMIA_HOME=str(state))


def run_case(command, cwd, environment):
    # A host descendant can retain the CrossOver capture pipe after exit.
    with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
        result = subprocess.run(command, cwd=cwd, env=environment, stdin=subprocess.DEVNULL,
                                stdout=stdout, stderr=stderr, timeout=90)
        stdout.seek(0)
        stderr.seek(0)
        result.stdout, result.stderr = stdout.read(), stderr.read()
    return result


@contextmanager
def exchange_writer(args, executable, state, side, rounds, mode, *options):
    command, environment = windows_command(args, executable, state, [mode, str(rounds), side, *options])
    stdout = state.parent / f'{state.name}-{side}.stdout'
    stderr = state.parent / f'{state.name}-{side}.stderr'
    with stdout.open('wb') as out, stderr.open('wb') as err:
        process = subprocess.Popen(command, cwd=state.parent, env=environment,
                                   stdin=subprocess.PIPE, stdout=out, stderr=err)
        try:
            yield process, stdout, stderr
        finally:
            if process.poll() is None:
                process.kill()
            process.stdin.close()
            process.wait(timeout=30)


def await_writer(writer, transcript):
    process, stdout, stderr = writer
    deadline = time.monotonic() + 45
    while True:
        observed = stdout.read_bytes()
        if observed.startswith(transcript):
            return
        if not transcript.startswith(observed) or process.poll() is not None or time.monotonic() >= deadline:
            raise AssertionError(f'expected {transcript!r}, got {observed!r}, '
                                 f'exit={process.poll()}, stderr={stderr.read_bytes()[:700]!r}')
        time.sleep(0.02)


def start_writer(writer, command=b'g'):
    process, _, _ = writer
    process.stdin.write(command)
    process.stdin.flush()


def finish_writer(writer, code, transcript):
    process, stdout, stderr = writer
    result = subprocess.CompletedProcess(process.args, process.wait(timeout=45),
                                         stdout.read_bytes(), stderr.read_bytes())
    expect(result, code, transcript)


def exercise_exchange_writers(args, executable, state, rounds, parents=False):
    mode = '--parent-exchange-worker' if parents else '--exchange-worker'
    with exchange_writer(args, executable, state, 'left', rounds, mode) as left, \
            exchange_writer(args, executable, state, 'right', rounds, mode) as right:
        workers = (left, right)
        transcript = b''
        for i in range(rounds):
            transcript += b'ready\n'
            for writer in workers:
                await_writer(writer, transcript)
            # Path and dirfd rounds alternate after the controls. Reverse the
            # release order between pairs so both forms start on either side.
            order = (i - 2) // 2 if parents and i >= 2 else i
            first, second = workers if order % 2 == 0 else (right, left)
            transcript += b'done\n'
            start_writer(first)
            if parents and i < 2:
                # Force each serial order once with both dirfds already open.
                await_writer(first, transcript)
            start_writer(second)
            for writer in workers:
                await_writer(writer, transcript)
            if parents:
                transcript += b'checked\n'
                for writer in workers:
                    start_writer(writer, b'v')
                for writer in workers:
                    await_writer(writer, transcript)
        for writer in workers:
            finish_writer(writer, 0, transcript)


def exercise_interrupted_exchange(args, executable, crash_executable, state, phase, parents=False):
    mode = '--parent-exchange-worker' if parents else '--exchange-worker'
    options = (phase,) if parents else ()
    with exchange_writer(args, crash_executable, state, 'left', 1, mode, *options) as left, \
            exchange_writer(args, executable, state, 'right', 1, mode, *options) as right:
        ready = b'ready\n'
        for writer in (left, right):
            await_writer(writer, ready)
        # The engine-test worker stops with the mutex held and the shared
        # generation still odd. The survivor already has the original view.
        marker = state / 'home' / '.vx~namespace' / f'test-stop-{phase}'
        marker.touch(exist_ok=False)
        start_writer(left)
        finish_writer(left, 77, ready)
        start_writer(right, b'a' if phase == 'after' and not parents else b'g')
        done = ready + b'done\n'
        if parents:
            await_writer(right, done)
            start_writer(right, b'v')
            done += b'checked\n'
        finish_writer(right, 0, done)


def check_windows_exchanges(args, base):
    executable = args.executable.resolve()
    crash_executable = args.engine_test.resolve()

    def run(state, mode, *guest_args):
        command, environment = windows_command(args, executable, state, [mode, *guest_args])
        expect(run_case(command, base, environment), 0, b'')

    state = base / 'parallel'
    rounds = str(args.rounds)
    run(state, '--exchange-init', rounds)
    exercise_exchange_writers(args, executable, state, args.rounds)
    run(state, '--exchange-verify', rounds, 'either')
    print(f'{rounds} overlapping pairs: both updates verified after restart', flush=True)

    state = base / 'parents'
    parent_rounds = args.rounds + 2
    run(state, '--parent-exchange-init', str(parent_rounds))
    exercise_exchange_writers(args, executable, state, parent_rounds, parents=True)
    run(state, '--parent-exchange-verify', str(parent_rounds))
    print(f'{args.rounds} concurrent parent/child pairs and 2 ordered controls: '
          'held dirfds and restarted names and contents verified', flush=True)

    for phase, order in [('before', 'right-only'), ('after', 'left-first')]:
        state = base / phase
        run(state, '--exchange-init', '1')
        exercise_interrupted_exchange(args, executable, crash_executable, state, phase)
        run(state, '--exchange-verify', '1', order)
        print(f'interruption {phase} publication: live worker and restart preserved both names', flush=True)

        state = base / f'parents-{phase}'
        run(state, '--parent-exchange-init', '1', phase)
        exercise_interrupted_exchange(args, executable, crash_executable, state, phase, parents=True)
        run(state, '--parent-exchange-verify', '1', phase)
        print(f'parent interruption {phase} publication: held dirfd exchange and restarted names and contents verified',
              flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    tasks = parser.add_subparsers(dest='task', required=True)
    fixture = tasks.add_parser('fixture', help='add the compiled assertion program to an Alpine tar')
    fixture.add_argument('rootfs', type=Path)
    fixture.add_argument('elf', type=Path)
    fixture.add_argument('output', type=Path)
    check = tasks.add_parser('check', help='run assertions in an isolated directory or VMIA home')
    check.add_argument('executable', type=Path)
    check.add_argument('--native', action='store_true', help='execute the assertion ELF directly on Linux')
    check.add_argument('--links', action='store_true', help='run the link creation assertions by themselves')
    check.add_argument('--macos-rootfs', type=Path, help='run macOS VMIA with a rootfs containing /vfs_mutations')
    check.add_argument('--crossover-wine', type=Path)
    check.add_argument('--crossover-bottle')
    parallel = tasks.add_parser('windows-exchange', help='check overlapping writers and interruption recovery')
    parallel.add_argument('executable', type=Path)
    parallel.add_argument('--engine-test', type=Path, required=True,
                          help='executable bundled from the --engine-test template')
    parallel.add_argument('--rounds', type=int, choices=range(1, 129), default=16, metavar='1..128')
    parallel.add_argument('--crossover-wine', type=Path)
    parallel.add_argument('--crossover-bottle')
    args = parser.parse_args()

    if args.task == 'fixture':
        shutil.copyfile(args.rootfs, args.output)
        with tarfile.open(args.output, 'a', format=tarfile.USTAR_FORMAT) as archive:
            archive.add(args.elf, arcname='vfs_mutations')
            add_link_fixture(archive)
        return
    if bool(args.crossover_wine) != bool(args.crossover_bottle):
        parser.error('specify both CrossOver options for the Windows executable')
    if args.task == 'windows-exchange':
        with tempfile.TemporaryDirectory(prefix='vmia-vfs-exchange-') as temporary:
            check_windows_exchanges(args, Path(temporary).resolve())
        return
    if sum(bool(option) for option in (args.native, args.crossover_wine, args.macos_rootfs)) > 1:
        parser.error('select only one test backend')

    executable = args.executable.resolve()
    guest_args = ['--links'] if args.links else []
    with tempfile.TemporaryDirectory(prefix='vmia-vfs-mutations-') as temporary:
        base = Path(temporary).resolve()
        state = base / 'state'
        if args.native:
            packed = base / 'package'
            packed.mkdir()
            (packed / 'link').symlink_to('missing/target')
            (packed / 'regular').write_bytes(b'ordinary')
            command = [executable, *(guest_args or [packed])]
            environment = clean_environment()
        elif args.crossover_wine:
            command, environment = windows_command(args, executable, state, guest_args)
        elif args.macos_rootfs:
            command = [executable, 'run', args.macos_rootfs.resolve(), '/vfs_mutations', *guest_args]
            environment = clean_environment(VMIA_HOME=str(state))
        else:
            command = [executable, 'shell', '/vfs_mutations', *guest_args]
            environment = clean_environment(VMIA_HOME=str(state))
        result = run_case(command, base, environment)
        expected = b'tmpfs symlink and hardlink creation passed\n'
        if not args.links:
            expected = (b'trailing slash mutations passed\nno-replace rename passed\ndot components passed\n'
                        b'packed O_PATH links passed\npersistent O_PATH links passed\n'
                        b'tmpfs O_PATH links passed\ntmpfs link opens passed\ntmpfs link metadata passed\n'
                        b'tmpfs link mutations passed\n') + expected + b'rename exchange passed\n'
        expect(result, 0, expected)
        print(result.stdout.decode(), end='')


if __name__ == '__main__':
    main()
