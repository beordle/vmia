#!/usr/bin/env python3
"""Regression tests for the Linux ELF runtime and its host process boundary."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import errno
import hashlib
import json
import mmap
import os
from pathlib import Path, PurePosixPath
import platform
import plistlib
import re
import select
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from backends import (MACHINE_ALIASES, CrossOver, MacosInstance, clean_environment, macos_program, run,
                      run_options, runtime_launcher, windows_run)
from desktop_dns import run_dns_cache
from go_fixtures import GO_ENV, GO_PREEMPT, GO_STRESS, GO_WORKLOADS, fixture_path as go_fixture_path
from provenance import clean_revision, finished_run

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'flaky'))
import flaky  # noqa: E402


ARCHITECTURES = {62: 'x86_64', 183: 'aarch64'}
ABI_CASES = ('loader.musl', 'io.wc', 'io.sha256', 'io.sha256-large')
ELF_JIT_ALIAS = 'rewrite.elf-jit-alias-aarch64'
ELF_JIT_THREADS = 'rewrite.elf-jit-inflight-aarch64'
ELF_JIT_SHADOW = 'rewrite.elf-jit-shadow-aarch64'
ELF_JIT_BATCH = 'rewrite.elf-jit-batch-aarch64'
ELF_JIT_READBACK = 'rewrite.elf-jit-readback-aarch64'
ELF_JIT_RECLAIM = 'rewrite.elf-jit-reclaim-aarch64'
ELF_JIT_CASES = (ELF_JIT_ALIAS, ELF_JIT_THREADS)
FD_EVENTS_CASE = 'fd.epoll-eventfd-aarch64'
SECCOMP_CASE = 'core.seccomp-bpf'
MEMFD_REOPEN_CASE = 'core.memfd-reopen'
X86_FD_EVENTS_CASE = 'fd.epoll-eventfd-x86-64'
VDSO_CASE = 'loader.vdso'
GVISOR_COMMON_CASE = 'gvisor.common'
TCP_HTTP_CASE = 'net.tcp-http'
SOCKS_FIN_CASE = 'net.socks5-connect-fin'
DNS_CACHE_CASE = 'net.dns-cache'
DESKTOP_CHECKPOINT_CASES = {
    'desktop.checkpoint': 'checkpoint',
    'desktop.checkpoint-rollback': 'rollback',
}
UDP_CASE = 'net.udp-arm64'
CLAUDE_INSTALL_CASE = 'app.claude-install-arm64'
INSTANCE_CASE = 'instance.unix'
VFS_INSTALL_CASE = 'vfs.install'
FIXED_ELF_CASE = 'loader.fixed-arm64'
CLAUDE_VERSION_CASE = 'app.claude-version-arm64'
CLAUDE_VERSION = '2.1.334'
CLAUDE_SHA256 = '2d3320f20fbfa7ef690862cab0fa4d64ba87ccef7aab12920bb0028eccdb53ab'
NODE_VERSION_CASE = 'node.version-aarch64'
NODE_EVAL_CASE = 'node.eval-aarch64'
NODE_JITLESS_CASE = 'node.v8-jitless-aarch64'
NODE_JIT_CASE = 'node.v8-jit-aarch64'
NODE_HTTP_CASE = 'node.http-aarch64'
WINDOWS_NODE_HTTP_CASE = 'node.http-x86-64'
NODE_CASES = (NODE_VERSION_CASE, NODE_EVAL_CASE, NODE_JITLESS_CASE, NODE_JIT_CASE, NODE_HTTP_CASE)
WINDOWS_NODE_CASES = ('node.version-x86-64', 'node.eval-x86-64', 'node.v8-jit-x86-64', WINDOWS_NODE_HTTP_CASE)
NODE_HTTP_OUTPUT = b'Linux Node HTTP loopback returned 42\n'
PYTHON_CASES = ('python.eval', 'python.script', 'python.stdlib')
CLI_CASES = ('cli.rg', 'cli.vim', 'cli.tmux-version', 'cli.tmux-session')
RUNTIME_MAC_CASES = (('core.fd-table', SECCOMP_CASE, MEMFD_REOPEN_CASE, 'loader.static-pie', 'isolation.raw-open', 'isolation.inherited-fd')
                     + ELF_JIT_CASES + (ELF_JIT_SHADOW, ELF_JIT_BATCH, ELF_JIT_READBACK, ELF_JIT_RECLAIM, FD_EVENTS_CASE, VDSO_CASE, SOCKS_FIN_CASE))
X86_TLS_CASES = {
    'thread.tls-x86-64': ('single', b'x86-64 TLS preserved\n'),
    'thread.clone-tls-x86-64': ('multi', b'x86-64 thread TLS and join OK\n'),
}
X86_SHARED_CASES = ('loader.static-pie-x86-64', 'process.exec-x86-64', 'memory.red-zone-x86-64',
                    'rewrite.generated-code-x86-64', X86_FD_EVENTS_CASE) + tuple(X86_TLS_CASES)
X86_LINUX_CASES = X86_SHARED_CASES + ('process.fork-x86-64',)
WINDOWS_ISOLATION_CASE = 'isolation.windows-appcontainer'
WINDOWS_SIGNAL_CASE = 'signal.targeted-handler'
WINDOWS_GO_PREEMPT_CASE = 'app.go-preempt-x86-64'
WINDOWS_ENGINE_CASES = X86_SHARED_CASES + (VDSO_CASE, WINDOWS_SIGNAL_CASE)
WINDOWS_CASES = WINDOWS_ENGINE_CASES + (WINDOWS_ISOLATION_CASE,)
WINDOWS_ALPINE_CASES = ABI_CASES + ('loader.interpreter-handle-x86-64', 'thread.pthread-tls-join')
X86_MUSL_PATH = '/lib/ld-musl-x86_64.so.1'
ALPINE_CASES = ('rootfs.release', 'rootfs.shell', 'rootfs.pipe', 'rootfs.fd-exec',
                'rootfs.directory', 'rootfs.exit-status')
ALPINE_MAC_ONLY = ('rootfs.broker-boundary', 'rootfs.missing-interpreter', 'rootfs.mounts')
THREAD_CASES = {
    'thread.pthread-tls-join': ('pthread_tls.c', None, b'pthread TLS and join OK\n'),
    'thread.clone-set-clear-tid': ('clone_tid.c', None, b'clone set and clear TID OK\n'),
    'thread.futex-value-mismatch': ('futex_private.c', 'mismatch', b'futex EAGAIN OK\n'),
    'thread.futex-timeout': ('futex_private.c', 'timeout', b'futex ETIMEDOUT OK\n'),
    'thread.futex-wake-blocked': ('futex_private.c', 'blocked', b'futex woke blocked waiter OK\n'),
    'thread.futex-wait-wake-race': ('futex_private.c', 'race', b'futex wait/wake OK\n'),
    'thread.futex-shared-fork': ('futex_shared.c', None, b'shared futex across fork OK\n'),
    'signal.targeted-pending': ('signal_thread.c', 'pending', b'targeted pending and wait OK\n'),
    'signal.targeted-handler': ('signal_thread.c', 'cpu', b'directed handler rescued busy thread OK\n'),
    'signal.futex-eintr': ('signal_thread.c', 'futex', b'directed signal interrupted futex OK\n'),
}
MUSL_THREAD_CASES = tuple(case for case in THREAD_CASES if case.startswith('thread.'))
ARM64_MUSL_PATH = '/lib/ld-musl-aarch64.so.1'
PAGE_CASES = {
    'memory.subpage-protection': ('subpage', b'protection fault at requested address\n'),
    'memory.revoke-across-threads': ('revoke', b'protection fault at requested address\n'),
    'memory.remap-across-threads': ('remap', b'thread observed replacement mapping\n'),
}
# Seconds for the host's compiler to build a native test: on a machine busy with other jobs it can take
# longer than a case may run, and how fast it is is no result of the case.
COMPILE_TIMEOUT = 300
NATIVE_CASES = ('core.fd-table', SECCOMP_CASE, MEMFD_REOPEN_CASE, 'loader.static-entry', 'loader.static-pie', 'loader.dlopen',
                'memory.shared-alias', VDSO_CASE) + tuple(PAGE_CASES)


@dataclass(frozen=True)
class Fixture:
    binary: Path
    interpreter: Path
    architecture: str
    guest_interpreter: PurePosixPath


def require(condition, message):
    if not condition:
        raise AssertionError(message)


FLAKY_SUITE = 'elf-runtime'


def rerun_failures(args, cases, results, cell):
    """The cases, each again, alone, while it fails, up to flaky.RERUNS more times
    (runtime/refactor/50-flaky.md): the loop over them appends one record per attempt to results,
    which then become one record. Failed every attempt: FAIL. Failed, then passed: a flake, FAIL
    labelled so unless tests/flaky/known.txt registers it for this cell with a signature every
    failed attempt's detail matches, then PASS with the entry named. Every failed attempt is kept."""
    for case in cases:
        first = len(results)
        yield case
        while not args.no_rerun and results[-1]['result'] == 'FAIL' and len(results) - first <= flaky.RERUNS:
            yield case
        if len(results) - first > 1:
            results[first:] = [judge_reruns(args, case, cell, results[first:])]


def judge_reruns(args, case, cell, attempts):
    record = dict(attempts[-1])
    failed = [attempt.get('detail', '') for attempt in attempts if attempt['result'] == 'FAIL']
    record['attempts'] = [{'result': attempt['result'], 'detail': attempt.get('detail', '')} for attempt in attempts]
    passed = attempts[-1]['result'] == 'PASS'
    entry = flaky.lookup(flaky.load(), FLAKY_SUITE, case, cell, failed) if passed else None
    if entry:
        record.update(flaky=entry.where())
        verdict, line = 'flaky-registered', f'flaky, registered at {entry.where()}: failed, then passed on attempt {len(attempts)}'
    elif passed:
        verdict = 'flaky'
        line = (f'flaky (passed on rerun): failed, then passed on attempt {len(attempts)} alone; '
                f'not registered in tests/flaky/known.txt (runtime/refactor/50-flaky.md)')
        record.update(result='FAIL', detail=f'{line}; first failure: {failed[0]}')
    else:
        verdict, line = 'fail', f'failed all {len(attempts)} attempts'
        record.update(detail=f'{line}: {failed[-1]}')
    print(f'{"PASS" if entry else "FAIL"} {case}: {line}', flush=True)
    if args.json:
        directory = args.json.parent / f'{args.json.stem}.flaky'
        logs = []
        for number, attempt in enumerate(attempts, 1):
            if attempt['result'] == 'FAIL':
                logs.append(directory / f'{case}.attempt{number}.log')
                logs[-1].write_text(attempt.get('detail', '') + '\n')
        # The command that runs it alone: this one's arguments without its cases, results and repeats.
        kept, skip = [], False
        for argument in sys.argv[1:]:
            if skip:
                skip = False
            elif argument in ('--case', '--json', '--repeat'):
                skip = True
            elif not argument.startswith(('--case=', '--json=', '--repeat=')) and argument != '--no-rerun':
                kept.append(argument)
        reproduce = ' '.join(['python3', 'tests/elf-runtime/suite.py', *kept, '--case', case, '--repeat', '20', '--no-rerun'])
        with open(directory / flaky.RECORDS, 'a') as records:
            records.write('\t'.join(['case', FLAKY_SUITE, case, cell, verdict,
                                      ','.join(attempt['result'].lower() for attempt in attempts),
                                      f'{entry.path}:{entry.line}' if entry else '',
                                      ' '.join(str(log) for log in logs), reproduce]) + '\n')
    return record


def find_fixture(rootfs):
    binary = rootfs / 'bin/busybox'
    elf = binary.read_bytes()
    header = struct.Struct('<16sHHIQQQIHHHHHH')
    program_header = struct.Struct('<IIQQQQQQ')
    require(len(elf) >= header.size, 'truncated BusyBox ELF header')
    ident, kind, machine, _, _, phoff, _, _, _, phsize, phnum, *_ = header.unpack_from(elf)
    require(ident.startswith(b'\x7fELF\x02\x01') and kind == 3,
            'expected little-endian ELF64 PIE BusyBox')
    require(machine in ARCHITECTURES, f'unsupported ELF machine {machine}')
    require(phsize == program_header.size and phoff + phnum * phsize <= len(elf),
            'invalid program header table')
    interpreters = []
    for index in range(phnum):
        kind, _, offset, _, _, file_size, _, _ = program_header.unpack_from(elf, phoff + index * phsize)
        if kind == 3:
            name = elf[offset:offset + file_size]
            require(1 < file_size == len(name) and name.endswith(b'\0') and b'\0' not in name[:-1],
                    'invalid PT_INTERP')
            interpreters.append(name[:-1].decode('ascii'))
    require(len(interpreters) == 1, 'expected exactly one PT_INTERP')
    guest_path = interpreters[0]
    require(guest_path.startswith('/lib/') and '..' not in guest_path.split('/'),
            f'unsupported interpreter path {guest_path!r}')
    interpreter = (rootfs / guest_path.lstrip('/')).resolve(strict=True)
    require(interpreter.is_relative_to(rootfs), 'interpreter resolves outside rootfs')
    return Fixture(binary, interpreter, ARCHITECTURES[machine], PurePosixPath(guest_path))


def expect(result, code, stdout=None):
    require(result.returncode == code and (stdout is None or result.stdout == stdout),
            f'exit={result.returncode}, stdout={result.stdout[:400]!r}, stderr={result.stderr[:700]!r}')


def check_abi(case, guest, arch):
    if case == 'loader.musl':
        expect(guest(['uname', '-m'], b''), 0, f'{arch}\n'.encode())
    elif case == 'io.wc':
        expect(guest(['wc', '-l'], b'one two\nthree\n'), 0, b'2\n')
    else:
        payload = b'abc' if case == 'io.sha256' else b'abcdef0123456789' * (1 << 20)
        expected = hashlib.sha256(payload).hexdigest().encode() + b'  -\n'
        expect(guest(['sha256sum'], payload), 0, expected)


def check_runtime_isolation(case, launcher, control, probe, control_dir, spawn_control):
    with tempfile.TemporaryDirectory(prefix='elf-runtime-marker-', dir=control_dir) as temporary:
        marker = Path(temporary) / 'host-only.txt'
        marker.write_bytes(b'ELF runtime sandbox regression fixture\n')
        if case == 'isolation.raw-open':
            expect(run([control, marker]), 0, b'')
            confined = sandbox_isolation_control(launcher, control, marker.parent)
            expect(run([confined, marker]), 77, b'')

            result = run(macos_program(launcher, probe, marker))
            expect(result, 128 + signal.SIGILL, b'')
            require(re.fullmatch(rb'vmia: translated ARM64 stopped at 0x[0-9a-f]+ '
                                 rb'\(address 0\): expected Linux SVC\n', result.stderr),
                    f'expected the ARM64 translator to reject the host SVC: {result.stderr!r}')
        else:
            def with_extra_fd(command):
                return ['/bin/sh', '-c', 'exec 9<"$1"; shift; exec "$@"', 'elf-test', marker,
                        *command, 'check', 'fd']

            expect(run(with_extra_fd([control])), 0, b'')
            expect(run(with_extra_fd([spawn_control, control])), 77, b'')
            expect(run(with_extra_fd(macos_program(launcher, probe))), 77, b'')


def check_x86_static(command):
    expect(run([*command, 'ok']), 23, b'static entry ok\n')
    expect(run([*command, 'abi']), 23, b'static entry ok\n')
    expect(run([*command, 'fd']), 23, b'static entry ok\n')
    expect(run([*command, 'bad']), 71, b'')
    argument = 'two words "quoted" 路径 \\'
    expect(run([*command, 'echo', argument]), 23, argument.encode('utf-8'))
    expect(run([*command, 'echo', '']), 23, b'')


def check_x86_red_zone(command):
    result = run(command)
    if 80 <= result.returncode <= 111:
        offset = -128 + ((result.returncode - 80) % 16) * 8
        trap = 'syscall' if result.returncode < 96 else 'FS load'
        raise AssertionError(f'Linux red zone corrupted at RSP{offset:+d} across {trap}')
    expect(result, 0, b'')


def check_x86_generated_code(command):
    result = run(command)
    failures = {75: 'reserve two pages', 76: 'publish RX', 77: 'execute first version', 78: 'restore RW',
                79: 'republish RX', 80: 'execute second version', 81: 'unmap generated code',
                82: 'commit the code page', 83: 'commit the neighboring data page', 84: 'revoke data access',
                85: 'discard the inaccessible page', 86: 'recommit zero-filled data', 87: 'preserve neighboring code'}
    if result.returncode in failures:
        raise AssertionError(f'generated code could not {failures[result.returncode]} (exit={result.returncode})')
    expect(result, 0, b'')


def check_windows_isolation(launcher, control_dir):
    with tempfile.TemporaryDirectory(prefix='elf-runtime-marker-', dir=control_dir) as temporary:
        marker = Path(temporary).resolve() / 'host-only.txt'
        marker.write_bytes(b'Windows AppContainer regression fixture\n')
        direct = run([launcher, '--probe', marker])
        expect(direct, 125, b'')
        require(b'worker requires an AppContainer token' in direct.stderr, direct.stderr)
        expect(run([launcher, '--check-isolation', marker]), 77, b'')


def check_windows_alpine(case, launcher, directory, fixture):
    """A musl program on the Windows launcher: its root is a directory with the program and the
    interpreter it names, as --root takes one."""
    binary = directory / 'pthread_tls_musl_x86_64.elf' if case == 'thread.pthread-tls-join' else fixture.binary
    guest_name = '/pthread_tls_musl_x86_64' if case == 'thread.pthread-tls-join' else '/bin/busybox'
    with tempfile.TemporaryDirectory(prefix='elf-windows-root-') as temporary:
        def root(name, interpreter_path=None, interpreter=None):
            base = Path(temporary) / name
            for path, source in ((guest_name, binary), (interpreter_path, interpreter)):
                if path:
                    target = base / path.lstrip('/')
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(source, target)
            return base

        if case == 'loader.interpreter-handle-x86-64':
            for name, where, interpreter, expected in (
                # PT_INTERP is resolved through the guest's mount table: missing is ENOENT, and an
                # interpreter that is not a shared object is ELIBBAD (or ENOEXEC once mapped).
                ('none', None, None, b'no such file in the guest'),
                ('wrong', '/lib/wrong.so', fixture.interpreter, b'no such file in the guest'),
                ('bad', X86_MUSL_PATH, directory / 'thread_tls_x86_64.elf', b'vmia: c'),
            ):
                result = run([*launcher, 'run', '--root', root(name, where, interpreter), guest_name])
                expect(result, 125, b'')
                require(expected in result.stderr, result.stderr)
        else:
            command = [*launcher, 'run', '--root', root('root', X86_MUSL_PATH, fixture.interpreter), guest_name]
            if case == 'thread.pthread-tls-join':
                expect(run(command), 0, THREAD_CASES[case][2])
            else:
                timeout = 30
                if case == 'io.sha256-large':
                    timeout = 240 if isinstance(launcher[0], CrossOver) else 90
                check_abi(case, lambda arguments, payload: run([*command, *arguments], payload, timeout=timeout),
                          'x86_64')
    return {'fixture_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
            'interpreter_sha256': hashlib.sha256(fixture.interpreter.read_bytes()).hexdigest()}


def check_x86_exec(driver, target, launcher=None):
    with tempfile.TemporaryDirectory(prefix='elf-exec-') as temporary:
        directory = Path(temporary)
        if launcher is None:
            # The Linux fixture resolves its replacement through the guest working directory.
            test_target = directory / 'exec_target_x86_64.elf'
            shutil.copy2(target, test_target)
            expect(run([driver, 'exec'], cwd=directory), 43, b'exec image replaced\n')
            test_target.write_bytes(b'invalid ELF fixture\n')
            expect(run([driver, 'reject'], cwd=directory), 44, b'exec failure preserved image\n')
        else:
            # On the Windows launcher the guest's working directory is its root: a directory with
            # the driver and what it execs.
            for mode, code, stdout in (('exec', 43, b'exec image replaced\n'),
                                       ('reject', 44, b'exec failure preserved image\n')):
                root = directory / mode
                root.mkdir()
                shutil.copy2(driver, root / 'driver')
                if mode == 'exec':
                    shutil.copy2(target, root / 'exec_target_x86_64.elf')
                else:
                    (root / 'exec_target_x86_64.elf').write_bytes(b'invalid ELF fixture\n')
                expect(run([*launcher, 'run', '--root', root, '/driver', mode]), code, stdout)


def check_alpine(case, command, release):
    if case == 'rootfs.release':
        arguments, payload, output, code = ['/bin/cat', '/etc/alpine-release'], b'', release, 0
    elif case == 'rootfs.shell':
        arguments = ['/bin/sh']
        payload = b"/bin/cat /etc/alpine-release; printf '%s\\n' shell-alive\n"
        output, code = release + b'shell-alive\n', 0
    elif case == 'rootfs.pipe':
        arguments = ['/bin/sh', '-c', "printf 'hello\\n' | /usr/bin/wc -c"]
        payload, output, code = b'', b'6\n', 0
    elif case == 'rootfs.fd-exec':
        arguments = ['/bin/sh', '-c', 'exec 3</etc/alpine-release; /bin/cat <&3; /bin/cat <&3']
        payload, output, code = b'', release, 0
    elif case == 'rootfs.directory':
        arguments = ['/bin/sh', '-c',
                     'cd /etc && pwd && /bin/cat alpine-release && '
                     '/bin/ls -1 / | /usr/bin/head -n 4; /bin/ls -1 / | /usr/bin/head -n 4']
        payload, output, code = b'', b'/etc\n' + release + b'bin\ndev\netc\nhome\n' * 2, 0
    else:
        arguments = ['/bin/sh', '-c',
                     '/bin/false; test "$?" -eq 1 || exit 42; /bin/sh -c "exit 37"; exit "$?"']
        payload, output, code = b'', b'', 37
    result = run([*command, *arguments], payload)
    expect(result, code, output)
    require(result.stderr == b'', f'unexpected Alpine stderr: {result.stderr[:700]!r}')


def check_node_jit(command, source, record, jitless_only=False, arch='arm64', timeout=120):
    variants = (('jit', ['--trace-opt']), ('jitless', ['--jitless', '--trace-opt']))
    for mode, flags in variants[-1:] if jitless_only else variants:
        result = run([*command, *flags, '-e', source], timeout=timeout)
        expect(result, 0)
        lines = result.stdout.splitlines()
        prefix = b'ELF NODE V8 '
        reports = [line[len(prefix):] for line in lines if line.startswith(prefix)]
        require(len(reports) == 1, f'{mode}: expected exactly one V8 report')
        report = json.loads(reports[0])
        require(report['platform'] == 'linux' and report['arch'] == arch,
                f'{mode}: expected the Linux {arch} Node binary')
        require(report['checksums'] == [129136126, 3579007866, 3708082297], f'{mode}: wrong checksum')
        completed = [line for line in lines if b'completed' in line and b'JSFunction compute' in line
                     and b'TURBOFAN' in line]
        require(bool(completed) == (mode == 'jit'), f'{mode}: unexpected TurboFan publication: {completed!r}')
        require(report['wasm'] == (42 if mode == 'jit' else None), f'{mode}: unexpected Wasm result')
        samples = report['nanosecondsPerIteration']
        require(len(samples) == 3 and all(sample > 0 for sample in samples), f'{mode}: invalid timing samples')
        record[mode] = {
            'node': report['node'], 'v8': report['v8'], 'checksums': report['checksums'],
            'wasm': report['wasm'], 'turbofan_completions': len(completed),
            'ns_per_iteration': samples, 'median_ns_per_iteration': statistics.median(samples),
        }
    if not jitless_only:
        record['jitless_over_jit'] = record['jitless']['median_ns_per_iteration'] / record['jit']['median_ns_per_iteration']


def check_elf_jit_shadow(command, macos):
    result = run([*command, 'shadow' if macos else 'native'])
    expect(result, 0, b'jit shadow: logical PC, cross-page branch and generations OK\n')
    expect(run([*command, 'revoked']), 139 if macos else -11, b'')
    expect(run([*command, 'map-fixed']), 0, result.stdout)
    expect(run([*command, 'quarantined']), 139 if macos else -11, b'')
    expect(run([*command, 'discarded']), 132 if macos else -4, b'')
    expect(run([*command, 'unmapped']), 139 if macos else -11, b'')
    expect(run([*command, 'parallel-rx' if macos else 'linux-parallel-rx']), 0, result.stdout)
    timings = {}
    for label in ('fast', 'writable', 'collision'):
        words = run_options(command, '--debug', 'shadow-unchecked') if label == 'writable' else command
        started = time.monotonic()
        expect(run([*words, label]), 0, result.stdout)
        timings[label] = {'elapsed_seconds': round(time.monotonic() - started, 6)}
    return {'dispatch_benchmarks': timings}


def check_elf_jit_batch(command, macos, epochs=16, calls=8192):
    metrics = {}
    for mode in ('rx', 'writable', 'watched') if macos else ('rx', 'writable'):
        words = run_options(command, '--debug', 'shadow-unchecked') if mode == 'writable' else command
        started = time.monotonic()
        result = run([*words, 'writable' if mode == 'watched' else mode], timeout=30)
        expect(result, 0, b'batch JIT: overlapping writers, permission transitions and hot calls OK\n')
        metrics[mode] = {'elapsed_seconds': round(time.monotonic() - started, 6)}
    expect(run([*command, 'x']), 139 if macos else -11, b'')
    expect(run([*command, 'adversarial']), 0,
           b'RWX watch: scalar, atomic, cross-page pair/SIMD, host read and generated store OK\n')
    if macos:
        expect(run([*command, 'unannounced']), 0, b'RWX watch: unannounced rewrite OK\n')
        expect(run([*command, 'v']), 139, b'')
    return {'hot_calls': epochs * calls, 'overlapping_write_epochs': epochs, 'publisher_modes': metrics}


def check_elf_jit(case, command, macos):
    if case == ELF_JIT_ALIAS:
        expect(run([*command, 'alias']), 0, b'ELF JIT aliases: 41 -> 42, split store OK\n')
        # Darwin's launcher reports the guest status, Linux terminates by signal.
        expect(run([*command, 'readonly']), 139 if macos else -11, b'')
    else:
        expect(run([*command, 'threaded']), 0, b'ELF JIT threads: in-flight 41, new 42, 600 updates OK\n')


def busybox_root(root, fixture):
    """A root of BusyBox alone, with its interpreter; returns the interpreter's host path."""
    (root / 'bin').mkdir(parents=True)
    shutil.copy2(fixture.binary, root / 'bin/busybox')
    (root / 'bin/cat').symlink_to('/bin/busybox')
    (root / 'bin/sh').symlink_to('/bin/busybox')
    interpreter = root / fixture.guest_interpreter.relative_to('/')
    interpreter.parent.mkdir(parents=True)
    shutil.copy2(fixture.interpreter, interpreter)
    return interpreter


def check_rootfs_mounts(launcher, fixture, control_dir):
    """The mount table as vmia run builds it from its options: a read-only root under an upper
    layer (--upper), two more host directories (-v, one read-only) and a working directory (-w)."""
    with tempfile.TemporaryDirectory(prefix='elf-rootfs-test-', dir=control_dir) as temporary:
        base = Path(temporary)
        root, upper, data, shelf = base / 'rootfs', base / 'upper', base / 'data', base / 'shelf'
        busybox_root(root, fixture)
        (root / 'etc').mkdir()
        (root / 'etc/motd').write_bytes(b'lower\n')
        (root / 'gone').write_bytes(b'lower\n')
        for directory in (upper, data, shelf):
            directory.mkdir()
        (shelf / 'book').write_bytes(b'shelf\n')
        script = ('pwd; echo upper > /etc/motd; cat /etc/motd; rm /gone; test ! -e /gone && echo removed; '
                  'echo here > note; cat /shelf/book; echo no > /shelf/book 2>/dev/null || echo read-only; '
                  'echo tmp > /tmp/x && cat /tmp/x')
        result = run([launcher, 'run', '--root', f'{root}:ro', '--upper', upper, '-v', f'{data}:/data',
                      '-v', f'{shelf}:/shelf:ro', '-w', '/data', '/bin/sh', '-c', script])
        expect(result, 0, b'/data\nupper\nremoved\nshelf\nread-only\ntmp\n')
        require((root / 'etc/motd').read_bytes() == b'lower\n' and (root / 'gone').exists(),
                'the guest changed the read-only lower layer')
        require((upper / 'etc/motd').read_bytes() == b'upper\n', 'the change is not in the upper layer')
        require((data / 'note').read_bytes() == b'here\n', '-w is not the -v directory')
        require((shelf / 'book').read_bytes() == b'shelf\n', 'the guest changed a read-only -v')
        # The upper layer keeps the root's changes for the next run.
        expect(run([launcher, 'run', '--root', f'{root}:ro', '--upper', upper, '/bin/sh', '-c',
                    'cat /etc/motd; test -e /gone || echo still-removed']), 0, b'upper\nstill-removed\n')


def check_rootfs_boundary(case, launcher, fixture, control_dir):
    with tempfile.TemporaryDirectory(prefix='elf-rootfs-test-', dir=control_dir) as temporary:
        base = Path(temporary)
        root = base / 'rootfs'
        interpreter = busybox_root(root, fixture)
        command = [launcher, 'run', '--root', f'{root}:ro']
        if case == 'rootfs.missing-interpreter':
            busybox = [*command, '/bin/busybox', 'true']
            expect(run(busybox), 0, b'')
            interpreter.unlink()
            result = run(busybox)
            expect(result, 125, b'')
            diagnostic = f'vmia: cannot run /bin/busybox: {os.strerror(errno.ENOENT)}\n'
            require(result.stderr == diagnostic.encode(), result.stderr)
            return
        contents = b'rootfs contents\n'
        (root / 'inside').write_bytes(contents)
        (root / 'inside-link').symlink_to('/inside')
        marker = base / 'host-only.txt'
        secret = b'outside the selected rootfs\n'
        marker.write_bytes(secret)
        (root / 'outside-link').symlink_to(marker)
        expect(run([*command, '/bin/cat', '/inside-link']), 0, contents)
        for path in ('/outside-link', '/../../' + str(marker).lstrip('/')):
            result = run([*command, '/bin/cat', path])
            require(result.returncode != 0 and not result.stdout and secret not in result.stderr,
                    f'rootfs escape returned {result!r}')
        expect(run([*command, '/bin/sh', '-c', 'echo changed > /inside']), 1, b'')
        require((root / 'inside').read_bytes() == contents, 'guest changed a read-only file')


def check_tmux_session(command, timeout):
    socket = f'/tmp/vmia-smoke-{uuid.uuid4().hex}.sock'
    command = [*command, '-f', '/dev/null', '-S', socket]
    expect(run([*command, 'new-session', '-d', '-s', 'smoke', 'echo answer=42; exec sleep 120'],
               timeout=timeout), 0)
    try:
        expect(run([*command, 'split-window', '-d', '-t', 'smoke',
                    'echo second=43; exec sleep 120'], timeout=timeout), 0)
        expect(run([*command, 'list-panes', '-t', 'smoke', '-F', '#{pane_index}'], timeout=timeout), 0, b'0\n1\n')
        for index, text in enumerate((b'answer=42', b'second=43')):
            deadline = time.monotonic() + 2
            while True:
                result = run([*command, 'capture-pane', '-p', '-t', f'smoke:0.{index}'], timeout=timeout)
                expect(result, 0)
                if text in result.stdout.splitlines():
                    break
                require(time.monotonic() < deadline, f'tmux pane {index} did not show {text!r}')
                time.sleep(0.05)
    finally:
        expect(run([*command, 'kill-server'], timeout=timeout), 0)
    deadline = time.monotonic() + 2
    while True:
        result = run([*command, 'list-sessions'], timeout=timeout)
        if result.returncode == 1 and not result.stdout and result.stderr == f'no server running on {socket}\n'.encode():
            break
        require(time.monotonic() < deadline,
                f'tmux shutdown was not observed: {result.returncode}, {result.stdout!r}, {result.stderr!r}')
        time.sleep(0.05)


# The first process of a named instance over an Alpine root (MacosInstance), and over a root with
# the instance probe at /probe (instance_unix.c, `hold`).
ALPINE_KEEPER = ('/bin/busybox', 'cat')
PROBE_KEEPER = ('/probe', 'hold', '-')


def run_instance_probe(binary, launcher, *arguments, options=()):
    """`binary` with `arguments`: natively without `launcher`, else at /probe of a root of its own,
    in an instance of its own (which has a writable /tmp and /dev/shm), with more `options` of
    vmia run."""
    if launcher is None:
        return run([binary, *arguments])
    with tempfile.TemporaryDirectory(prefix='vmia-probe-', dir='/private/tmp') as temporary:
        root = Path(temporary) / 'root'
        root.mkdir()
        shutil.copy2(binary, root / 'probe')
        return run([launcher, 'run', *options, '--root', f'{root}:ro', '/probe', *arguments])


def check_socks_fin(binary, launcher):
    def serve(listener):
        connection, _ = listener.accept()
        with connection, connection.makefile('rb') as incoming:
            connection.settimeout(8)
            require(incoming.read(3) == b'\x05\x01\x00', 'unexpected SOCKS5 greeting')
            connection.sendall(b'\x05\x00')
            require(incoming.read(10) == b'\x05\x01\x00\x01\xc0\x00\x02\x0e\x00\x50',
                    'SOCKS5 CONNECT did not target the guest destination')
            connection.sendall(b'\x05\x00\x00\x01' + bytes(6) + b'f')
            connection.shutdown(socket.SHUT_WR)
            require(incoming.read(1) == b'a', 'guest lost the tunnel write side after FIN')

    with socket.socket() as listener, ThreadPoolExecutor(1) as workers:
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        listener.settimeout(12)
        port = listener.getsockname()[1]
        server = workers.submit(serve, listener)
        result = run_instance_probe(binary, launcher, options=('--egress', f'socks5://127.0.0.1:{port}'))
        expect(result, 0, b'SOCKS5 FIN preserves writable readiness and delivers EOF\n')
        server.result()


def check_macos_tmux_session(launcher, root, timeout):
    with MacosInstance(launcher, root, ALPINE_KEEPER) as instance:
        check_tmux_session(instance.command('/usr/bin/tmux'), timeout)


def check_instance(binary, launcher):
    macos = launcher is not None
    with tempfile.TemporaryDirectory(prefix='vmia-instance-', dir='/private/tmp' if macos else None) as temporary:
        base = Path(temporary)
        children, instances = [], []
        socket_path = '/tmp/peer.sock'

        def root(label, contents):
            directory = base / label
            (directory / 'etc').mkdir(parents=True)
            (directory / 'tmp').mkdir()
            (directory / 'etc/alpine-release').write_bytes(contents)
            shutil.copy2(binary, directory / 'probe')
            if not macos:
                return ['chroot', directory, '/probe'], None, directory
            instance = MacosInstance(launcher, directory, PROBE_KEEPER)
            instances.append(instance)
            return instance.command('/probe'), instance, directory

        def start(command, mode):
            child = subprocess.Popen([*command, mode, socket_path], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            children.append(child)
            return child

        def line(child):
            require(select.select([child.stdout], [], [], 10)[0], 'timed out waiting for instance output')
            return child.stdout.readline()

        def wake(child):
            try:
                os.write(child.stdin.fileno(), b'r')
            except BrokenPipeError as error:
                detail = os.read(child.stderr.fileno(), 4096) if select.select([child.stderr], [], [], 0)[0] else b''
                raise AssertionError(f'{child.args[-2]} closed stdin early: {detail!r}') from error

        try:
            first, first_instance, first_root = root('first', b'first root\n')
            second, second_instance, second_root = root('second', b'second root\n')
            server = start(first, 'server')
            require(line(server) == b'ready\n', 'first guest did not open the listener')
            expect(run([*second, 'missing', socket_path]), 0, b'')
            other = start(second, 'server')
            require(line(other) == b'ready\n', 'second guest could not bind the same pathname')
            if macos:
                require(all(not (path / socket_path.lstrip('/')).exists() for path in (first_root, second_root)),
                        'instance modified the rootfs with a host socket')
                shared_file = '/dev/shm/instance-file'
                expect(run([*first, 'mw', shared_file]), 0, b'')
                expect(run([*first, 'mr', shared_file]), 0, b'')
                expect(run([*second, 'ma', shared_file]), 0, b'')
            expect(run([*first, 'client', socket_path]), 0, b'first root\n')
            expect(run([*second, 'client', socket_path]), 0, b'second root\n')
            require(server.wait(timeout=10) == 0 and other.wait(timeout=10) == 0, 'guest server failed')
            expect(run([*first, 'unlink', socket_path]), 0, b'')
            expect(run([*first, 'missing', socket_path]), 0, b'')
            expect(run([*second, 'pair', socket_path]), 0, b'')
            rights = start(first, 'sr')
            require(line(rights) == b'ready\n', 'SCM_RIGHTS server did not open its listener')
            expect(run([*first, 'cr', socket_path]), 0, b'irst root\n')
            require(rights.wait(timeout=10) == 0, 'SCM_RIGHTS server failed')
            expect(run([*(first if macos else [binary]), 'tty', socket_path]), 0, b'')
            expect(run([*(first if macos else [binary]), 'job', socket_path]), 0, b'')
            expect(run([*first, 'sg', socket_path]), 0, b'')
            waiter = start(first, 'poll')
            require(line(waiter) == b'ready\n', 'ppoll readiness and timeout checks failed')
            wake(waiter)
            require(waiter.wait(timeout=10) == 0, 'ppoll did not wake on guest stdin')

            descendant = start(first, 'fork')
            require(descendant.wait(timeout=10) == 37, 'worker leader status was lost')
            wake(descendant)
            require(line(descendant) == b'first root\n', 'descendant lost the rootfs broker')
            require(line(descendant) == b'', 'descendant did not exit')
            if macos:
                survivor = start(first, 'fhold')
                require(survivor.wait(timeout=10) == 37, 'second worker leader status was lost')
                wake(survivor)
                require(line(survivor) == b'first root\n', 'surviving descendant did not reach its wait')
                first_instance.stop()
                require(line(survivor) == b'' and not (first_instance.state / 'run' / first_instance.name).exists(),
                        'instance left a descendant or control socket')
                # A different instance still admits requests after its neighbor has stopped.
                expect(run([*second, 'pair', socket_path]), 0, b'')
                second_instance.stop()
        finally:
            for instance in instances:
                instance.close()
            for child in children:
                if child.poll() is None:
                    child.kill()
                    child.wait(timeout=5)
                child.stdin.close()
                child.stdout.close()
                child.stderr.close()


def check_vfs_publication(command):
    children = []

    def start(mode, line):
        process = subprocess.Popen([*command, mode], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE)
        children.append(process)
        require(select.select([process.stdout], [], [], 10)[0], f'{mode} timed out waiting for readiness')
        actual = process.stdout.readline()
        if actual != line:
            detail = process.stderr.read() if process.poll() is not None or not actual else b''
            raise AssertionError(f'{mode} readiness was {actual!r}, stderr={detail!r}')
        return process

    def finish(process, expected):
        output, errors = process.communicate(input=b'g', timeout=10)
        expect(subprocess.CompletedProcess(process.args, process.returncode, output, errors), 0, expected)

    try:
        writer = start('publish', b'staged\n')
        reader = start('observe', b'observing\n')
        finish(writer, b'')
        finish(reader, b'installed ELF is running\n')
    finally:
        for child in children:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=5)
            child.stdin.close()
            child.stdout.close()
            child.stderr.close()


def check_vfs_install(binary, launcher, fixture):
    with tempfile.TemporaryDirectory(prefix='vmia-vfs-', dir='/private/tmp') as temporary:
        base = Path(temporary)
        root, home = base / 'rootfs', base / 'home'
        root.mkdir()
        home.mkdir()
        (root / 'readonly').mkdir()
        marker = root / 'readonly/marker'
        marker.write_bytes(b'base')
        (root / 'lib').mkdir()
        shutil.copy2(fixture.interpreter, root / 'lib' / fixture.interpreter.name)
        shutil.copy2(binary, root / 'probe')
        with MacosInstance(launcher, root, PROBE_KEEPER, home=home) as instance:
            check_vfs_publication(instance.command('/probe'))
            require((home / 'versions/current').read_bytes() == binary.read_bytes(),
                    'published file differs from source ELF')
            require(marker.read_bytes() == b'base' and not (root / 'readonly/new').exists(),
                    'guest modified the read-only rootfs')
            require(not (root / 'tmp').exists() and not (root / 'root').exists(),
                    'guest mount data leaked into rootfs')
            instance.stop()

        with MacosInstance(launcher, root, PROBE_KEEPER, home=home) as instance:
            expect(run(instance.command('/probe', 'restarted')), 0, b'installed ELF is running\n')
            expect(run(instance.command('/root/claude', 'payload')), 0, b'installed ELF is running\n')
            instance.stop()


def file_sha256(path):
    with path.open('rb') as image:
        return hashlib.file_digest(image, 'sha256').hexdigest()


def check_fixed_binary(path):
    with path.open('rb') as image:
        header = image.read(64)
    require(len(header) == 64 and header[:7] == b'\x7fELF\x02\x01\x01' and
            struct.unpack_from('<HH', header, 16) == (2, 183), 'expected AArch64 ET_EXEC')


def check_worker_sandbox(launcher):
    bundle = launcher.parent / 'ELFRuntimeWorker.app'
    expect(run(['/usr/bin/codesign', '--verify', '--strict', bundle]), 0)
    signature = run(['/usr/bin/codesign', '-d', '--entitlements', '-', '--xml', bundle])
    expect(signature, 0)
    entitlements = plistlib.loads(signature.stdout)
    require(entitlements.get('com.apple.security.app-sandbox') is True, 'worker requires App Sandbox')
    require(not entitlements.get('com.apple.security.cs.disable-executable-page-protection') and
            not entitlements.get('com.apple.security.cs.disable-library-validation'),
            'worker changed hardened runtime protections')
    return signature.stdout


def sandbox_isolation_control(launcher, control, directory):
    entitlements = directory / 'entitlements.plist'
    entitlements.write_bytes(check_worker_sandbox(launcher))

    # Launch a native control with the same App Sandbox entitlements as the worker.
    name = 'IsolationControl'
    bundle = directory / f'{name}.app'
    executable = bundle / 'Contents' / 'MacOS' / name
    executable.parent.mkdir(parents=True)
    worker_info = launcher.parent / 'ELFRuntimeWorker.app' / 'Contents' / 'Info.plist'
    info = plistlib.loads(worker_info.read_bytes())
    info.update(CFBundleIdentifier=info['CFBundleIdentifier'] + '.isolation-control',
                CFBundleExecutable=name, CFBundleName=name)
    (bundle / 'Contents' / 'Info.plist').write_bytes(plistlib.dumps(info))
    shutil.copy2(control, executable)
    expect(run(['/usr/bin/codesign', '--force', '--sign', '-', '--options', 'runtime',
                '--entitlements', entitlements, bundle]), 0)
    return executable


def check_claude_version(binary, interpreter, launcher):
    with tempfile.TemporaryDirectory(prefix='vmia-claude-', dir='/private/tmp' if launcher else None) as temporary:
        root = Path(temporary)
        (root / 'lib').mkdir()
        shutil.copy2(interpreter, root / ARM64_MUSL_PATH.lstrip('/'))
        shutil.copy2(binary, root / 'claude')
        command = [launcher, 'run', '--root', f'{root}:ro'] if launcher else ['chroot', root]
        start = time.monotonic()
        result = run([*command, '/claude', '--version'], timeout=120)
        expect(result, 0, f'{CLAUDE_VERSION} (Claude Code)\n'.encode())
        require(not result.stderr, f'Claude --version wrote to stderr: {result.stderr[:500]!r}')
        return {'elapsed_seconds': round(time.monotonic() - start, 3)}


def check_claude_install(launcher, rootfs, resolver):
    with tempfile.TemporaryDirectory(prefix='vmia-claude-install-', dir='/private/tmp') as temporary:
        root, home = [Path(temporary) / name for name in ('rootfs', 'home')]
        shutil.copytree(rootfs, root, symlinks=True)
        home.mkdir()
        guest_resolver = root / 'etc/resolv.conf'
        guest_resolver.unlink(missing_ok=True)
        shutil.copyfile(resolver, guest_resolver)
        start = time.monotonic()
        with MacosInstance(launcher, root, ALPINE_KEEPER, home=home) as instance:
            command = instance.command()
            curl = [*command, '/usr/bin/curl', '-fsSL', '--connect-timeout', '20']
            dns = run([*command, '/bin/busybox', 'nslookup', 'downloads.claude.ai'], timeout=25)
            expect(dns, 0)
            require(b'Name:' in dns.stdout and b'downloads.claude.ai' in dns.stdout, 'guest DNS returned no answer')
            expect(run([*curl, '-o', '/root/install.sh', 'https://claude.ai/install.sh'], timeout=90), 0)
            installer = home / 'install.sh'
            require(installer.stat().st_size > 0, 'empty installer')
            result = run([*command, '/bin/bash', '/root/install.sh', 'latest'], timeout=600)
            expect(result, 0)
            require(b'successfully installed' in result.stdout, 'installer did not report success')
            link = home / '.local/bin/claude'
            require(link.is_symlink(), 'installer did not create a launcher link')
            target = PurePosixPath(os.readlink(link))
            require(target.is_absolute() and target.parts[:-1] == ('/', 'root', '.local', 'share', 'claude', 'versions'),
                    f'unexpected launcher target {target}')
            version = target.name
            require(re.fullmatch(r'\d+\.\d+\.\d+(?:-[a-zA-Z0-9.-]+)?', version), 'invalid installed version')
            binary = home.joinpath(*target.parts[2:])
            check_fixed_binary(binary)
            digest = file_sha256(binary)
            endpoint = f'https://downloads.claude.ai/claude-code-releases/{version}/manifest.json'
            manifest = run([*curl, endpoint], timeout=90)
            expect(manifest, 0)
            platform_release = json.loads(manifest.stdout)['platforms']['linux-arm64-musl']
            require(digest == platform_release['checksum'] and binary.stat().st_size == platform_release['size'],
                    'installed ELF differs from the official release manifest')
            instance.stop()
        with MacosInstance(launcher, root, ALPINE_KEEPER, home=home) as instance:
            result = run(instance.command('/root/.local/bin/claude', '--version'), timeout=60)
            expect(result, 0, f'{version} (Claude Code)\n'.encode())
            require(not result.stderr, f'Claude --version wrote to stderr: {result.stderr[:500]!r}')
            return {'version': version, 'fixture_sha256': digest, 'installer_sha256': file_sha256(installer),
                    'installed_bytes': platform_release['size'], 'sandbox': 'App Sandbox',
                    'elapsed_seconds': round(time.monotonic() - start, 3)}


def execute(args, cases, fixture, host_arch, worker=None):
    results = []
    built = {}
    sources = Path(__file__).resolve().parent / 'fixtures'
    windows = []
    if args.backend == 'windows-runtime':
        if args.crossover_wine:
            windows = [CrossOver(args.crossover_wine, args.crossover_bottle,
                                 args.windows_dir / 'vmia-engine-test.exe')]
        else:
            windows = [args.windows_dir / 'vmia.exe']

    def rootfs_program(name, pack, record):
        executable = f'/usr/bin/{name}'
        binary = args.rootfs / executable.lstrip('/')
        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
        if args.backend == 'windows-runtime':
            # The pack is the root file system the program and its interpreter came from.
            return [*windows, 'run', '--root', args.windows_dir / pack, executable]
        if args.backend == 'macos-runtime':
            return [worker, 'run', '--root', f'{args.rootfs}:ro', executable]
        return ['chroot', args.rootfs, executable]

    def guest(arguments, payload):
        if args.backend == 'macos-runtime':
            return run([worker, 'run', '--root', f'{args.rootfs}:ro', '/bin/busybox', *arguments], payload)
        return run([fixture.interpreter, fixture.binary, *arguments], payload)

    with tempfile.TemporaryDirectory(prefix='elf-thread-fixtures-') as temporary:
        thread_root = None
        if args.backend == 'macos-runtime' and args.thread_fixtures:
            thread_root = Path(temporary) / 'musl-root'
            (thread_root / 'lib').mkdir(parents=True)
            shutil.copy2(fixture.interpreter, thread_root / ARM64_MUSL_PATH.lstrip('/'))
            for source in {THREAD_CASES[case][0] for case in cases if case in MUSL_THREAD_CASES}:
                name = f'{Path(source).stem}.elf'
                shutil.copy2(args.thread_fixtures / name, thread_root / name)

        def compile_fixture(source, *flags, output=None):
            key = ('native', source, flags, output)
            if key not in built:
                binary = Path(temporary) / (output or Path(source).stem)
                expect(run([args.cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            sources / source, *flags, '-o', binary], timeout=COMPILE_TIMEOUT), 0)
                built[key] = binary
            return built[key]

        def cross_compile_pie(source, fixed=False, defines=(), link_flags=()):
            key = ('cross-elf', source, fixed, defines, link_flags)
            if key not in built:
                obj = Path(temporary) / Path(source).with_suffix('.o')
                if defines:
                    obj = obj.with_stem('-'.join((obj.stem, *defines)))
                if link_flags:
                    obj = obj.with_stem(obj.stem + '-relocs')
                binary = obj.with_suffix('.elf')
                flags = [f'-D{name}' for name in defines]
                if source.endswith('.c'):
                    flags += ['-ffreestanding', '-ffixed-x18', '-fno-stack-protector', '-fPIE', '-O2']
                expect(run(['xcrun', 'clang', '--target=aarch64-linux-gnu', *flags, '-c', sources / source,
                            '-o', obj]), 0)
                sysroot = run(['rustc', '--print', 'sysroot'])
                expect(sysroot, 0)
                lld = Path(os.fsdecode(sysroot.stdout).strip()) / 'lib/rustlib/aarch64-apple-darwin/bin/rust-lld'
                placement = ['--image-base=0x200000'] if fixed else ['-pie', '--no-dynamic-linker']
                expect(run([lld, '-flavor', 'gnu', *placement, *link_flags, '-z', 'max-page-size=16384',
                            obj, '-o', binary]), 0)
                built[key] = binary
            return built[key]

        # A failed case runs again alone (rerun_failures); its records, with every suite.py run's
        # (flaky.py report), go beside the results.
        cell = f'{args.backend}-{host_arch}'
        if args.json:
            directory = args.json.parent / f'{args.json.stem}.flaky'
            directory.mkdir(parents=True, exist_ok=True)
            (directory / flaky.RECORDS).write_text(f'ran\t{FLAKY_SUITE}\t{cell}\n')
        for trial in range(1, args.repeat + 1):
            for case in rerun_failures(args, cases, results, cell):
                record = {'case': case, 'trial': trial, 'result': 'PASS'}
                try:
                    if case == 'core.fd-table':
                        runtime = args.runtime_dir
                        darwin = sys.platform == 'darwin'
                        host = 'host-darwin' if darwin else 'host-linux'
                        define = '-D_DARWIN_C_SOURCE' if darwin else '-D_GNU_SOURCE'
                        strip = '-Wl,-dead_strip' if darwin else '-Wl,--gc-sections'
                        manifest = run(['sh', '-ec', '. "$1/tools/sources.sh"; runtime_sources "$1" fd-table-test "$2"',
                                        'fd-table-sources', runtime, host])
                        expect(manifest, 0)
                        unit = Path(__file__).resolve().parents[1] / 'core/test_fd_table.c'
                        binary = compile_fixture(unit, '-I', runtime, '-I', runtime / 'core',
                                                 '-I', runtime / 'host/posix', define, '-pthread',
                                                 '-ffunction-sections', '-fdata-sections', strip,
                                                 *os.fsdecode(manifest.stdout).splitlines())
                        expect(run([binary]), 0, b'')
                    elif case == MEMFD_REOPEN_CASE:
                        binary = cross_compile_pie('memfd_reopen.c') if worker else compile_fixture(
                            'memfd_reopen.c', '-nostdlib', '-ffreestanding', '-fno-stack-protector',
                            '-fPIE', '-pie', '-Wl,--no-dynamic-linker')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run_instance_probe(binary, worker), 0,
                               b'memfd reopen: access, offsets, mmap seals and SCM_RIGHTS OK\n')
                    elif case == SECCOMP_CASE:
                        binary = cross_compile_pie('seccomp_filter.c') if worker else compile_fixture(
                            'seccomp_filter.c', '-nostdlib', '-ffreestanding', '-fno-stack-protector',
                            '-fPIE', '-pie', '-Wl,--no-dynamic-linker')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = macos_program(worker, binary) if worker else [binary]
                        expect(run(command), 0,
                               b'seccomp: allow, errno, SIGSYS, TSYNC, stacking and fork inheritance OK\n')
                    elif case == FD_EVENTS_CASE:
                        source = 'fd_events.c'
                        if args.fd_events_elf:
                            binary = args.fd_events_elf
                        elif args.backend == 'macos-runtime':
                            binary = cross_compile_pie(source)
                        else:
                            binary = compile_fixture(source, '-nostdlib', '-ffreestanding', '-ffixed-x18',
                                                     '-fno-stack-protector', '-fPIE', '-pie',
                                                     '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = macos_program(worker, binary) if args.backend == 'macos-runtime' else [binary]
                        expect(run(command), 0, b'epoll/eventfd: wake, timeout, pipes and FD reuse OK\n')
                    elif case == X86_FD_EVENTS_CASE:
                        if windows:
                            binary = args.windows_dir / 'fd_events_x86_64.elf'
                            command = windows_run(windows, binary)
                        else:
                            binary = compile_fixture('fd_events.c', '-nostdlib', '-ffreestanding',
                                                     '-fno-stack-protector', '-fPIE', '-pie',
                                                     '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run(command), 0, b'epoll/eventfd: wake, timeout, pipes and FD reuse OK\n')
                    elif case == VDSO_CASE:
                        if windows:
                            binary = args.windows_dir / 'vdso_x86_64.elf'
                            command = windows_run(windows, binary)
                        elif args.backend == 'macos-runtime':
                            binary = args.vdso_elf or cross_compile_pie('vdso.c')
                            command = macos_program(worker, binary)
                        else:
                            binary = args.vdso_elf or compile_fixture(
                                'vdso.c', '-nostdlib', '-ffreestanding', '-fno-stack-protector', '-fPIE', '-pie',
                                '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run(command), 0, b'vDSO versioned clocks and syscall parity OK\n')
                    elif case == UDP_CASE:
                        binary = args.udp_elf
                        if not binary:
                            binary = (cross_compile_pie('udp_aarch64.c') if worker else compile_fixture(
                                'udp_aarch64.c', '-nostdlib', '-ffreestanding', '-fno-stack-protector',
                                '-fPIE', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384'))
                        command = macos_program(worker, binary) if worker else [binary]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run(command), 0, b'UDP IPv4/IPv6 datagrams OK\n')
                    elif case == CLAUDE_INSTALL_CASE:
                        record.update(check_claude_install(worker, args.rootfs, args.dns_config))
                    elif case == SOCKS_FIN_CASE:
                        binary = cross_compile_pie('tcp_http.c', defines=('SOCKS_FIN_PROBE',))
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        check_socks_fin(binary, worker)
                    elif case == TCP_HTTP_CASE:
                        if windows:
                            binary = args.windows_dir / 'tcp_http_x86_64.elf'
                            command = windows_run(windows, binary)
                        elif args.backend == 'macos-runtime':
                            binary = args.tcp_elf or cross_compile_pie('tcp_http.c')
                            command = macos_program(worker, binary)
                        else:
                            binary = args.tcp_elf or compile_fixture(
                                'tcp_http.c', '-nostdlib', '-ffreestanding', '-fno-stack-protector', '-fPIE', '-pie',
                                '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run(command), 0, b'TCP HTTP over IPv4 and IPv6, epoll and half-close OK\n')
                    elif case == INSTANCE_CASE:
                        binary = args.instance_elf or (cross_compile_pie('instance_unix.c') if worker else compile_fixture(
                            'instance_unix.c', '-nostdlib', '-ffreestanding', '-fno-stack-protector', '-fPIE', '-pie',
                            '-Wl,--no-dynamic-linker,-z,max-page-size=16384'))
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        check_instance(binary, worker)
                    elif case == FIXED_ELF_CASE:
                        macos = args.backend == 'macos-runtime'
                        if args.fixed_elf:
                            binary = args.fixed_elf
                        elif macos:
                            binary = cross_compile_pie('fixed_exec_aarch64.S', fixed=True)
                        else:
                            binary = compile_fixture('fixed_exec_aarch64.S', '-nostdlib', '-no-pie',
                                                     '-Wl,-Ttext-segment=0x200000,-z,max-page-size=16384')
                        check_fixed_binary(binary)
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = macos_program(worker, binary) if macos else [binary]
                        expect(run(command, b'Z'), 0, b'fixed ELF kept its guest addresses\n')
                        stats = run_options(command, '--debug', 'shadow-stats')
                        budget = run([*stats, 'thread-budget'])
                        expect(budget, 0, b'')
                        folded = re.search(rb'translated folded_branches=(\d+)', budget.stderr)
                        if folded:
                            record['folded_branches'] = int(folded[1])
                            require(record['folded_branches'] > 0, 'the thread fixture did not fold a branch')
                        for mode in ('protection', 'boundary', 'noexec', 'xpage-noexec'):
                            protected = run([*stats, mode])
                            expect(protected, 139 if macos else -11, None if mode == 'protection' else b'')
                            if mode == 'protection':
                                require(len(protected.stdout) == 8, 'missing expected guest fault PC')
                            if macos:
                                require(b'vmia: translated ARM64 stopped' in protected.stderr,
                                        f'{mode} must fault in the guest translator')
                                if mode == 'protection':
                                    guest_pc, = struct.unpack('<Q', protected.stdout)
                                    require(f'vmia: translated ARM64 stopped at {guest_pc:#x} '.encode()
                                            in protected.stderr, 'the store fault must restore its exact guest PC')
                            if mode == 'protection' and folded:
                                protection_folds = re.search(rb'translated folded_branches=(\d+)', protected.stderr)
                                require(protection_folds and int(protection_folds[1]) > 0,
                                        'the protection fixture did not fold its branch before faulting')
                        expect(run([*stats, 'lookup-page']), 0, b'')
                        stores = run([*stats, 'stores'])
                        expect(stores, 0, b'')
                        invalidation = re.search(rb'translated RWX writes=(\d+) invalidated_blocks=(\d+)',
                                                 stores.stderr)
                        if invalidation:
                            writes, blocks = map(int, invalidation.groups())
                            require(writes > 0 and blocks > 0, 'rewriting cached RWX code must invalidate a block')
                            record.update(rwx_write_checks=writes, invalidated_blocks=blocks)
                        pairs = run([*stats, 'good-pair'])
                        expect(pairs, 0, b'')
                        pair_stats = re.search(rb'translated GPR pairs loads=(\d+) stores=(\d+) '
                                               rb'slow_loads=(\d+) slow_stores=(\d+)', pairs.stderr)
                        if pair_stats:
                            loads, paired_stores, slow_loads, slow_stores = map(int, pair_stats.groups())
                            require(loads > 0 and paired_stores > 0 and
                                    2 <= slow_loads < 16 and 2 <= slow_stores < 16,
                                    'warm same-page pairs must hit, while unaligned and crossing pairs must miss')
                            record.update(pair_loads=loads, pair_stores=paired_stores,
                                          slow_pair_loads=slow_loads, slow_pair_stores=slow_stores)
                        for mode in ('jump-load-fault', 'kill-store-fault'):
                            fault = run([*stats, mode])
                            expect(fault, 139 if macos else -11)
                            require(len(fault.stdout) == 16, f'{mode} did not report the pair PC and fault address')
                            if macos:
                                pc, address = struct.unpack('<QQ', fault.stdout)
                                location = f'vmia: translated ARM64 stopped at {pc:#x} (address {address:#x})'
                                require(location.encode() in fault.stderr,
                                        f'{mode} must restore the pair instruction PC and fault on the second access')
                        pair_rwx = run([*stats, 'vm-pair-rwx'])
                        expect(pair_rwx, 0, b'')
                        if invalidation:
                            pair_invalidation = re.search(rb'translated RWX writes=(\d+) invalidated_blocks=(\d+)',
                                                          pair_rwx.stderr)
                            require(pair_invalidation, 'missing counts for writes through the executable mapping')
                            pair_writes, pair_blocks = map(int, pair_invalidation.groups())
                            require(pair_writes >= 2 and pair_blocks > 0,
                                    'the pair must check both writes and invalidate cached code')
                            record.update(pair_rwx_write_checks=pair_writes, pair_invalidated_blocks=pair_blocks)
                        if macos:
                            expect(run([*command, 'raw-svc']), 132, b'')
                            record['sandbox'] = 'App Sandbox'
                    elif case == CLAUDE_VERSION_CASE:
                        binary = args.claude_elf
                        check_fixed_binary(binary)
                        digest = file_sha256(binary)
                        require(digest == CLAUDE_SHA256, 'expected the official Claude Code 2.1.334 ARM64 musl ELF')
                        record.update(fixture_sha256=digest, version=CLAUDE_VERSION)
                        if worker:
                            record['sandbox'] = 'App Sandbox'
                        record.update(check_claude_version(binary, fixture.interpreter, worker))
                    elif case == VFS_INSTALL_CASE:
                        record['fixture_sha256'] = hashlib.sha256(args.vfs_elf.read_bytes()).hexdigest()
                        check_vfs_install(args.vfs_elf, worker, fixture)
                    elif case == GVISOR_COMMON_CASE:
                        manifest = json.loads((sources.parent / 'gvisor/common.json').read_text())
                        wanted = {name for names in manifest['files'].values() for name in names}
                        binary = args.gvisor_elf
                        data = binary.read_bytes()
                        require(data[:6] == b'\x7fELF\x02\x01' and len(data) >= 64, 'expected a Linux ELF64 test binary')
                        architecture = ARCHITECTURES.get(struct.unpack_from('<H', data, 18)[0])
                        expected_arch = 'x86_64' if windows else host_arch
                        require(architecture == expected_arch, f'gVisor ELF is {architecture}, expected {expected_arch}')
                        record.update(fixture_sha256=hashlib.sha256(data).hexdigest(), guest_arch=architecture,
                                      gvisor_revision=manifest['revision'])
                        command = [binary]
                        if windows:
                            command = windows_run(windows, binary)
                        elif args.backend == 'macos-runtime':
                            command = macos_program(worker, binary)
                        result = run([*command, '--gtest_color=no'], timeout=180)
                        output = result.stdout.decode('utf-8', errors='replace')
                        passed = re.findall(r'^\[       OK \] (\S+)', output, re.M)
                        failed = set(re.findall(r'^\[  FAILED  \] (\S+\.\S+)', output, re.M))
                        skipped = set(re.findall(r'^\[  SKIPPED \] (\S+\.\S+)', output, re.M))
                        record.update(tests=passed, failed_tests=sorted(failed), skipped_tests=sorted(skipped))
                        require(result.returncode == 0,
                                f'exit={result.returncode}, stdout={result.stdout[-2400:]!r}, stderr={result.stderr[-700:]!r}')
                        require(set(passed) == wanted and len(passed) == len(wanted),
                                f'gVisor passed cases mismatch: expected {len(wanted)}, observed {len(passed)}, '
                                f'names differing: {sorted(set(passed) ^ wanted)}')
                    elif case in PYTHON_CASES:
                        timeout = 300 if args.backend == 'windows-runtime' else 120
                        command = rootfs_program('python3', 'python-rootfs.bin', record)
                        if case == 'python.eval':
                            expect(run([*command, '-c', 'print(40+2)'], timeout=timeout), 0, b'42\n')
                        elif case == 'python.script':
                            scripts = sorted((args.rootfs / 'usr/lib').glob('python3.*/json/tool.py'))
                            require(len(scripts) == 1, 'expected one stock json/tool.py in the Python rootfs')
                            script = '/' + scripts[0].relative_to(args.rootfs).as_posix()
                            expect(run([*command, script, '--indent', '0'], b'{"answer":42}\n', timeout=timeout),
                                   0, b'{\n"answer": 42\n}\n')
                        else:
                            expect(run([*command, '-'], (sources / 'python_stdlib.py').read_bytes(), timeout=timeout),
                                   0, b'{"answer": 42}\n')
                    elif case in CLI_CASES:
                        name = case.split('.', 1)[1].split('-', 1)[0]
                        command = rootfs_program(name, 'cli-rootfs.bin', record)
                        timeout = 180 if args.backend == 'windows-runtime' else 30
                        if case == 'cli.rg':
                            expect(run([*command, '--threads', '2', '-n', '-g', 'alpine-release',
                                        r'^3\.', '/etc'], timeout=timeout), 0, b'/etc/alpine-release:1:3.21.3\n')
                            expect(run([*command, '--mmap', '-n', '-P', r'(?<=^)3\.21',
                                        '/etc/alpine-release'], timeout=timeout), 0, b'1:3.21.3\n')
                            expect(run([*command, 'no-such-release', '/etc/alpine-release'], timeout=timeout), 1, b'')
                        elif case == 'cli.vim':
                            expect(run([*command, '-Nu', 'NONE', '-i', 'NONE', '-n', '-es', '/etc/alpine-release',
                                        '-c', 's/.*/answer=42/', '-c', '%print', '-c', 'qa!'], timeout=timeout),
                                   0, b'answer=42\n')
                        elif case == 'cli.tmux-version':
                            expect(run([*command, '-V'], timeout=timeout), 0, b'tmux 3.5a\n')
                        elif args.backend == 'macos-runtime':
                            check_macos_tmux_session(worker, args.rootfs, timeout)
                        else:
                            check_tmux_session(command, timeout)
                    elif case in NODE_CASES:
                        binary = args.rootfs / 'usr/bin/node'
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = ([worker, 'run', '--root', f'{args.rootfs}:ro'] if args.backend == 'macos-runtime'
                                   else ['chroot', args.rootfs])
                        command.append('/usr/bin/node')
                        if case == NODE_VERSION_CASE:
                            expect(run([*command, '--version']), 0, b'v22.23.5\n')
                        elif case == NODE_EVAL_CASE:
                            expect(run([*command, '-p', '40+2']), 0, b'42\n')
                        elif case == NODE_HTTP_CASE:
                            expect(run([*command, '-e', (sources / 'node_http.cjs').read_text()], timeout=120),
                                   0, NODE_HTTP_OUTPUT)
                        else:
                            jitless_only = case == NODE_JITLESS_CASE
                            if jitless_only:
                                expect(run([*command, '--jitless', '-p', '40+2']), 0, b'42\n')
                            check_node_jit(command, (sources / 'node_v8_jit.cjs').read_text(), record, jitless_only)
                    elif case in WINDOWS_NODE_CASES:
                        binary = args.rootfs / 'usr/bin/node'
                        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
                        require(digest == '450418725e4129ba7b7d9cef72fd4f2dcfc5302c4a12af67f3a08832a0aeb7c1',
                                'expected the stock Alpine x86-64 Node.js 22.23.5 ELF')
                        record['fixture_sha256'] = digest
                        command = [*windows, 'run', '--root', args.windows_dir / 'node-rootfs.bin', '/usr/bin/node']
                        if case == WINDOWS_NODE_CASES[0]:
                            expect(run([*command, '--version'], timeout=120), 0, b'v22.23.5\n')
                        elif case == WINDOWS_NODE_CASES[1]:
                            expect(run([*command, '-p', '40+2'], timeout=480), 0, b'42\n')
                        elif case == WINDOWS_NODE_HTTP_CASE:
                            expect(run([*command, '-e', (sources / 'node_http.cjs').read_text()], timeout=480),
                                   0, NODE_HTTP_OUTPUT)
                        else:
                            check_node_jit(command, (sources / 'node_v8_jit.cjs').read_text(), record,
                                           arch='x64', timeout=480)
                    elif case == ELF_JIT_SHADOW:
                        source = 'jit_shadow_aarch64.S'
                        macos = args.backend == 'macos-runtime'
                        binary = cross_compile_pie(source) if macos else compile_fixture(
                            source, '-nostdlib', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = macos_program(worker, binary) if macos else [binary]
                        record.update(check_elf_jit_shadow(command, macos))
                    elif case == ELF_JIT_READBACK:
                        source = 'jit_publish_batch_aarch64.c'
                        macos = args.backend == 'macos-runtime'
                        binary = cross_compile_pie(source) if macos else compile_fixture(
                            source, '-ffreestanding', '-ffixed-x18', '-fno-stack-protector', '-mno-outline-atomics', '-fPIE',
                            '-nostdlib', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        precise = run_instance_probe(binary, worker if macos else None, 'precise',
                                                     options=('--debug', 'shadow-stats'))
                        expect(precise, 0, b'JIT reads: hot ordinary buffers, exact RWX and shared alias updates OK\n')
                        if macos:
                            counts = re.findall(rb'indirect_misses=(\d+)', precise.stderr)
                            # Cold entries and 32 rewrites of one shared page. The other backing
                            # offset and ordinary I/O must not contribute misses in the loop.
                            require(counts and max(map(int, counts)) < 52,
                                    'read/writeback evicted unrelated cached JIT code')
                            record['indirect_misses'] = max(map(int, counts))
                    elif case == ELF_JIT_BATCH:
                        source = 'jit_publish_batch_aarch64.c'
                        macos = args.backend == 'macos-runtime'
                        binary = cross_compile_pie(source) if macos else compile_fixture(
                            source, '-ffreestanding', '-ffixed-x18', '-fno-stack-protector', '-mno-outline-atomics', '-fPIE',
                            '-nostdlib', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = macos_program(worker, binary) if macos else [binary]
                        record.update(check_elf_jit_batch(command, macos))
                        growth_defines = ('BATCH_EPOCHS=400', 'BATCH_CALLS=64')
                        growth = cross_compile_pie(source, defines=growth_defines) if macos else compile_fixture(
                            source, '-ffreestanding', '-ffixed-x18', '-fno-stack-protector', '-mno-outline-atomics',
                            '-fPIE', '-nostdlib', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384',
                            *[f'-D{value}' for value in growth_defines], output='batch-growth')
                        growth_command = macos_program(worker, growth) if macos else [growth]
                        record['cache_growth'] = check_elf_jit_batch(growth_command, macos, epochs=400, calls=64)
                        if macos:
                            distant = cross_compile_pie(source, defines=('BATCH_FAR_BSS',))
                            record['large_bss'] = check_elf_jit_batch(macos_program(worker, distant), True)['publisher_modes']
                    elif case == ELF_JIT_RECLAIM:
                        binary = cross_compile_pie('jit_publish_batch_aarch64.c')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        reclaimed = run(macos_program(worker, binary, 'gc', options=('--debug', 'shadow-stats')),
                                        timeout=30)
                        expect(reclaimed, 0, b'JIT reclaim: rewrites and a running translation OK\n')
                        counts = re.findall(rb'reclaimed JIT banks=(\d+)', reclaimed.stderr)
                        require(counts and max(map(int, counts)) >= 2,
                                'JIT banks must be reclaimed while another guest thread keeps running')
                        record['reclaimed_banks'] = max(map(int, counts))
                        regions = run(macos_program(worker, binary, 'split'))
                        expect(regions, 0, b'JIT regions: fallthrough and whole-page write watch OK\n')
                    elif case in ELF_JIT_CASES:
                        source = 'jit_alias_aarch64.S'
                        if host_arch != 'aarch64':
                            record.update(result='SKIP', detail='ELF JIT fixture requires AArch64')
                        else:
                            if args.backend == 'macos-runtime':
                                binary = cross_compile_pie(source)
                                command = macos_program(worker, binary)
                            else:
                                binary = compile_fixture(source, '-nostdlib', '-pie',
                                                         '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                                command = [binary]
                            record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                            check_elf_jit(case, command, args.backend == 'macos-runtime')
                    elif args.backend == 'windows-runtime' and case in WINDOWS_ALPINE_CASES:
                        record.update(check_windows_alpine(case, windows, args.windows_dir, fixture))
                    elif case in ABI_CASES:
                        check_abi(case, guest, fixture.architecture)
                    elif case in ALPINE_CASES:
                        command = ([worker, 'run', '--root', f'{args.rootfs}:ro'] if args.backend == 'macos-runtime'
                                   else ['chroot', args.rootfs])
                        check_alpine(case, command, (args.rootfs / 'etc/alpine-release').read_bytes())
                    elif case == 'rootfs.mounts':
                        check_rootfs_mounts(worker, fixture, args.control_dir)
                    elif case in ALPINE_MAC_ONLY:
                        check_rootfs_boundary(case, worker, fixture, args.control_dir)
                    elif case in ('loader.static-pie-x86-64', 'process.exec-x86-64'):
                        if args.backend == 'windows-runtime':
                            binary = args.windows_dir / 'static_entry_x86_64.elf'
                            command = windows_run(windows, binary)
                        elif args.static_x86_elf:
                            binary = args.static_x86_elf
                            command = [binary]
                        else:
                            binary = compile_fixture('static_entry_x86_64.S', '-nostdlib', '-pie',
                                                     '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        if case == 'loader.static-pie-x86-64':
                            check_x86_static(command)
                        else:
                            name = 'exec_target_x86_64'
                            if args.backend == 'windows-runtime' or args.static_x86_elf:
                                target = binary.with_name(f'{name}.elf')
                            else:
                                target = compile_fixture(f'{name}.S', '-nostdlib', '-pie',
                                                         '-Wl,--no-dynamic-linker,-z,max-page-size=4096',
                                                         output=f'{name}.elf')
                            record['replacement_sha256'] = hashlib.sha256(target.read_bytes()).hexdigest()
                            launcher = windows if args.backend == 'windows-runtime' else None
                            check_x86_exec(binary, target, launcher)
                    elif case == 'process.fork-x86-64':
                        binary = compile_fixture('fork_x86_64.S', '-nostdlib', '-pie',
                                                 '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                        input_file = Path(temporary) / 'fork-offset.txt'
                        input_file.write_bytes(b'AB')
                        expect(run([binary, input_file], cwd=temporary), 45, b'fork state preserved\n')
                    elif case in ('memory.red-zone-x86-64', 'rewrite.generated-code-x86-64'):
                        name = ('red_zone_x86_64' if case == 'memory.red-zone-x86-64' else 'generated_code_x86_64')
                        if args.backend == 'windows-runtime':
                            binary = args.windows_dir / f'{name}.elf'
                            command = windows_run(windows, binary)
                        else:
                            binary = compile_fixture(f'{name}.S', '-nostdlib', '-pie',
                                                     '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        check = check_x86_red_zone if case == 'memory.red-zone-x86-64' else check_x86_generated_code
                        check(command)
                    elif case in X86_TLS_CASES:
                        mode, stdout = X86_TLS_CASES[case]
                        if args.backend == 'windows-runtime':
                            binary = args.windows_dir / 'thread_tls_x86_64.elf'
                            command = [*windows_run(windows, binary), mode]
                        else:
                            binary = compile_fixture('thread_tls_x86_64.S', '-nostdlib', '-pie',
                                                     '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary, mode]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run(command), 46, stdout)
                    elif case == 'isolation.windows-appcontainer':
                        check_windows_isolation(args.windows_dir / 'vmia.exe', args.control_dir or Path.home())
                    elif case in GO_WORKLOADS or case == WINDOWS_GO_PREEMPT_CASE:
                        go_case = GO_PREEMPT if case == WINDOWS_GO_PREEMPT_CASE else case
                        architecture = 'x86_64' if windows else host_arch
                        binary = go_fixture_path(args.go_fixtures or args.windows_dir, go_case, architecture)
                        workload = GO_WORKLOADS[go_case]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        if windows:
                            command = windows_run(windows, binary, options=[
                                word for name, value in GO_ENV.items() for word in ('-e', f'{name}={value}')])
                        else:
                            command = macos_program(worker, binary) if worker else [binary]
                        started = time.monotonic()
                        result = run(command, environment=clean_environment(**GO_ENV), timeout=workload.timeout)
                        record['elapsed_seconds'] = round(time.monotonic() - started, 3)
                        expect(result, 0, workload.stdout)
                    elif case in THREAD_CASES:
                        source, mode, stdout = THREAD_CASES[case]
                        arguments = [] if mode is None else [mode]
                        if windows and case == WINDOWS_SIGNAL_CASE:
                            binary = args.windows_dir / 'signal_thread_x86_64.elf'
                            record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                            expect(run([*windows_run(windows, binary), *arguments]), 0, stdout)
                        elif args.thread_fixtures:
                            name = Path(source).stem
                            binary = args.thread_fixtures / f'{name}.elf'
                            record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                            if thread_root:
                                command = [worker, 'run', '--root', f'{thread_root}:ro', f'/{binary.name}', *arguments]
                                expect(run(command), 0, stdout)
                            else:
                                expect(run([fixture.interpreter, binary, *arguments]), 0, stdout)
                        else:
                            binary = compile_fixture(source, '-pthread')
                            expect(run([binary, *arguments]), 0, stdout)
                    elif case in ('loader.static-entry', 'loader.static-pie'):
                        if host_arch != 'aarch64':
                            record.update(result='SKIP', detail='static entry fixture requires AArch64')
                        else:
                            source = 'static_entry_aarch64.S'
                            if case == 'loader.static-entry':
                                binary = compile_fixture(source, '-nostdlib', '-static',
                                                         '-no-pie', '-Wl,-z,max-page-size=16384')
                            elif args.static_elf:
                                binary = args.static_elf
                            elif args.backend == 'macos-runtime':
                                binary = cross_compile_pie(source)
                            else:
                                binary = compile_fixture(source, '-nostdlib', '-pie',
                                                         '-Wl,--no-dynamic-linker,-z,max-page-size=16384',
                                                         output='static_pie.elf')
                            record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                            command = macos_program(worker, binary) if args.backend == 'macos-runtime' else [binary]
                            expect(run([*command, 'ok']), 23, b'static entry ok\n')
                            expect(run([*command, 'bad']), 71, b'')
                    elif case == 'loader.dlopen':
                        library = compile_fixture('dlopen_library.c', '-fPIC', '-shared', output='libfixture.so')
                        binary = compile_fixture('dlopen_main.c', '-D_GNU_SOURCE', '-ldl')
                        expect(run([binary, library]), 0, b'dlopen: 41 42\n')
                    elif case == 'memory.shared-alias':
                        binary = compile_fixture('mmap_alias.c')
                        expect(run([binary], cwd=temporary), 0, b'mmap: shared=42 private=99\n')
                    elif case in PAGE_CASES:
                        if case == 'memory.subpage-protection' and mmap.PAGESIZE != 4096:
                            record.update(result='SKIP', detail='Linux reference requires 4 KiB pages')
                        else:
                            mode, stdout = PAGE_CASES[case]
                            binary = compile_fixture('memory_permissions.c', '-pthread')
                            expect(run([binary, mode]), 0, stdout)
                    elif args.backend == 'macos-runtime':
                        source = 'raw_darwin_aarch64.S'
                        probe = cross_compile_pie(source)
                        control = compile_fixture(source, output='raw-darwin-control')
                        spawn_control = None
                        if case == 'isolation.inherited-fd':
                            darwin_host = args.runtime_dir / 'host/darwin'
                            spawn_control = compile_fixture('darwin_spawn_control.c', '-I', darwin_host,
                                                            darwin_host / 'process.c')
                        check_runtime_isolation(case, worker, control, probe, args.control_dir, spawn_control)
                    else:
                        raise AssertionError(f'{case} has no runner on {args.backend}')
                except (AssertionError, OSError, json.JSONDecodeError, subprocess.TimeoutExpired) as error:
                    record.update(result='FAIL', detail=str(error))
                detail = ' ' + record['detail'] if 'detail' in record else ''
                print(f"{record['result']} {case} [{trial}/{args.repeat}]{detail}", flush=True)
                results.append(record)
    return results


def run_desktop_checkpoint(args, mode, directory, environment):
    gui_tests = Path(__file__).resolve().parents[1] / 'gui/e2e'
    desktop_tool = directory / 'desktop-input'
    if not desktop_tool.is_file():
        subprocess.run(['xcrun', 'swiftc', gui_tests / 'desktop.swift', '-o', desktop_tool],
                       check=True, capture_output=True, timeout=60, env=environment)
    with tempfile.TemporaryDirectory(prefix=f'{mode}-', dir=directory) as temporary:
        result = subprocess.run([sys.executable, gui_tests / 'udev_camera_checkpoint.py',
                                 args.desktop_checkpoint_bundle, args.desktop_checkpoint_fixture,
                                 Path(temporary) / 'result', '--desktop-tool', desktop_tool, '--mode', mode],
                                check=True, capture_output=True, text=True, timeout=180, env=environment)
    summary = result.stdout.rstrip().rsplit('\n', 1)[-1]
    require(summary.startswith('PASS: '), f'desktop checkpoint ran without a pass summary: {result.stdout[-1000:]}')
    return {'detail': summary.removeprefix('PASS: ')}


def execute_desktop(args, crossover, cases):
    launcher = CrossOver(args.crossover_wine, args.crossover_bottle, args.desktop_vmia) if crossover else None
    environment = clean_environment(**({'WINEDEBUG': '-all'} if crossover else {}))
    results = []
    with tempfile.TemporaryDirectory(prefix='vmia-desktop-') as temporary:
        for trial in range(1, args.repeat + 1):
            for case in cases:
                record = {'case': case, 'trial': trial, 'result': 'PASS'}
                try:
                    if case == DNS_CACHE_CASE:
                        record.update(run_dns_cache(args.desktop_vmia, args.desktop_rootfs, launcher, environment))
                    else:
                        record.update(run_desktop_checkpoint(args, DESKTOP_CHECKPOINT_CASES[case],
                                                             Path(temporary), environment))
                except subprocess.CalledProcessError as error:
                    output = error.stderr or error.stdout or ''
                    if isinstance(output, bytes):
                        output = output.decode(errors='replace')
                    record.update(result='FAIL', detail=f'{error}: {output[-5000:]}')
                except (AssertionError, OSError, ValueError, subprocess.TimeoutExpired) as error:
                    record.update(result='FAIL', detail=str(error))
                print(f"{record['result']} {case} [{trial}/{args.repeat}] {record.get('detail', '')}".rstrip(), flush=True)
                results.append(record)
    return results


def main():
    if '--suite' in sys.argv[1:] or any(arg.startswith('--suite=') for arg in sys.argv[1:]):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'external'))
        import matrix
        return matrix.main(sys.argv[1:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--backend', choices=('macos-runtime', 'windows-runtime', 'linux-native', 'desktop-runtime'))
    parser.add_argument('--rootfs', type=lambda path: Path(path).resolve())
    parser.add_argument('--control-dir', type=lambda path: Path(path).resolve())
    parser.add_argument('--thread-fixtures', type=lambda path: Path(path).resolve(),
                        help='use matching prebuilt musl thread ELF files on both backends')
    parser.add_argument('--runtime-dir', type=lambda path: Path(path).resolve(),
                        default=Path(__file__).resolve().parents[2] / 'runtime')
    parser.add_argument('--static-elf', type=lambda path: Path(path).resolve(),
                        help='reuse a prebuilt loader.static-pie ELF')
    parser.add_argument('--static-x86-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the exact x86-64 Windows fixture on native Linux')
    parser.add_argument('--fd-events-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the same AArch64 epoll and eventfd ELF on macOS and Linux')
    parser.add_argument('--vdso-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the same prebuilt vDSO test ELF on macOS and Linux')
    parser.add_argument('--udp-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the same AArch64 UDP test ELF')
    parser.add_argument('--dns-config', type=lambda path: Path(path).resolve(), default=Path('/etc/resolv.conf'),
                        help='resolver configuration copied into the disposable installation rootfs')
    parser.add_argument('--tcp-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the same prebuilt TCP test ELF on macOS and Linux')
    parser.add_argument('--instance-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the same prebuilt Unix socket ELF on macOS and Linux')
    parser.add_argument('--fixed-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the exact fixed-address ARM64 fixture')
    parser.add_argument('--claude-elf', type=lambda path: Path(path).resolve(),
                        help='official Linux ARM64 musl Claude Code ELF')
    parser.add_argument('--vfs-elf', type=lambda path: Path(path).resolve(),
                        help='prebuilt Alpine AArch64 vfs_install.c executable')
    parser.add_argument('--gvisor-elf', type=lambda path: Path(path).resolve(),
                        help='prebuilt gVisor common-suite ELF for the selected backend')
    parser.add_argument('--windows-dir', type=lambda path: Path(path).resolve(),
                        help='directory with vmia.exe and its matching x86-64 smoke ELF')
    parser.add_argument('--desktop-vmia', type=lambda path: Path(path).resolve(),
                        help='standalone desktop VMIA built with DoH support')
    parser.add_argument('--desktop-rootfs', type=lambda path: Path(path).resolve(),
                        help='ARM64 Alpine rootfs tar for the macOS standalone desktop VMIA')
    parser.add_argument('--desktop-checkpoint-bundle', type=lambda path: Path(path).resolve(),
                        help='signed VMIA.app with the shared Darwin worker, Qt Wayland and eudev')
    parser.add_argument('--desktop-checkpoint-fixture', type=lambda path: Path(path).resolve(),
                        help='Alpine ARM64 executable built from the archived udev_camera_qt.cpp fixture (legacy-archive tag)')
    parser.add_argument('--go-fixtures', type=lambda path: Path(path).resolve(),
                        help='static PIE Go ELFs from go_fixtures.py, shared by all backends')
    parser.add_argument('--crossover-wine', type=lambda path: Path(path).resolve(),
                        help='run the Windows engine test executable with this CrossOver Wine binary')
    parser.add_argument('--crossover-bottle', help='CrossOver bottle name or absolute path')
    parser.add_argument('--linux-chroot', action='store_true',
                        help='run Alpine rootfs cases using native Linux chroot with --rootfs')
    parser.add_argument('--case', action='append',
                        choices=(ABI_CASES + NATIVE_CASES + tuple(THREAD_CASES)
                                 + ('isolation.raw-open', 'isolation.inherited-fd') + ALPINE_CASES + ALPINE_MAC_ONLY
                                 + X86_LINUX_CASES + ELF_JIT_CASES
                                 + (ELF_JIT_SHADOW, ELF_JIT_BATCH, ELF_JIT_READBACK, ELF_JIT_RECLAIM,
                                    FIXED_ELF_CASE, CLAUDE_VERSION_CASE)
                                 + NODE_CASES + WINDOWS_NODE_CASES + PYTHON_CASES + CLI_CASES
                                 + (FD_EVENTS_CASE, TCP_HTTP_CASE, SOCKS_FIN_CASE, DNS_CACHE_CASE, *DESKTOP_CHECKPOINT_CASES,
                                    UDP_CASE, INSTANCE_CASE, VFS_INSTALL_CASE, GVISOR_COMMON_CASE, WINDOWS_ISOLATION_CASE,
                                    *GO_WORKLOADS, WINDOWS_GO_PREEMPT_CASE,
                                    CLAUDE_INSTALL_CASE,
                                    'loader.interpreter-handle-x86-64')))
    parser.add_argument('--cc', default='cc', help='native compiler executable')
    parser.add_argument('--list', action='store_true', help='show backend coverage')
    parser.add_argument('--repeat', type=int, default=1)
    parser.add_argument('--no-rerun', action='store_true',
                        help='a failed case is not run again alone (runtime/refactor/50-flaky.md)')
    parser.add_argument('--json', type=Path, help='write results to this path')
    args = parser.parse_args()
    if args.list:
        print(f'{TCP_HTTP_CASE}\tlinux-native, macos-runtime, windows-runtime')
        print(f'{SOCKS_FIN_CASE}\tmacos-runtime (AArch64)')
        print(f'{DNS_CACHE_CASE}\tdesktop-runtime (macOS, Linux VMIA worker, Windows x64 via CrossOver)')
        for case in DESKTOP_CHECKPOINT_CASES:
            print(f'{case}\tdesktop-runtime (Apple Silicon macOS with a graphical session)')
        print(f'{UDP_CASE}\tlinux-native, macos-runtime (AArch64)')
        print(f'{CLAUDE_INSTALL_CASE}\tmacos-runtime (live HTTPS, Alpine install-tools rootfs)')
        print(f'{INSTANCE_CASE}\tmacos-runtime, linux-native (with chroot permission)')
        print(f'{VFS_INSTALL_CASE}\tmacos-runtime (with --rootfs and --vfs-elf)')
        print(f'{FIXED_ELF_CASE}\tmacos-runtime, linux-native (AArch64)')
        print(f'{CLAUDE_VERSION_CASE}\tmacos-runtime, linux-native (with --linux-chroot)')
        print(f'{GVISOR_COMMON_CASE}\tlinux-native, macos-runtime, windows-runtime (with --gvisor-elf)')
        for case in ABI_CASES:
            print(f'{case}\tmacos-runtime, windows-runtime, linux-native (with rootfs)')
        print('isolation.raw-open\tmacos-runtime')
        for case in NATIVE_CASES:
            backend = 'linux-native'
            if case == VDSO_CASE:
                backend += ', macos-runtime, windows-runtime'
            if case in ('loader.static-entry', 'loader.static-pie'):
                backend += ' (AArch64)'
            if case in ('loader.static-pie', 'core.fd-table'):
                backend += ', macos-runtime'
            print(f'{case}\t{backend}')
        print('isolation.inherited-fd\tmacos-runtime')
        print(f'{ELF_JIT_ALIAS}\tmacos-runtime, linux-native (AArch64)')
        print(f'{ELF_JIT_THREADS}\tmacos-runtime (AArch64)')
        print(f'{ELF_JIT_SHADOW}\tmacos-runtime, linux-native (AArch64)')
        print(f'{ELF_JIT_BATCH}\tmacos-runtime, linux-native (AArch64)')
        print(f'{ELF_JIT_READBACK}\tmacos-runtime, linux-native (AArch64)')
        print(f'{ELF_JIT_RECLAIM}\tmacos-runtime (AArch64)')
        print(f'{FD_EVENTS_CASE}\tmacos-runtime, linux-native (AArch64)')
        for case in NODE_CASES:
            print(f'{case}\tmacos-runtime, linux-native (opt-in, AArch64 Node rootfs)')
        for case in PYTHON_CASES:
            print(f'{case}\tmacos-runtime, windows-runtime, linux-native (opt-in, Alpine python3 rootfs)')
        for case in CLI_CASES:
            print(f'{case}\tmacos-runtime, windows-runtime, linux-native (opt-in, Alpine CLI rootfs)')
        for case in THREAD_CASES:
            windows = ''
            if case == 'thread.pthread-tls-join':
                windows = ', windows-runtime (with rootfs)'
            elif case == WINDOWS_SIGNAL_CASE:
                windows = ', windows-runtime (x86-64)'
            macos = ', macos-runtime (prebuilt musl fixtures)' if case in MUSL_THREAD_CASES else ''
            print(f'{case}\tlinux-native{macos}{windows}')
        for case in ALPINE_CASES:
            print(f'{case}\tmacos-runtime (with rootfs), linux-native (with chroot)')
        for case in ALPINE_MAC_ONLY:
            print(f'{case}\tmacos-runtime (with rootfs)')
        for case in X86_SHARED_CASES:
            print(f'{case}\twindows-runtime, linux-native (x86-64)')
        print('process.fork-x86-64\tlinux-native (x86-64)')
        print('isolation.windows-appcontainer\twindows-runtime')
        for case in GO_WORKLOADS:
            print(f'{case}\tlinux-native, macos-runtime, windows-runtime (with --go-fixtures)')
        print(f'{WINDOWS_GO_PREEMPT_CASE}\twindows-runtime (alias for {GO_PREEMPT})')
        print('loader.interpreter-handle-x86-64\twindows-runtime (with rootfs)')
        for case in WINDOWS_NODE_CASES:
            print(f'{case}\twindows-runtime (with --nodejs build and x86-64 rootfs)')
        return 0
    if not args.backend:
        parser.error('select --backend or --list')
    desktop = args.backend == 'desktop-runtime'
    desktop_cases = {DNS_CACHE_CASE, *DESKTOP_CHECKPOINT_CASES}
    if desktop_cases.intersection(args.case or ()) and not desktop:
        parser.error('desktop cases require --backend desktop-runtime')
    if VFS_INSTALL_CASE in (args.case or ()) and (
            args.backend != 'macos-runtime' or not args.rootfs or not args.vfs_elf):
        parser.error('vfs.install requires macos-runtime with --rootfs and --vfs-elf')
    if args.repeat < 1:
        parser.error('--repeat must be at least 1')
    if args.thread_fixtures and not args.rootfs:
        parser.error('--thread-fixtures requires the matching musl --rootfs')
    if args.linux_chroot and (args.backend != 'linux-native' or not args.rootfs):
        parser.error('--linux-chroot requires linux-native and --rootfs')
    host_arch = MACHINE_ALIASES.get(platform.machine(), platform.machine())
    go_selected = set(args.case or ()) & GO_WORKLOADS.keys()
    if go_selected and not args.go_fixtures and args.backend != 'windows-runtime':
        parser.error('the selected Go cases require --go-fixtures')
    if go_selected and args.backend == 'linux-native' and host_arch not in ('aarch64', 'x86_64'):
        parser.error('the selected Go cases require AArch64 or x86-64 Linux')
    install_selected = CLAUDE_INSTALL_CASE in (args.case or ())
    if install_selected and (args.backend != 'macos-runtime' or not args.rootfs):
        parser.error('app.claude-install-arm64 requires macos-runtime with --rootfs')
    if UDP_CASE in (args.case or ()) and args.backend not in ('macos-runtime', 'linux-native'):
        parser.error('net.udp-arm64 requires macos-runtime or linux-native')
    fixed_selected = bool(set(args.case or ()) & {FIXED_ELF_CASE, CLAUDE_VERSION_CASE, CLAUDE_INSTALL_CASE})
    if fixed_selected and (host_arch != 'aarch64' or args.backend not in ('macos-runtime', 'linux-native')):
        parser.error('fixed ARM64 cases require linux-native or macos-runtime on AArch64')
    if CLAUDE_VERSION_CASE in (args.case or ()) and (
            not args.claude_elf or not args.rootfs or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('app.claude-version-arm64 requires --claude-elf and --rootfs (with --linux-chroot on Linux)')
    if set(args.case or ()) & {FD_EVENTS_CASE, ELF_JIT_SHADOW, ELF_JIT_BATCH, ELF_JIT_READBACK, UDP_CASE} and host_arch != 'aarch64':
        parser.error('the selected FD or JIT shadow fixture requires AArch64')
    node_selected = any(case in NODE_CASES for case in (args.case or ()))
    python_selected = any(case in PYTHON_CASES for case in (args.case or ()))
    cli_selected = any(case in CLI_CASES for case in (args.case or ()))
    crossover = bool(args.crossover_wine)
    if (crossover != bool(args.crossover_bottle) or
            (crossover and (args.backend not in ('windows-runtime', 'desktop-runtime') or sys.platform != 'darwin'))):
        parser.error('supply both CrossOver options with windows-runtime or desktop-runtime on macOS')
    if set(args.case or ()) & set(WINDOWS_NODE_CASES) and (args.backend != 'windows-runtime' or not args.rootfs):
        parser.error('Windows Node cases require windows-runtime and an x86-64 --rootfs with Node')
    if GVISOR_COMMON_CASE in (args.case or ()) and not args.gvisor_elf:
        parser.error('gvisor.common requires --gvisor-elf on Linux or a runtime worker')
    if node_selected and (host_arch != 'aarch64' or not args.rootfs
                          or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('Node cases require an AArch64 --rootfs with Node and --linux-chroot on Linux')
    if python_selected and (not args.rootfs or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('Python cases require an Alpine --rootfs with python3 and --linux-chroot on Linux')
    if cli_selected and (not args.rootfs or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('CLI cases require an Alpine --rootfs with ripgrep, Vim and tmux and --linux-chroot on Linux')
    if desktop:
        cases = args.case
        if not cases:
            cases = [DNS_CACHE_CASE] if args.desktop_vmia or not args.desktop_checkpoint_bundle else []
            if args.desktop_checkpoint_bundle:
                cases.extend(DESKTOP_CHECKPOINT_CASES)
        checkpoint_selected = bool(DESKTOP_CHECKPOINT_CASES.keys() & set(cases))
        if set(cases) - desktop_cases:
            parser.error('select desktop cases listed for --backend desktop-runtime')
        if DNS_CACHE_CASE in cases:
            if not args.desktop_vmia or not args.desktop_vmia.is_file():
                parser.error('net.dns-cache requires --desktop-vmia')
            if sys.platform == 'darwin' and not crossover and (not args.desktop_rootfs or not args.desktop_rootfs.is_file()):
                parser.error('net.dns-cache on macOS requires an ARM64 Alpine tar passed as --desktop-rootfs')
        if sys.platform == 'darwin' and host_arch == 'aarch64':
            desktop_platform = 'windows-crossover' if crossover else 'macos-arm64'
        elif sys.platform.startswith('linux') and host_arch in ('aarch64', 'x86_64'):
            desktop_platform = f'linux-worker-{host_arch}'
        else:
            parser.error('desktop-runtime requires Linux, Apple Silicon macOS, or Windows x64 via CrossOver')
        if checkpoint_selected:
            if desktop_platform != 'macos-arm64':
                parser.error('desktop checkpoint cases require native Apple Silicon macOS')
            if not args.desktop_checkpoint_bundle or not (args.desktop_checkpoint_bundle / 'Contents/MacOS/vmia').is_file():
                parser.error('desktop checkpoint cases require a signed VMIA.app via --desktop-checkpoint-bundle')
            if not args.desktop_checkpoint_fixture or not args.desktop_checkpoint_fixture.is_file():
                parser.error('desktop checkpoint cases require --desktop-checkpoint-fixture')
    elif args.backend == 'macos-runtime':
        alpine = ABI_CASES + ALPINE_CASES + ALPINE_MAC_ONLY if args.rootfs else ()
        available = RUNTIME_MAC_CASES + alpine + (MUSL_THREAD_CASES if args.thread_fixtures else ())
        cases = args.case or available
        choices = (available + NODE_CASES + PYTHON_CASES + CLI_CASES + tuple(GO_WORKLOADS)
                   + (GVISOR_COMMON_CASE, TCP_HTTP_CASE, INSTANCE_CASE, VFS_INSTALL_CASE,
                      FIXED_ELF_CASE, CLAUDE_VERSION_CASE, CLAUDE_INSTALL_CASE, UDP_CASE))
        if set(cases) - set(choices):
            parser.error('the selected fixtures are unavailable on macos-runtime')
        if set(cases) & set(('isolation.raw-open', 'isolation.inherited-fd') + ALPINE_MAC_ONLY) and not args.control_dir:
            parser.error('macos-runtime isolation tests require --control-dir')
    elif args.backend == 'windows-runtime':
        available = (WINDOWS_ENGINE_CASES if crossover else WINDOWS_CASES) + (
            WINDOWS_ALPINE_CASES if args.rootfs else ())
        cases = args.case or available
        if (set(cases) - set(available + WINDOWS_NODE_CASES + PYTHON_CASES + CLI_CASES
                            + (GVISOR_COMMON_CASE, TCP_HTTP_CASE, WINDOWS_GO_PREEMPT_CASE, *GO_WORKLOADS))
                or not args.windows_dir):
            parser.error('select Windows cases and supply --windows-dir')
    else:
        runtime_only = (ALPINE_MAC_ONLY
                        + ('isolation.raw-open', 'isolation.inherited-fd', WINDOWS_ISOLATION_CASE, 'loader.interpreter-handle-x86-64',
                           ELF_JIT_THREADS, ELF_JIT_RECLAIM, WINDOWS_GO_PREEMPT_CASE, SOCKS_FIN_CASE))
        if set(args.case or ()) & set(runtime_only):
            parser.error('the selected tests require a macOS or Windows runtime backend')
        if set(X86_LINUX_CASES) & set(args.case or ()) and host_arch != 'x86_64':
            parser.error('the selected fixtures require native x86-64 Linux')
        if not args.linux_chroot and set(args.case or ()) & set(ALPINE_CASES):
            parser.error('Alpine Linux rootfs cases require --linux-chroot')
        cases = args.case or ((ABI_CASES if args.rootfs else ()) + NATIVE_CASES + tuple(THREAD_CASES)
                              + (ALPINE_CASES if args.linux_chroot else ())
                              + ((ELF_JIT_ALIAS, ELF_JIT_SHADOW, ELF_JIT_BATCH, ELF_JIT_READBACK, FD_EVENTS_CASE)
                                 if host_arch == 'aarch64' else ())
                              + (X86_LINUX_CASES if host_arch == 'x86_64' else ()))
        if not args.rootfs and set(cases) & set(ABI_CASES):
            parser.error('selected BusyBox cases require --rootfs')
    try:
        if not desktop and args.backend.startswith('macos-'):
            require(sys.platform == 'darwin' and host_arch == 'aarch64', 'the macOS backend requires Apple Silicon')
        elif args.backend == 'windows-runtime':
            require(crossover or (sys.platform == 'win32' and host_arch in ('x86_64', 'aarch64')),
                    'windows-runtime requires 64-bit Windows')
        elif not desktop:
            require(sys.platform.startswith('linux'), 'linux-native requires a Linux host')
            if args.linux_chroot or INSTANCE_CASE in cases:
                require(os.geteuid() == 0, '--linux-chroot requires root in the Linux test environment')
        starting_revision = clean_revision() if args.json else '-'
        fixture = find_fixture(args.rootfs) if args.rootfs and not desktop else None
        if desktop:
            results = execute_desktop(args, crossover, cases)
        elif args.backend == 'macos-runtime':
            with runtime_launcher(args.runtime_dir) as launcher:
                if fixed_selected:
                    check_worker_sandbox(launcher)
                results = execute(args, cases, fixture, host_arch, launcher)
        elif args.backend == 'windows-runtime':
            if fixture:
                require(fixture.architecture == 'x86_64', 'windows-runtime requires an x86-64 Alpine rootfs')
            results = execute(args, cases, fixture, host_arch)
        else:
            if fixture:
                require(fixture.architecture == host_arch, 'linux-native requires matching ISA')
            results = execute(args, cases, fixture, host_arch)
        report = {'backend': args.backend, 'host': platform.platform(), 'host_page_size': mmap.PAGESIZE,
                  'guest_arch': ('x86_64' if crossover or args.backend == 'windows-runtime' else
                                 fixture.architecture if fixture else host_arch), 'results': results}
        if desktop:
            report['platform'] = desktop_platform
            if DNS_CACHE_CASE in cases:
                report['launcher_sha256'] = file_sha256(args.desktop_vmia)
            if checkpoint_selected:
                report['checkpoint_launcher_sha256'] = file_sha256(args.desktop_checkpoint_bundle / 'Contents/MacOS/vmia')
                report['checkpoint_fixture_sha256'] = file_sha256(args.desktop_checkpoint_fixture)
        elif args.backend == 'linux-native':
            report['platform'] = f'linux-native-{host_arch}'
        elif args.backend == 'macos-runtime':
            report['platform'] = 'macos-arm64'
        elif crossover:
            report['platform'] = 'windows-crossover'
        elif host_arch == 'x86_64':
            report['platform'] = 'windows-x64'
        if crossover:
            report['windows_runner'] = 'CrossOver desktop' if desktop else 'CrossOver engine test'
        if args.json:
            report.update(finished_run(starting_revision))
            args.json.write_text(json.dumps(report, indent=2) + '\n')
    except (AssertionError, OSError, ValueError, subprocess.TimeoutExpired) as error:
        print(f'SETUP FAILED: {error}', file=sys.stderr)
        return 2
    failures = sum(result['result'] == 'FAIL' for result in results)
    passed = sum(result['result'] == 'PASS' for result in results)
    skipped = len(results) - failures - passed
    suffix = f' ({skipped} skipped)' if skipped else ''
    print(f'{passed}/{len(results)} passed on {args.backend}{suffix}')
    return int(failures != 0)


if __name__ == '__main__':
    sys.exit(main())
