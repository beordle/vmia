"""Exercise the same serial ELF on PTYs, a virtual COM pair or hardware."""

import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import tempfile
import time
from contextlib import ExitStack

from backends import windows_run
from suite import clean_instances, expect, run, start_instance


GUEST_PORTS = ('/dev/ttyUSB0', '/dev/ttyACM0')


def macos_command(worker, binary, host_port, temporary, supervisors):
    root = Path(temporary) / 'root'
    root.mkdir()
    shutil.copy2(binary, root / binary.name)
    control = Path(temporary) / 'control.sock'
    guest_port = GUEST_PORTS[0]
    start_instance(worker, root, control, supervisors, serial=[(host_port, guest_port)])
    return [worker, 'run', '--instance', control, '/' + binary.name, guest_port]


def read_exact(fd, expected):
    deadline = time.monotonic() + 5
    received = bytearray()
    while len(received) < len(expected):
        seconds = max(0, deadline - time.monotonic())
        if not select.select([fd], [], [], seconds)[0]:
            raise AssertionError(f'expected serial bytes {expected!r}, received {received!r}')
        chunk = os.read(fd, len(expected) - len(received))
        if not chunk:
            break
        received.extend(chunk)
    if received != expected:
        raise AssertionError(f'expected serial bytes {expected!r}, received {received!r}')


def check_serial_pty(worker, binary, environment, expected):
    master, slave = os.openpty()
    supervisors = []
    try:
        with tempfile.TemporaryDirectory(prefix='serial-probe-', dir='/private/tmp' if worker else None) as directory:
            path = os.ttyname(slave)
            command = macos_command(worker, binary, path, directory, supervisors) if worker else [binary, path]
            with subprocess.Popen([*command, 'pty'], env=environment, start_new_session=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as guest:
                error = None
                try:
                    read_exact(master, b'hello')
                    os.write(master, b'world')
                    read_exact(master, b'hangup')
                    os.close(master)
                    master = -1
                    stdout, stderr = guest.communicate(timeout=8)
                except (OSError, AssertionError, subprocess.TimeoutExpired) as cause:
                    error = cause
                    if guest.poll() is None:
                        guest.kill()
                    stdout, stderr = guest.communicate(timeout=8)
                if error or guest.returncode or stdout != expected:
                    raise AssertionError(f'{error or "serial guest failed"}: exit={guest.returncode}, '
                                         f'stdout={stdout!r}, stderr={stderr!r}')
    finally:
        clean_instances(supervisors)
        for fd in (master, slave):
            if fd >= 0:
                os.close(fd)


def check_serial_hardware(worker, binary, device, environment, expected):
    device = device.resolve(strict=True)
    if worker:
        listing = run([worker, 'serial-list'], environment=environment, timeout=5)
        expect(listing, 0)
        prefixes = (line.split(b'\t', 2)[:2] for line in listing.stdout.splitlines())
        usb = [os.fsencode(device), b'usb'] in prefixes
    else:
        parent = (Path('/sys/class/tty') / device.name / 'device').resolve()
        usb = any((entry / 'idVendor').is_file() and (entry / 'idProduct').is_file()
                  for entry in (parent, *parent.parents))
    if not usb:
        raise AssertionError(f'no USB serial device at {device}')
    supervisors = []
    try:
        with tempfile.TemporaryDirectory(prefix='serial-probe-', dir='/private/tmp' if worker else None) as directory:
            command = macos_command(worker, binary, device, directory, supervisors) if worker else [binary, device]
            expect(run([*command, 'loopback'], environment=environment, timeout=15, start_new_session=True),
                   0, expected)
    finally:
        clean_instances(supervisors)


def windows_pair_arguments(binary, ports):
    guest, peer = GUEST_PORTS
    return [*windows_run([], binary, options=['--serial', ports[0], guest, '--serial', ports[1], peer]),
            guest, 'pair', peer]


def map_bottle_ports(prefix, paths, cleanup):
    dosdevices = prefix / 'dosdevices'
    ports = []
    for path in paths:
        for number in range(1, 33):
            alias = dosdevices / f'com{number}'
            try:
                alias.symlink_to(path)
            except FileExistsError:
                continue
            cleanup.callback(alias.unlink)
            ports.append(f'COM{number}')
            break
        else:
            raise AssertionError('no unused COM1–COM32 slots in the test bottle')
    return ports


def check_serial_pair(binary, environment, expected, worker=None, ports=None, crossover=None, prefix=None):
    if worker:
        expect(run([worker, *windows_pair_arguments(binary, ports)], environment=environment, timeout=20), 0, expected)
        return

    with ExitStack() as cleanup:
        masters, paths = [], []
        for _ in range(2):
            master, slave = os.openpty()
            cleanup.callback(os.close, master)
            cleanup.callback(os.close, slave)
            masters.append(master)
            paths.append(os.ttyname(slave))
        if crossover:
            ports = map_bottle_ports(prefix, paths, cleanup)
            command = crossover.command(windows_pair_arguments(binary, ports))
            environment |= {'WINEDEBUG': '-all'}
        else:
            command = [binary, paths[0], 'pair', paths[1]]
        with subprocess.Popen(command, env=environment, start_new_session=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as guest:
            moved = [0, 0]
            deadline = time.monotonic() + 25
            try:
                while guest.poll() is None and time.monotonic() < deadline:
                    for source in select.select(masters, [], [], 0.1)[0]:
                        index = masters.index(source)
                        chunk = os.read(source, 1024)
                        moved[index] += os.write(masters[1 - index], chunk)
            finally:
                if guest.poll() is None:
                    try:
                        os.killpg(guest.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                stdout, stderr = guest.communicate(timeout=5)
            if guest.returncode or stdout != expected or moved != [10, 9]:
                raise AssertionError(f'serial pair exit={guest.returncode}, bytes={moved}, '
                                     f'stdout={stdout!r}, stderr={stderr!r}')
