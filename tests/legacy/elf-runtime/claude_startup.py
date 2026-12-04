#!/usr/bin/env python3
"""Measure Claude Code startup until its terminal accepts and renders input."""

import argparse
import errno
import fcntl
import json
import os
from pathlib import Path
import re
import selectors
import shutil
import statistics
import struct
import subprocess
import tempfile
import termios
import time

from suite import clean_instances, start_instance


TERMINAL_ESCAPE = re.compile(rb'\x1b\[[0-?]*[ -/]*[@-~]|\x1b\][^\x1b\x07]*(?:\x07|\x1b\\)')
PROMPT = '❯'.encode()
INPUT = b'elfrun_input_probe'
GUEST_ENV = {
    'TERM': 'xterm-256color', 'LANG': 'en_US.UTF-8',
    'DISABLE_TELEMETRY': '1', 'DISABLE_AUTOUPDATER': '1',
    'CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC': '1',
    'ANTHROPIC_AUTH_TOKEN': 'elfrun-local-startup-test',
    'ANTHROPIC_BASE_URL': 'http://127.0.0.1:1',
}


class ReadinessError(RuntimeError):
    def __init__(self, message, metrics):
        super().__init__(message)
        self.metrics = metrics


def observed_cpu_seconds(process, supervisor):
    pid = process.pid
    if supervisor is not None:
        jobs = subprocess.run(['/bin/ps', '-axww', '-o', 'pid=,ppid=,comm='],
                              stdout=subprocess.PIPE, text=True, check=True)
        workers = []
        for line in jobs.stdout.splitlines():
            fields = line.split(maxsplit=2)
            if len(fields) != 3:
                continue
            child, parent, command = fields
            if int(parent) == supervisor.pid and Path(command).name == 'ELFRuntimeWorker':
                workers.append(int(child))
        if len(workers) != 1:
            return None
        pid = workers[0]
    result = subprocess.run(['/bin/ps', '-o', 'time=', '-p', str(pid)],
                            stdout=subprocess.PIPE, text=True, check=False)
    if result.returncode or not result.stdout.strip():
        return None
    clock = result.stdout.strip().split('-')
    days = int(clock[0]) if len(clock) > 1 else 0
    elapsed = 0
    for field in clock[-1].split(':'):
        elapsed = 60 * elapsed + float(field)
    return round(86400 * days + elapsed, 4)


def measure(command, directory, environment, timeout, *, cpu_time=False, supervisor=None):
    master, slave = os.openpty()
    try:
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 0, 0))
        with selectors.DefaultSelector() as selector:
            selector.register(master, selectors.EVENT_READ)
            started = time.monotonic()
            process = subprocess.Popen(command, cwd=directory, env=environment, stdin=slave, stdout=slave,
                                       stderr=slave, start_new_session=True)
            os.close(slave)
            slave = -1
            metrics = {}
            output = bytearray()
            input_offset = None
            try:
                while time.monotonic() - started < timeout:
                    if not selector.select(0.1):
                        if process.poll() is not None:
                            break
                        continue
                    try:
                        chunk = os.read(master, 8192)
                    except OSError as error:
                        if error.errno != errno.EIO:
                            raise
                        break
                    if not chunk:
                        break
                    elapsed = round(time.monotonic() - started, 4)
                    metrics.setdefault('first_output_seconds', elapsed)
                    output.extend(chunk)
                    text = TERMINAL_ESCAPE.sub(b'', output)
                    if (input_offset is None and b'Claude Code' in text and PROMPT in text
                            and not termios.tcgetattr(master)[3] & termios.ECHO):
                        input_offset = len(text)
                        metrics['prompt_seconds'] = elapsed
                        # Enter no newline. This verifies rendering without a model request.
                        os.write(master, INPUT)
                    if input_offset is not None and INPUT in text[input_offset:]:
                        metrics['input_rendered_seconds'] = elapsed
                        break
                if 'input_rendered_seconds' not in metrics:
                    terminal_output = TERMINAL_ESCAPE.sub(b'', output)
                    diagnostic = terminal_output.rfind(b'elfrun fault signal=')
                    shadow = terminal_output.rfind(b'elfrun probe execute:')
                    if 0 <= shadow < diagnostic and diagnostic - shadow < 512:
                        diagnostic = shadow
                    tail = terminal_output[diagnostic:] if diagnostic >= 0 else terminal_output[-700:]
                    raise ReadinessError(f'terminal readiness failed after {time.monotonic() - started:.2f}s, '
                                         f'exit={process.poll()}, output={tail[-1500:]!r}', metrics)
                if cpu_time:
                    observed = observed_cpu_seconds(process, supervisor)
                    if observed is None:
                        raise RuntimeError('could not sample CPU time for a unique Claude worker')
                    metrics['observed_cpu_seconds'] = observed
                return metrics
            finally:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
    finally:
        if slave >= 0:
            os.close(slave)
        os.close(master)


def trial(args, mode):
    with tempfile.TemporaryDirectory(prefix='elfrun-claude-startup-', dir='/private/tmp') as temporary:
        directory = Path(temporary)
        home = directory / 'home'
        config_dir = home / '.claude'
        config_dir.mkdir(parents=True)
        workspace = home / 'project'
        workspace.mkdir()
        project = {'hasTrustDialogAccepted': True, 'hasCompletedProjectOnboarding': True}
        config = {'hasCompletedOnboarding': True, 'theme': 'dark',
                  'projects': {str(workspace): project, '/root/project': project}}
        for location in (home / '.claude.json', config_dir / '.claude.json'):
            location.write_text(json.dumps(config))
        environment = {'PATH': os.environ['PATH'], **GUEST_ENV}
        if mode == 'native':
            environment.update(HOME=str(home), CLAUDE_CONFIG_DIR=str(config_dir))
            return measure([args.native], workspace, environment, args.timeout, cpu_time=args.cpu_time)

        executable = home / 'claude'
        try:
            os.link(args.guest, executable)
        except OSError as error:
            if error.errno != errno.EXDEV:
                raise
            shutil.copy2(args.guest, executable)
        if mode == 'aot':
            environment['ELFRUN_FIXED_AOT'] = '1'
        elif mode == 'pack':
            environment['ELFRUN_AOT_PACK'] = str(args.pack)
        supervisors = []
        control = directory / 'control.sock'
        try:
            start_instance(args.launcher, args.rootfs, control, supervisors, home)
            command = [args.launcher, 'run', '--instance', control, '/bin/busybox', 'sh', '-c',
                       'cd /root/project && exec /bin/busybox env "$@" /root/claude', 'startup',
                       *[f'{name}={value}' for name, value in GUEST_ENV.items()]]
            return measure(command, directory, environment, args.timeout,
                           cpu_time=args.cpu_time, supervisor=supervisors[-1][1])
        finally:
            clean_instances(supervisors)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mode', action='append', choices=('native', 'dbt', 'aot', 'pack'), required=True)
    for flag in ('native', 'launcher', 'rootfs', 'guest', 'pack', 'json'):
        parser.add_argument(f'--{flag}', type=lambda path: Path(path).resolve())
    parser.add_argument('--repeat', type=int, default=1)
    parser.add_argument('--timeout', type=float, default=120)
    parser.add_argument('--cpu-time', action='store_true', help='also sample CPU time at first input render')
    args = parser.parse_args()
    if args.repeat < 1 or args.timeout <= 0:
        parser.error('repeat and timeout must be positive')
    if 'native' in args.mode and not args.native:
        parser.error('native mode requires --native with the matching release')
    if any(mode != 'native' for mode in args.mode) and not (args.launcher and args.rootfs and args.guest):
        parser.error('guest modes require --launcher, --rootfs and --guest')
    if 'pack' in args.mode and not (args.pack and args.pack.is_file()):
        parser.error('pack mode requires --pack')

    results = {mode: [] for mode in dict.fromkeys(args.mode)}
    modes = list(results)
    failed = False
    for index in range(args.repeat):
        pivot = index % len(modes)
        for mode in modes[pivot:] + modes[:pivot]:
            try:
                sample = trial(args, mode)
            except (OSError, RuntimeError, subprocess.TimeoutExpired, AssertionError) as error:
                sample = {'error': str(error)}
                if isinstance(error, ReadinessError):
                    sample.update(error.metrics)
                failed = True
            results[mode].append(sample)
            print(mode, json.dumps(sample), flush=True)
    report = {}
    for mode, samples in results.items():
        passed = [sample for sample in samples if 'error' not in sample]
        common = set.intersection(*(set(sample) for sample in passed)) if passed else set()
        medians = {key: statistics.median(sample[key] for sample in passed) for key in sorted(common)}
        report[mode] = {'samples': samples, 'medians': medians}
    if args.json:
        args.json.write_text(json.dumps(report, indent=2) + '\n')
    return int(failed)


if __name__ == '__main__':
    raise SystemExit(main())
