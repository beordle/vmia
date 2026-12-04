#!/usr/bin/env python3
"""Freeze and restore a Linux session with live pipe reads and futex waits."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import selectors
import signal
import stat
import struct
import subprocess
import tempfile
import time

from linux_checkpoint import bundle_fixture

IDENTITIES = re.compile(rb'session checkpoint before parent=(\d+) child=(\d+) ptid=(\d+) ctid=(\d+)\n')
RESULT = b'session baseline: TLS, shared offset, pipe, memory and wait passed\n'
DIRECTORY = struct.Struct('<8s6I10Q')
WORKER = struct.Struct('<QQIIII')


def run(command, env, code=0):
    result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, env=env, timeout=25)
    assert result.returncode == code, (command, result.returncode, result.stdout, result.stderr)
    return result.stdout, result.stderr


def child_pids(pid):
    return [int(child) for child in Path(f'/proc/{pid}/task/{pid}/children').read_text().split()]


def worker_status(pid):
    return {tid.name: (tid / 'wchan').read_text().strip()
            for tid in Path(f'/proc/{pid}/task').glob('*')} | {
        child: worker_status(child) for child in child_pids(pid)
    }


@contextmanager
def live_session(command, env):
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=env, start_new_session=True, bufsize=0) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                for child in child_pids(process.pid):
                    try:
                        os.killpg(child, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                os.killpg(process.pid, signal.SIGKILL)
                process.communicate()


def wait_until(condition, what):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        try:
            if value := condition():
                return value
        except (FileNotFoundError, ValueError):
            pass
        time.sleep(0.01)
    raise AssertionError(what)


def blocked_workers(supervisor):
    root, = child_pids(supervisor)
    child, = child_pids(root)
    parent_threads = set(map(int, os.listdir(f'/proc/{root}/task'))) - {root}
    child_threads = set(map(int, os.listdir(f'/proc/{child}/task'))) - {child}
    parent_thread, = parent_threads
    child_thread, = child_threads
    def channel(tid):
        return Path(f'/proc/{tid}/wchan').read_text().strip()
    if ('poll' in channel(child) and 'futex' in channel(child_thread) and 'futex' in channel(parent_thread)):
        return {root, child, parent_thread, child_thread}
    return None


def check_restore(vmia, snap, env, old, timeout=15):
    with live_session([vmia, 'restore', '--session', snap], env) as process:
        tasks = wait_until(lambda: blocked_workers(process.pid), 'new workers did not resume their pipe and futex waits')
        assert len(tasks) == 4 and not tasks & old, (old, tasks)
        stdout, stderr = process.communicate(b'X', timeout=timeout)
        assert process.returncode == 0 and stdout == RESULT and not stderr, (process.returncode, stdout, stderr)


def checkpoint(vmia, snap, env, mode, failure=None):
    destination_exists = snap.exists()
    with live_session([vmia, 'checkpoint', '--session', snap, '--', '/bin/probe', '/root/sequence', mode], env) as process:
        with selectors.DefaultSelector() as ready:
            ready.register(process.stdout, selectors.EVENT_READ)
            assert ready.select(10), 'source did not publish the fixture identities'
        intro = process.stdout.readline() + process.stdout.readline()
        match = IDENTITIES.search(intro)
        assert match, intro
        old = set(map(int, match.groups()))
        assert wait_until(lambda: blocked_workers(process.pid), 'source did not block in pipe and futex') == old
        os.kill(process.pid, signal.SIGUSR2)
        if failure:
            with selectors.DefaultSelector() as ready:
                ready.register(process.stderr, selectors.EVENT_READ)
                assert ready.select(10), 'host freeze did not report the expected save error'
            line = process.stderr.readline()
            assert wait_until(lambda: blocked_workers(process.pid), 'original waits did not thaw') == old
            wait_until(lambda: not list(snap.parent.glob(f'{snap.name}.tmp.*')),
                       'failed save left a temporary image while the original workers were live')
            assert snap.exists() == destination_exists, 'failed save changed the destination'
            stdout, stderr = process.communicate(b'X', timeout=15)
            assert process.returncode == 0 and stdout == RESULT and failure in line + stderr, (stdout, line, stderr)
            return line + stderr
        try:
            process.wait(timeout=15)
        except subprocess.TimeoutExpired as error:
            os.set_blocking(process.stderr.fileno(), False)
            raise AssertionError((mode, process.stderr.read(), snap.exists(), worker_status(process.pid))) from error
        stdout, stderr = process.communicate()
        assert process.returncode == 0 and not stdout and not stderr, (process.returncode, stdout, stderr)
        assert len(old) == 4 and not any(Path(f'/proc/{pid}').exists() for pid in old), old
        return old


def check(template, fixture, directory, mpx=False):
    home = directory / 'state' / 'home'
    home.mkdir(parents=True)
    (home / 'sequence').write_bytes(b'ABCDE')
    env = dict(os.environ, VMIA_HOME=str(home.parent))
    vmia = bundle_fixture(template, fixture, directory, env)
    output, errors = run([vmia, 'shell', '/bin/probe', '--fork-tid'], env)
    assert not output and not errors, (output, errors)
    output, errors = run([vmia, 'shell', '/bin/probe', '/root/sequence'], env)
    assert output.endswith(RESULT) and not errors, (output, errors)
    snapshot = directory / 'session'
    old = checkpoint(vmia, snapshot, env, 'checkpoint')
    assert stat.S_IMODE(snapshot.stat().st_mode) == 0o600
    check_restore(vmia, snapshot, env, old)
    check_restore(vmia, snapshot, env, old)

    timed = directory / 'timed'
    timed_workers = checkpoint(vmia, timed, env, 'timeout')
    time.sleep(3.1)  # let the original absolute futex deadline pass with no live worker
    check_restore(vmia, timed, env, timed_workers, timeout=2)

    existing = directory / 'occupied'
    existing.write_bytes(b'preserve me')
    checkpoint(vmia, existing, env, 'save-fails', b'File exists')
    assert existing.read_bytes() == b'preserve me' and not list(directory.glob('*.tmp.*'))

    unsupported = directory / 'unsupported'
    errors = checkpoint(vmia, unsupported, env, 'unsupported', b'file descriptor')
    assert b' fd ' in errors and not unsupported.exists(), errors
    assert not list(directory.glob('*.tmp.*'))

    if mpx:
        mpx_snapshot = directory / 'mpx'
        mpx_workers = checkpoint(vmia, mpx_snapshot, env, 'mpx')
        data = mpx_snapshot.read_bytes()
        assert [WORKER.unpack_from(data, DIRECTORY.size + i * WORKER.size)[-1] for i in range(2)] == [0, 1]
        check_restore(vmia, mpx_snapshot, env, mpx_workers)
        check_restore(vmia, mpx_snapshot, env, mpx_workers)
        print('Linux session checkpoint: all non-default BNDREGS and BNDCSR values restored exactly')

    damaged = directory / 'bad-worker'
    data = bytearray(snapshot.read_bytes())
    assert DIRECTORY.unpack_from(data)[:2] == (b'VMIASES1', 2)
    offset, *_ = WORKER.unpack_from(data, DIRECTORY.size + WORKER.size)
    struct.pack_into('<Q', data, offset, 0)  # second worker fails preparation after the group is spawned
    damaged.write_bytes(data)
    output, errors = run([vmia, 'restore', '--session', damaged], dict(env, ELFRUN_TRACE='all'), code=125)
    assert not output and b'[trace:' not in errors and b'restore guest' in errors and b'before guest entry' in errors, (
        output, errors)
    print('Linux session checkpoint: live pipe and futex waits resumed, deadline preserved, shared data consumed once, save rollback, and zero guest entry on restore failure')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('template', type=Path)
    parser.add_argument('--fixture', type=Path)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--mpx', action='store_true', help='also save and restore non-default MPX on x86-64')
    modes.add_argument('--mpx-unavailable', choices=('cpu', 'kernel'), help='check a saved MPX session on an unsupported host')
    parser.add_argument('--state-dir', type=Path, help='keep the test bundle and snapshots for a second boot')
    args = parser.parse_args()
    if args.mpx_unavailable:
        if not args.state_dir:
            parser.error('--mpx-unavailable requires --state-dir from an earlier --mpx run')
        directory = args.state_dir.resolve()
        reason = (b'target CPU lacks MPX support' if args.mpx_unavailable == 'cpu' else
                  b'target kernel has not enabled MPX XSAVE state')
        env = dict(os.environ, VMIA_HOME=str(directory / 'state'), ELFRUN_TRACE='all')
        output, errors = run([args.template.resolve(), 'restore', '--session', directory / 'mpx'], env, code=125)
        assert not output and b'[trace:' not in errors and reason in errors, (output, errors)
        print(errors.decode().strip())
        return
    if args.state_dir:
        if not args.fixture:
            parser.error('--state-dir requires --fixture')
        args.state_dir.mkdir(parents=True, exist_ok=True)
        check(args.template.resolve(), args.fixture.resolve(), args.state_dir.resolve(), args.mpx)
        return
    with tempfile.TemporaryDirectory(prefix='vmia-session-') as root:
        directory = Path(root)
        fixture = args.fixture or directory / 'session-guest'
        if not args.fixture:
            source = Path(__file__).parent / 'fixtures' / 'session_process_tree.c'
            subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-static-pie', '-pthread',
                            '-Wall', '-Wextra', '-Werror', source, '-o', fixture], check=True)
        check(args.template.resolve(), fixture.resolve(), directory, args.mpx)


if __name__ == '__main__':
    main()
