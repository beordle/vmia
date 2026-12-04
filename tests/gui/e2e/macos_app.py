#!/usr/bin/env python3
"""Verify a clean Launch Services run of the ad-hoc signed VMIA.app."""

import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time


def wait_for(check, message, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if result := check():
            return result
        time.sleep(0.15)
    raise RuntimeError(message)


def processes():
    snapshot = {}
    output = subprocess.check_output(['/bin/ps', '-axww', '-o', 'pid=,ppid=,command='], text=True)
    for line in output.splitlines():
        pid, parent, command = line.split(maxsplit=2)
        snapshot[int(pid)] = (int(parent), command)
    return snapshot


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('app', type=Path)
    app = parser.parse_args().app.resolve()
    contents = app / 'Contents'
    vmia = contents / 'MacOS/vmia'
    elfrun = contents / 'Helpers/elfrun'
    worker = contents / 'Helpers/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker'
    rootfs = contents / 'Resources/Alpine'
    verify = ['/usr/bin/codesign', '--verify', '--deep', '--strict', app]
    subprocess.run(verify, check=True)

    with tempfile.TemporaryDirectory(prefix='vmia app smoke ') as temporary:
        directory = Path(temporary).resolve()
        inspect = directory / 'desktop'
        subprocess.run(['/usr/bin/xcrun', 'swiftc', Path(__file__).with_name('desktop.swift'),
                        '-o', inspect], check=True)
        state = directory / 'state'
        home = state / 'desktop/home'
        env = dict(os.environ, VMIA_HOME=str(state), ELFRUN_WRITABLE_ROOT='1')
        error_log = directory / 'app.stderr'

        def launch():
            previously_running = set(processes())
            subprocess.run(['/usr/bin/open', '-n', '-F', '--env', f'VMIA_HOME={state}',
                            '--env', 'ELFRUN_WRITABLE_ROOT=1', '--stderr', error_log, app], check=True)
            return wait_for(
                lambda: next((pid for pid, (_, command) in processes().items()
                              if pid not in previously_running and command == str(vmia)), None),
                'Launch Services did not start the bundled executable',
            )

        def check_window(pid):
            def visible():
                result = subprocess.run([inspect, 'inspect', str(pid), ''], capture_output=True, text=True)
                if result.returncode == 0:
                    return result.stdout.strip()
                return None

            geometry = wait_for(visible, 'The VMIA window did not appear')
            width, height, *_ = geometry.split()
            if int(width) < 120 or int(height) < 120:
                raise RuntimeError(f'Unexpected VMIA window dimensions {geometry}')
            return geometry

        def instance(pid):
            return next(((child, command) for child, (parent, command) in processes().items()
                         if parent == pid and command.startswith(f'{elfrun} instance --rootfs {rootfs} ')), None)

        def stop(pid):
            if pid not in processes():
                return
            broker = instance(pid)
            if broker:
                subprocess.run([elfrun, 'instance-stop', broker[1].rsplit(' ', 1)[1]], check=True, timeout=10)
                wait_for(lambda: pid not in processes() and broker[0] not in processes(),
                         'VMIA did not exit after stopping the bundled broker')
            else:
                os.kill(pid, signal.SIGTERM)

        def guest(script):
            return subprocess.check_output([vmia, 'shell', '/bin/sh', '-ec', script], env=env, timeout=20)

        def assert_preinstalled():
            if (state / 'desktop/rootfs').exists() or list((state / 'runtimes').iterdir()):
                raise RuntimeError('Startup materialized another rootfs or runtime outside VMIA.app')

        pid = launch()
        try:
            window = check_window(pid)
            broker, _ = wait_for(lambda: instance(pid), 'The application did not use its bundled rootfs and broker')
            wait_for(lambda: any(parent == broker and command.startswith(f'{worker} ')
                                 for parent, command in processes().values()),
                     'The application did not execute the bundled worker')
            assert_preinstalled()
            output = guest('test "$(pwd)" = /root; test -d /run/vmia-drops; '
                           'if touch /etc/vmia-smoke-marker 2>/dev/null; then exit 1; fi; '
                           'printf "persisted\\n" > /root/macos-app-smoke.txt; cat /etc/alpine-release')
            if output.count(b'.') < 2 or (home / 'macos-app-smoke.txt').read_bytes() != b'persisted\n':
                raise RuntimeError(f'Unexpected guest root or home {output!r}')
        finally:
            stop(pid)

        pid = launch()
        try:
            check_window(pid)
            if guest('cat /root/macos-app-smoke.txt') != b'persisted\n':
                raise RuntimeError('The application lost the persistent home on relaunch')
            assert_preinstalled()
        finally:
            stop(pid)
        subprocess.run(verify, check=True)
        print(f'Launch Services opened {window}. The bundled worker and signed rootfs passed both launches.')


if __name__ == '__main__':
    main()
