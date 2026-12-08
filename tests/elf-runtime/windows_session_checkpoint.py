#!/usr/bin/env python3
"""Run the same-host whole-session checkpoint fixture through CrossOver."""

from contextlib import contextmanager
from pathlib import Path
import os
import signal
import subprocess
import tempfile
import time
import uuid

from backends import CrossOver, HostMount, clean_environment


PASSED = b'session baseline: TLS, shared offset, pipe, memory and wait passed\n'
RELEASED = b'vmia: released the session'


@contextmanager
def worker(runner, args, environment, log):
    out, err = log.with_suffix('.out'), log.with_suffix('.err')
    with out.open('wb') as stdout, err.open('wb') as stderr:
        process = subprocess.Popen(runner.command(args), env=environment, start_new_session=True,
                                   stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr)
        try:
            yield process, out, err
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=10)


def wait_for(process, path, marker, report):
    deadline = time.monotonic() + 45
    while marker not in path.read_bytes():
        if process.poll() is not None or time.monotonic() >= deadline:
            raise AssertionError(f'missing {marker!r} in {path.read_bytes()!r}: {report.read_bytes()!r}')
        time.sleep(.02)


def run(worker_exe, fixture, wine, bottle):
    runner = CrossOver(wine, bottle, worker_exe)
    with tempfile.TemporaryDirectory(prefix='vmia-win-checkpoint-') as temporary:
        work = Path(temporary).resolve()
        root = work / 'root'
        root.mkdir()
        (root / 'sequence').write_bytes(b'ABCDE')
        child_file = root / 'child-sequence'
        child_file.write_bytes(b'F')
        # The instance's name lives in a state directory of this run's own.
        home = work / 'home'
        home.mkdir()
        environment = clean_environment(WINEDEBUG='-all', VMIA_HOME='Z:' + str(home).replace('/', '\\'))
        name = 'checkpoint-' + uuid.uuid4().hex[:12]
        snapshot = work / 'session.snapshot'
        # The fixture execs itself by its guest path, so it is a file of the guest's /t.
        program = f'/t/{fixture.name}'
        launch = ['run', '--name', name, '--cpu', 'x86-64-v2', '-e', 'VMIA_TEST_SESSION_RELEASE_FILE=/release',
                  '-e', 'VMIA_TEST_SESSION_CHILD_FILE=/child-sequence', '--root', root,
                  '-v', HostMount(fixture.parent, '/t'), program, '/sequence', 'checkpoint']
        with worker(runner, launch, environment, work / 'source') as (process, out, err):
            wait_for(process, out, b'session checkpoint before parent=', err)
            blocked = work / 'cannot-publish'
            blocked.mkdir()
            failed = subprocess.run(runner.command(['snapshot', '--exit', name, blocked]), env=environment,
                                    capture_output=True, timeout=90)
            assert failed.returncode == 1 and b'cannot publish the snapshot' in failed.stderr, failed
            assert blocked.is_dir() and not blocked.with_suffix('.partial').exists() and process.poll() is None, failed
            capture = subprocess.run(runner.command(['snapshot', '--exit', name, snapshot]), env=environment,
                                     capture_output=True, timeout=90)
            assert capture.returncode == 0 and snapshot.is_file(), (capture.stderr, err.read_bytes())
            assert process.wait(timeout=30) == 0, err.read_bytes()
            assert b'threads=4\n' in out.read_bytes() and PASSED not in out.read_bytes(), out.read_bytes()
            print(out.read_text().strip(), flush=True)

        restore = ['restore', '--trace=all', '--root', root, '-v', HostMount(fixture.parent, '/t'), snapshot]
        with worker(runner, restore, environment, work / 'restore') as (process, out, err):
            wait_for(process, err, RELEASED, err)
            # Check that the new parent is already polling for host input before sending it.
            wait_for(process, err, b'access(#21)', err)
            (root / 'release').touch()
            try:
                status = process.wait(timeout=30)
            except subprocess.TimeoutExpired as error:
                raise AssertionError(f'restored session stalled: {err.read_bytes()[-3000:]!r}') from error
            assert status == 0 and out.read_bytes() == PASSED, (out.read_bytes(), err.read_bytes()[-3000:])
            print(out.read_text().strip(), flush=True)

        # Only the child has this file open. The parent must stage successfully and stay parked.
        child_file.rename(root / 'original-child-sequence')
        child_file.write_bytes(b'F')
        rejected = subprocess.run(runner.command(restore), env=environment, stdin=subprocess.DEVNULL,
                                  capture_output=True, timeout=45)
        assert rejected.returncode == 125 and not rejected.stdout, rejected
        assert b'session member 0 preparation status 0' in rejected.stderr, rejected.stderr
        assert b'/child-sequence changed identity' in rejected.stderr, rejected.stderr
        assert RELEASED not in rejected.stderr and b'[trace:' not in rejected.stderr, rejected.stderr
        print('replacement rejected before either guest ran', flush=True)


if __name__ == '__main__':
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('worker', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('wine', type=Path)
    parser.add_argument('bottle')
    options = parser.parse_args()
    run(options.worker.resolve(), options.fixture.resolve(), options.wine.resolve(), options.bottle)
