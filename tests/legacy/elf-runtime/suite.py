#!/usr/bin/env python3
"""Regression tests for the Linux ELF runtime and its host process boundary."""

import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import json
import mmap
import os
from pathlib import Path, PurePosixPath
import platform
import plistlib
import re
import select
import shlex
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import uuid


ALPINE_ARM64 = {
    '/bin/busybox': '47a73e1bab69d71367333bf164b23089ba40b6af6df3be344c19c1594faaeed5',
    '/lib/ld-musl-aarch64.so.1': 'c51792635038f3fcfb27f44f977181c5bb043150a0d3074e0db7e3b3477a0ce0',
}
ARCHITECTURES = {62: 'x86_64', 183: 'aarch64'}
MACHINE_ALIASES = {'arm64': 'aarch64', 'amd64': 'x86_64'}
ABI_CASES = ('loader.musl', 'io.wc', 'io.sha256', 'io.sha256-large')
MAC_CASES = ('rewrite.x18-interrupt', 'isolation.raw-open')
MAC_JIT_CASES = {
    'rewrite.jit-alias-macos': ('alias', b'JIT aliases: 41 -> 42, one subpage invalidated\n'),
    'rewrite.jit-cross-thread-macos': ('threaded', b'JIT threads: 200 updates, zero stale executions\n'),
}
ELF_JIT_ALIAS = 'rewrite.elf-jit-alias-aarch64'
ELF_JIT_THREADS = 'rewrite.elf-jit-inflight-aarch64'
ELF_JIT_HOT = 'rewrite.elf-jit-hot-aarch64'
ELF_JIT_SHADOW = 'rewrite.elf-jit-shadow-aarch64'
ELF_JIT_BATCH = 'rewrite.elf-jit-batch-aarch64'
ELF_JIT_CASES = (ELF_JIT_ALIAS, ELF_JIT_THREADS, ELF_JIT_HOT)
MAC_SYSCALL_CASE = 'syscall.veneer-aarch64'
FD_EVENTS_CASE = 'fd.epoll-eventfd-aarch64'
PROC_FD_REOPEN_CASE = 'fd.proc-reopen'
X86_FD_EVENTS_CASE = 'fd.epoll-eventfd-x86-64'
VDSO_CASE = 'loader.vdso'
GVISOR_COMMON_CASE = 'gvisor.common'
TCP_HTTP_CASE = 'net.tcp-http'
UDP_CASE = 'net.udp-arm64'
CLAUDE_INSTALL_CASE = 'app.claude-install-arm64'
INSTANCE_CASE = 'instance.unix'
CORE_FIXTURES = {
    'core.fd-table': ('fd_table.c', 'fd_table.c'),
    'core.guest-job-identity': ('guest_job_identity.c', 'job_control.c'),
}
SESSION_TREE_CASE = 'process.session-tree'
VFS_INSTALL_CASE = 'vfs.install'
FIXED_ELF_CASE = 'loader.fixed-arm64'
NATIVE_REBASE_CASE = 'loader.native-rebase-arm64'
FIXED_AOT_CASE = 'rewrite.fixed-aot-arm64'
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
RUNTIME_MAC_CASES = (tuple(CORE_FIXTURES) + ('loader.static-pie', 'isolation.raw-open', 'isolation.inherited-fd')
                     + tuple(MAC_JIT_CASES) + ELF_JIT_CASES
                     + (ELF_JIT_SHADOW, ELF_JIT_BATCH, MAC_SYSCALL_CASE, FD_EVENTS_CASE, PROC_FD_REOPEN_CASE, VDSO_CASE))
X86_TLS_CASES = {
    'thread.tls-x86-64': ('single', b'x86-64 TLS preserved\n'),
    'thread.clone-tls-x86-64': ('multi', b'x86-64 thread TLS and join OK\n'),
}
X86_SHARED_CASES = ('loader.static-pie-x86-64', 'process.exec-x86-64', 'memory.red-zone-x86-64',
                    'rewrite.generated-code-x86-64', X86_FD_EVENTS_CASE) + tuple(X86_TLS_CASES)
X86_LINUX_CASES = X86_SHARED_CASES + ('process.fork-x86-64',)
WINDOWS_ENGINE_CASES = X86_SHARED_CASES + (VDSO_CASE, PROC_FD_REOPEN_CASE)
WINDOWS_ISOLATION_CASE = 'isolation.windows-appcontainer'
WINDOWS_CASES = WINDOWS_ENGINE_CASES + (WINDOWS_ISOLATION_CASE,)
WINDOWS_PROC_CASE = 'proc.windows-top'
WINDOWS_ALPINE_CASES = ABI_CASES + ('loader.interpreter-handle-x86-64', 'thread.pthread-tls-join', WINDOWS_PROC_CASE)
X86_MUSL_PATH = '/lib/ld-musl-x86_64.so.1'
ALPINE_CASES = ('rootfs.release', 'rootfs.shell', 'rootfs.pipe', 'rootfs.fd-exec',
                'rootfs.directory', 'rootfs.exit-status')
ALPINE_MAC_ONLY = ('rootfs.broker-boundary', 'rootfs.missing-interpreter')
THREAD_CASES = {
    'thread.pthread-tls-join': ('pthread_tls.c', None, b'pthread TLS and join OK\n'),
    'thread.clone-set-clear-tid': ('clone_tid.c', None, b'clone set and clear TID OK\n'),
    'thread.futex-value-mismatch': ('futex_private.c', 'mismatch', b'futex EAGAIN OK\n'),
    'thread.futex-timeout': ('futex_private.c', 'timeout', b'futex ETIMEDOUT OK\n'),
    'thread.futex-wake-blocked': ('futex_private.c', 'blocked', b'futex woke blocked waiter OK\n'),
    'thread.futex-wait-wake-race': ('futex_private.c', 'race', b'futex wait/wake OK\n'),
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
NATIVE_CASES = tuple(CORE_FIXTURES) + ('loader.static-entry', 'loader.static-pie', 'loader.dlopen',
                'memory.shared-alias', VDSO_CASE, SESSION_TREE_CASE) + tuple(PAGE_CASES)


@dataclass(frozen=True)
class Fixture:
    binary: Path
    interpreter: Path
    architecture: str


@dataclass(frozen=True)
class CrossOver:
    wine: Path
    bottle: str
    executable: Path

    def command(self, arguments):
        # Wine's default argument quoting loses trailing backslashes. Let Python
        # encode the Windows command line and leave guest POSIX paths untouched.
        windows_arguments = ['Z:' + str(arg).replace('/', '\\') if isinstance(arg, Path) else arg
                             for arg in arguments]
        return [self.wine, '--bottle', self.bottle, '--no-quotes', self.executable,
                subprocess.list2cmdline(windows_arguments)]


def require(condition, message):
    if not condition:
        raise AssertionError(message)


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
    return Fixture(binary, interpreter, ARCHITECTURES[machine])


def clean_environment(**overrides):
    environment = os.environ.copy()
    for name in ('KEEP_PHYSICAL_X18', 'TRACE_GUEST', 'ELFRUN_TRACE', 'ELFRUN_SYSCALL_STATS', 'ELFRUN_CODE_WRITE_WATCH',
                 'ELFRUN_FIXED_AOT', 'ELFRUN_AOT_PACK', 'ELFRUN_NATIVE_REBASE',
                 'ELFRUN_HOT_TRACES',
                 'LD_PRELOAD', 'LD_LIBRARY_PATH', 'NODE_OPTIONS', 'PYTHONHOME', 'PYTHONPATH', 'PYTHONOPTIMIZE'):
        environment.pop(name, None)
    return environment | overrides


def run(command, payload=b'', environment=None, cwd=None, timeout=30):
    if isinstance(command[0], CrossOver):
        command = command[0].command(command[1:])
        environment = (environment if environment is not None else clean_environment()) | {'WINEDEBUG': '-all'}
        timeout = max(timeout, 90)
    return subprocess.run(command, capture_output=True, input=payload, timeout=timeout,
                          cwd=cwd, env=environment if environment is not None else clean_environment())


def expect(result, code, stdout=None):
    require(result.returncode == code and (stdout is None or result.stdout == stdout),
            f'exit={result.returncode}, stdout={result.stdout[:400]!r}, stderr={result.stderr[:700]!r}')


def windows_desktop_fixture(args, program):
    executable = args.windows_dir / 'vmia-fd-test.exe'
    with tempfile.TemporaryDirectory(prefix='vmia-windows-desktop-') as directory:
        base = Path(directory).resolve()
        home = base / 'state'
        (home / 'home').mkdir(parents=True)
        if args.crossover_wine:
            runner = CrossOver(args.crossover_wine, args.crossover_bottle, executable)
            command = runner.command(['shell', program])
            windows_home = 'Z:' + str(home).replace('/', '\\')
            command[3:3] = ['--env', shlex.quote('VMIA_HOME=' + windows_home)]
            environment = clean_environment(WINEDEBUG='-all')
        else:
            command = [executable, 'shell', program]
            environment = clean_environment(VMIA_HOME=str(home))
        # Descendants can inherit Windows stdio. File-backed capture waits for
        # the launcher to exit without waiting for Wine's pipe writers.
        with (base / 'stdout').open('w+b') as stdout, (base / 'stderr').open('w+b') as stderr:
            result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr,
                                    cwd=base, env=environment, timeout=90)
            stdout.seek(0)
            stderr.seek(0)
            return subprocess.CompletedProcess(command, result.returncode, stdout.read(), stderr.read())


def with_fds(command, *files):
    if len(files) == 1:
        shell = 'file=$1; shift; exec "$@" 3<"$file"'
    else:
        shell = 'elf=$1; interp=$2; shift 2; exec "$@" 3<"$elf" 4<"$interp"'
    return ['/bin/bash', '-c', shell, 'elf-test', *files, *command]


@contextmanager
def sandboxed_worker(poc):
    # In this local setup secinitd cannot initialize an executable under Documents.
    with tempfile.TemporaryDirectory(prefix='elf-runtime-tests-', dir='/private/tmp') as temporary:
        bundle = Path(temporary) / 'NativeELFProbe.app'
        worker = bundle / 'Contents/MacOS/NativeELFProbe'
        worker.parent.mkdir(parents=True)
        shutil.copy2(poc / 'Info.plist', bundle / 'Contents/Info.plist')
        shutil.copy2(poc / 'run', worker)
        expect(run(['/usr/bin/codesign', '--force', '--sign', '-', '--options', 'runtime',
                    '--entitlements', poc / 'sandbox.plist', bundle]), 0)
        expect(run(['/usr/bin/codesign', '--verify', '--strict', bundle]), 0)
        yield worker


@contextmanager
def runtime_launcher(runtime, rootfs, jit_probe=False, node_profile=False, thread_fixtures=None,
                     network=False, python_profile=False, cli_profile=False, test_elf=None, unicorn=None, install_tools=False):
    with tempfile.TemporaryDirectory(prefix='elf-runtime-build-', dir='/private/tmp') as temporary:
        command = ['/bin/sh', runtime / 'build.sh', temporary]
        if rootfs:
            command.append(rootfs)
        environment = clean_environment(ELFRUN_BUILD_JIT_PROBE='1' if jit_probe else '0',
                                        ELFRUN_BUILD_NETWORK='1' if network else '0',
                                        ELFRUN_ALPINE_NODE_PROFILE='1' if node_profile else '0',
                                        ELFRUN_ALPINE_PYTHON_PROFILE='1' if python_profile else '0',
                                        ELFRUN_ALPINE_CLI_PROFILE='1' if cli_profile else '0',
                                        ELFRUN_MUSL_FIXTURES=str(thread_fixtures) if thread_fixtures else '',
                                        ELFRUN_MUSL_TEST_ELF=str(test_elf) if test_elf else '',
                                        ELFRUN_UNICORN=str(unicorn) if unicorn else '',
                                        ELFRUN_ALPINE_INSTALL_TOOLS='1' if install_tools else '0')
        expect(run(command, environment=environment, timeout=120), 0)
        yield Path(temporary) / 'elfrun'


def macos_fixture(rootfs, fixture):
    require(fixture.architecture == 'aarch64', 'macos-poc requires AArch64 ELF')
    for guest_path, expected in ALPINE_ARM64.items():
        path = rootfs / guest_path.lstrip('/')
        actual = hashlib.sha256(path.read_bytes()).hexdigest()
        require(actual == expected, f'{guest_path} does not match the PoC rewrite fixture: {actual}')


def check_abi(case, guest, arch):
    if case == 'loader.musl':
        expect(guest(['uname', '-m'], b''), 0, f'{arch}\n'.encode())
    elif case == 'io.wc':
        expect(guest(['wc', '-l'], b'one two\nthree\n'), 0, b'2\n')
    else:
        payload = b'abc' if case == 'io.sha256' else b'abcdef0123456789' * (1 << 20)
        expected = hashlib.sha256(payload).hexdigest().encode() + b'  -\n'
        expect(guest(['sha256sum'], payload), 0, expected)


def check_interrupt(poc):
    command = with_fds([poc / 'run', '--check-interrupt'], poc / 'interrupt.elf')
    counts = []
    for name, value, environment in (
        ('physical', 0, clean_environment(KEEP_PHYSICAL_X18='1')),
        ('virtual', 12345, clean_environment()),
    ):
        result = run(command, environment=environment)
        expect(result, 0)
        matched = re.fullmatch(rb'(physical|virtual) x18: ([0-9]+) after ([0-9]+) signals delivered inside the loop\n',
                               result.stdout)
        require(matched and matched[1].decode() == name and int(matched[2]) == value and int(matched[3]) > 0,
                f'invalid {name} interrupt result: {result.stdout!r}')
        counts.append(int(matched[3]))
    return {'signals_in_physical_loop': counts[0], 'signals_in_virtual_loop': counts[1]}


def check_isolation(poc, worker, control_dir):
    # The test only accesses a new marker it creates itself.
    with tempfile.TemporaryDirectory(prefix='elf-runtime-marker-', dir=control_dir) as temporary:
        marker = Path(temporary) / 'host-only.txt'
        marker.write_bytes(b'ELF runtime sandbox regression fixture\n')
        expect(run([poc / 'run', '--check-sandbox', marker]), 0, b'raw Darwin open: allowed\n')
        blocked = run([worker, '--check-sandbox', marker], cwd=worker.parent)
        expect(blocked, 77)
        matched = re.fullmatch(rb'raw Darwin open: .* \(errno (1|13)\)\n', blocked.stdout)
        require(matched, f'expected EPERM/EACCES from the host kernel, got {blocked.stdout!r}')
        return {'sandbox_errno': int(matched[1])}


def check_runtime_isolation(case, launcher, control, probe, control_dir):
    with tempfile.TemporaryDirectory(prefix='elf-runtime-marker-', dir=control_dir) as temporary:
        marker = Path(temporary) / 'host-only.txt'
        marker.write_bytes(b'ELF runtime sandbox regression fixture\n')
        if case == 'isolation.raw-open':
            expect(run([control, marker]), 0, b'')
            expect(run([launcher, 'run', probe, marker]), 77, b'')
        else:
            def with_extra_fd(command):
                return ['/bin/sh', '-c', 'exec 9<"$1"; shift; exec "$@"', 'elf-test', marker,
                        *command, 'check', 'fd']

            expect(run(with_extra_fd([control])), 0, b'')
            expect(run(with_extra_fd([launcher, 'run', probe])), 77, b'')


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
        expect(run([launcher, 'check-isolation', marker]), 77, b'')


def check_windows_proc(command):
    top = run([*command, 'top', '-b', '-d', '1', '-n', '2'], timeout=60)
    expect(top, 0)
    rows = re.findall(rb'^ *([0-9]+) +[^\r\n]+\r?$', top.stdout, re.M)
    require(len(rows) == 2 and rows[0] == rows[1], f'expected one guest PID per refresh: {top.stdout!r}')
    require(top.stdout.count(b'/bin/busybox top -b -d 1 -n 2') == 2, top.stdout)
    require(re.search(rb'Mem: [1-9][0-9]*K used', top.stdout) and b'CPU:' in top.stdout, top.stdout)

    probe = r'''
        function sample(   line, fields) {
            if ((getline line < "/proc/self/stat") != 1) exit 1
            close("/proc/self/stat")
            split(line, fields, " ")
            ticks = fields[14] + fields[15]
            rss = fields[24]
            if ((getline line < "/proc/stat") != 1) exit 1
            close("/proc/stat")
            split(line, fields, " ")
            total = fields[2] + fields[4]
        }
        BEGIN {
            sample()
            before_ticks = ticks
            before_rss = rss
            before_total = total
            block = "x"
            for (i = 0; i < 18; ++i) block = block block
            for (round = 0; round < 8; ++round) {
                for (i = 0; i < 96; ++i) payload[i] = block round i
                sample()
                if (ticks > before_ticks && total > before_total && rss - before_rss >= 4096) break
            }
            print ticks - before_ticks, rss - before_rss, total - before_total
        }'''
    result = run([*command, 'awk', probe], timeout=60)
    expect(result, 0)
    cpu_ticks, resident_pages, total_ticks = map(int, result.stdout.split())
    require(cpu_ticks > 0 and total_ticks > 0, f'CPU counters did not advance: {result.stdout!r}')
    require(resident_pages >= 4096, f'RSS grew by less than 16 MiB: {result.stdout!r}')
    return {'guest_cpu_ticks': cpu_ticks, 'instance_cpu_ticks': total_ticks,
            'resident_growth_kib': resident_pages * 4}


def check_windows_alpine(case, launcher, directory, fixture):
    binary = directory / 'pthread_tls_musl_x86_64.elf' if case == 'thread.pthread-tls-join' else fixture.binary
    prefix = [*launcher, 'run']
    if case == 'loader.interpreter-handle-x86-64':
        for arguments, expected in (
            ([], b'PT_INTERP has no matching read-only handle'),
            (['--interp', '/lib/wrong.so', fixture.interpreter], b'PT_INTERP has no matching read-only handle'),
            (['--interp', X86_MUSL_PATH, directory / 'thread_tls_x86_64.elf'], b'cannot load the supplied ELF interpreter'),
        ):
            result = run([*prefix, *arguments, binary])
            expect(result, 125, b'')
            require(expected in result.stderr, result.stderr)
    else:
        guest_name = '/pthread_tls_musl_x86_64' if case == 'thread.pthread-tls-join' else '/bin/busybox'
        command = [*prefix, '--interp', X86_MUSL_PATH, fixture.interpreter, '--argv0', guest_name, binary]
        if case == 'thread.pthread-tls-join':
            expect(run(command), 0, THREAD_CASES[case][2])
        elif case == WINDOWS_PROC_CASE:
            return check_windows_proc(command)
        else:
            timeout = 30
            if case == 'io.sha256-large':
                timeout = 240 if isinstance(launcher[0], CrossOver) else 90
            check_abi(case, lambda arguments, payload: run([*command, *arguments], payload, timeout=timeout), 'x86_64')
    return {'fixture_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
            'interpreter_sha256': hashlib.sha256(fixture.interpreter.read_bytes()).hexdigest()}


def check_x86_exec(driver, target, launcher=None):
    with tempfile.TemporaryDirectory(prefix='elf-exec-') as temporary:
        directory = Path(temporary)
        guest_path = './exec_target_x86_64.elf'
        if launcher is None:
            # The Linux fixture resolves its replacement through the guest working directory.
            test_target = directory / 'exec_target_x86_64.elf'
            shutil.copy2(target, test_target)
            expect(run([driver, 'exec'], cwd=directory), 43, b'exec image replaced\n')
            test_target.write_bytes(b'invalid ELF fixture\n')
            expect(run([driver, 'reject'], cwd=directory), 44, b'exec failure preserved image\n')
        else:
            invalid = directory / 'rejected.elf'
            invalid.write_bytes(b'invalid ELF fixture\n')
            prefix = [*launcher, 'run', '--exec', guest_path]
            expect(run([*prefix, target, driver, 'exec']), 43, b'exec image replaced\n')
            expect(run([*prefix, invalid, driver, 'reject']), 44, b'exec failure preserved image\n')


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


def jit_execute_faults(result):
    stats = re.findall(rb'^elfrun jit stats execute_faults=(\d+)$', result.stderr, re.M)
    require(len(stats) == 1, 'worker did not report JIT execute faults')
    return int(stats[0])


def loop_time(result, calls, mode):
    expect(result, 0)
    require(len(result.stdout) == 16, f'{mode} loop did not return two timer values')
    frequency, ticks = struct.unpack('<QQ', result.stdout)
    require(frequency and ticks, f'{mode} loop did not advance the architected timer')
    return round(ticks * 1_000_000_000 / (frequency * calls), 2)


def check_syscall_veneer(command):
    calls = 50000
    measurements = {'timed_calls_per_mode': calls}
    environment = clean_environment(ELFRUN_SYSCALL_STATS='1')
    for mode, signals in (('hot', 4), ('slow', calls + 4)):
        result = run([*command, mode], environment=environment)
        measurements[f'{mode}_ns_per_call'] = loop_time(result, calls, mode)
        observed = re.findall(rb'^elfrun syscall stats signal=(\d+)$', result.stderr, re.M)
        require(observed == [str(signals).encode()], f'{mode} loop expected {signals} signals, got {observed!r}')
        measurements[f'{mode}_signal_syscalls'] = signals
    expect(run([*command, 'fork']), 0, b'syscall veneers: registers, fallback and fork OK\n')
    expect(run([*command, 'abi']), 0, b'syscall ABI: entropy and clocks OK\n')
    return measurements


def check_elf_jit_hot(command):
    calls = 65536
    measurements = {'timed_calls_per_mode': calls}
    environment = clean_environment(ELFRUN_TRACE='1')
    for mode, cold_faults in (('hot', 2), ('slow', calls + 2)):
        result = run([*command, mode], environment=environment)
        measurements[f'{mode}_ns_per_call'] = loop_time(result, calls, mode)
        faults = jit_execute_faults(result)
        require(faults == cold_faults, f'{mode} loop expected {cold_faults} execute faults, got {faults}')
        measurements[f'{mode}_execute_faults'] = faults
    return measurements


def check_node_jit(command, source, record, jitless_only=False, arch='arm64', timeout=120, macos=False):
    variants = (('jit', ['--trace-opt']), ('jitless', ['--jitless', '--trace-opt']))
    for mode, flags in variants[-1:] if jitless_only else variants:
        environment = clean_environment(ELFRUN_SYSCALL_STATS='1') if macos else None
        result = run([*command, *flags, '-e', source], timeout=timeout, environment=environment)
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
        if macos and mode == 'jit':
            watch = re.search(rb'^elfrun code watch pages=(\d+) write_faults=(\d+)$', result.stderr, re.M)
            stats = re.search(rb'^elfrun code stats admissions=(\d+) linked_calls=(\d+) generations=(\d+)$',
                              result.stderr, re.M)
            require(watch is not None and stats is not None, 'missing Node runtime code counters')
            record[mode]['runtime_code'] = dict(zip(('admissions', 'linked_calls', 'generations'), map(int, stats.groups())))
            record[mode]['runtime_code'].update(watched_pages=int(watch[1]), write_faults=int(watch[2]))
            require(int(watch[1]) > 0 and int(watch[2]) > 0, 'stock Node did not exercise RWX write tracking')
    if not jitless_only:
        record['jitless_over_jit'] = record['jitless']['median_ns_per_iteration'] / record['jit']['median_ns_per_iteration']


def check_elf_jit_shadow(command, macos):
    environment = clean_environment(ELFRUN_TRACE='1') if macos else clean_environment()
    result = run([*command, 'shadow' if macos else 'native'], environment=environment)
    expect(result, 0, b'jit shadow: logical PC, cross-page branch and generations OK\n')
    expect(run([*command, 'revoked']), 139 if macos else -11, b'')
    replaced = run([*command, 'map-fixed'], environment=environment)
    expect(replaced, 0, result.stdout)
    expect(run([*command, 'quarantined']), 139 if macos else -11, b'')
    expect(run([*command, 'discarded']), 132 if macos else -4, b'')
    expect(run([*command, 'unmapped']), 139 if macos else -11, b'')
    expect(run([*command, 'parallel-rx' if macos else 'linux-parallel-rx']), 0, result.stdout)
    counter_env = clean_environment(ELFRUN_SYSCALL_STATS='1')
    timings = {}
    for label in ('fast', 'writable', 'collision'):
        started = time.monotonic()
        trial_env = clean_environment(ELFRUN_SYSCALL_STATS='1', ELFRUN_CODE_WRITE_WATCH='0') if label == 'writable' else counter_env
        trial = run([*command, label], environment=trial_env)
        elapsed = time.monotonic() - started
        expect(trial, 0, result.stdout)
        if macos:
            timing = re.search(rb'^elfrun code stats admissions=(\d+) linked_calls=(\d+) generations=(\d+)$',
                               trial.stderr, re.M)
            require(timing is not None, f'expected shadow dispatch counters, got {trial.stderr!r}')
            admissions, linked, generations = (int(field) for field in timing.groups())
            timings[label] = {'admissions': admissions, 'linked': linked, 'generations': generations,
                              'elapsed_seconds': round(elapsed, 6)}
    if not macos:
        return {}
    for outcome, label, changed in ((result, 'write', 0), (replaced, 'map-fixed', 1)):
        published = re.findall(rb'^elfrun code publish guest=(0x[0-9a-f]+) shadow=(0x[0-9a-f]+)',
                               outcome.stderr, re.M)
        require(len(published) == 3, f'{label}: expected three executable generations: {published!r}')
        require(published[0][0] != published[1][0] and published[changed][0] == published[2][0] and
                published[changed][1] != published[2][1],
                f'{label}: rewritten guest page must be admitted to a distinct executable shadow')
    require(timings['fast']['linked'] == 1 and timings['fast']['generations'] == 9 and
            timings['fast']['admissions'] == 11, f'hot RX dispatch did not reuse its entry: {timings!r}')
    require(timings['writable']['linked'] == 0 and timings['writable']['admissions'] > 131073,
            'mutable executable source bypassed version validation')
    require(timings['collision']['linked'] == 1 and timings['collision']['generations'] == 9 and
            timings['collision']['admissions'] > 9, 'colliding mapped addresses did not validate their identity')
    return {'published_generations': 3, 'map_fixed_published_generations': 3, 'sealed_calls': 131072,
            'dispatch_benchmarks': timings}


def check_elf_jit_batch(command, macos, epochs=16, calls=8192):
    metrics = {}
    environment = clean_environment(ELFRUN_SYSCALL_STATS='1') if macos else clean_environment()
    for mode in ('rx', 'writable', 'watched') if macos else ('rx', 'writable'):
        started = time.monotonic()
        trial_env = clean_environment(ELFRUN_SYSCALL_STATS='1', ELFRUN_CODE_WRITE_WATCH='0') if mode == 'writable' else environment
        result = run([*command, 'writable' if mode == 'watched' else mode], environment=trial_env, timeout=30)
        elapsed = time.monotonic() - started
        expect(result, 0, b'batch JIT: overlapping writers, permission transitions and hot calls OK\n')
        metrics[mode] = {'elapsed_seconds': round(elapsed, 6)}
        if macos:
            stats = re.search(rb'^elfrun code stats admissions=(\d+) linked_calls=(\d+) generations=(\d+)$',
                              result.stderr, re.M)
            require(stats is not None, f'missing generated-code counters: {result.stderr!r}')
            admissions, linked, generations = map(int, stats.groups())
            metrics[mode].update(admissions=admissions, linked_calls=linked, generations=generations)
            storage = re.search(rb'^elfrun code storage banks=(\d+) used=(\d+) reserved=(\d+)$',
                                result.stderr, re.M)
            require(storage is not None, f'missing generated-code storage counters: {result.stderr!r}')
            banks, used, reserved = map(int, storage.groups())
            require(banks == (2 * epochs + 2 + 63) // 64 and used <= reserved,
                    f'unexpected code storage growth: {storage.groups()!r}')
            metrics[mode].update(banks=banks, storage_bytes=used, reserved_bytes=reserved)
            watch = re.search(rb'^elfrun code watch pages=(\d+) write_faults=(\d+)$', result.stderr, re.M)
            require(watch is not None, 'missing write-watch counters')
            metrics[mode].update(watched_pages=int(watch[1]), write_faults=int(watch[2]))
    expect(run([*command, 'x']), 139 if macos else -11, b'')
    adversarial = run([*command, 'adversarial'], environment=environment)
    expect(adversarial, 0, b'RWX watch: scalar, atomic, cross-page pair/SIMD, host read and generated store OK\n')
    if macos:
        observed = re.search(rb'^elfrun code watch pages=(\d+) write_faults=(\d+)$', adversarial.stderr, re.M)
        require(observed is not None and int(observed[1]) == 2 and int(observed[2]) >= 6,
                f'expected writes to both watched pages: {adversarial.stderr[-1000:]!r}')
        unannounced = run([*command, 'unannounced'], environment=environment)
        expect(unannounced, 0, b'RWX watch: unannounced rewrite OK\n')
        observed = re.search(rb'^elfrun code watch pages=(\d+) write_faults=(\d+)$', unannounced.stderr, re.M)
        require(observed is not None and int(observed[1]) == 1 and int(observed[2]) == 1,
                f'unannounced write was not intercepted: {unannounced.stderr[-1000:]!r}')
        expect(run([*command, 'v']), 139, b'')
    if macos:
        require(metrics['rx']['linked_calls'] == 1 and metrics['rx']['admissions'] <= 3 * epochs + 2 and
                metrics['rx']['generations'] == 2 * epochs + 2 and
                metrics['writable']['linked_calls'] == 0 and metrics['writable']['admissions'] >= epochs * calls,
                f'unexpected generated-code counters: {metrics!r}')
        require(metrics['watched']['linked_calls'] == 1 and metrics['watched']['admissions'] <= 3 * epochs + 2 and
                metrics['watched']['generations'] == 2 * epochs + 2 and metrics['watched']['write_faults'] >= epochs,
                f'RWX write tracking did not preserve the fast path: {metrics!r}')
    return {'hot_calls': epochs * calls, 'overlapping_write_epochs': epochs, 'publisher_modes': metrics}


def check_elf_jit(case, command, macos):
    if case == ELF_JIT_HOT:
        return check_elf_jit_hot(command)
    alias = case == ELF_JIT_ALIAS
    mode = 'alias' if alias else 'threaded'
    expected = (b'ELF JIT aliases: 41 -> 42, split store OK\n' if alias else
                b'ELF JIT threads: in-flight 41, new 42, 600 updates OK\n')
    environment = clean_environment(ELFRUN_TRACE='1') if macos else clean_environment()
    result = run([*command, mode], environment=environment)
    expect(result, 0, expected)
    if alias:
        # Darwin's launcher reports the guest status, Linux terminates by signal.
        expect(run([*command, 'readonly']), 139 if macos else -11, b'')
    if not macos:
        return {}

    published = re.findall(rb'^elfrun jit publish page=(\d+) slot=(\d+)$', result.stderr, re.M)
    faults = jit_execute_faults(result)
    if alias:
        stores = (b'offset=4161 size=1 pages=1-1', b'offset=4162 size=2 pages=1-1',
                  b'offset=4092 size=8 pages=0-1')
        require(all(b'elfrun jit store ' + item in result.stderr for item in stores),
                'incorrect decoded store range')
        require([page for page, _ in published] == [b'0', b'1', b'1', b'1', b'0'],
                f'unexpected 4 KiB publication sequence: {published!r}')
        require(faults == 5, f'cached aliases took {faults} execute faults for 5 publications')
        expect(run([*command, 'unsupported']), 139, b'')
        expect(run([*command, 'invalid-rewrite']), 139, b'')
    else:
        require(len(published) == 602 and all(page == b'0' for page, _ in published),
                f'expected 602 publications of page 0, got {len(published)}')
        require(faults == 602, f'cached cross-thread calls took {faults} execute faults for 602 publications')
        old_slot, new_slot, recycled = (slot for _, slot in published[:3])
        require(old_slot != new_slot and old_slot == recycled and
                b'elfrun jit retire page=0 slot=' + old_slot + b' users=1' in result.stderr,
                'old slot must stay pinned until its call returns and then be reusable')
    return {'execute_faults': faults}


def check_rootfs_boundary(case, launcher, fixture, control_dir):
    with tempfile.TemporaryDirectory(prefix='elf-rootfs-test-', dir=control_dir) as temporary:
        base = Path(temporary)
        root = base / 'rootfs'
        (root / 'bin').mkdir(parents=True)
        shutil.copy2(fixture.binary, root / 'bin/busybox')
        (root / 'bin/cat').symlink_to('/bin/busybox')
        (root / 'bin/sh').symlink_to('/bin/busybox')
        command = [launcher, 'run', '--rootfs', root]
        if case == 'rootfs.missing-interpreter':
            result = run([*command, '/bin/busybox', 'true'])
            expect(result, 125, b'')
            require(b'cannot open PT_INTERP in rootfs' in result.stderr, result.stderr)
            return
        (root / 'lib').mkdir()
        shutil.copy2(fixture.interpreter, root / 'lib' / fixture.interpreter.name)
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
    socket = f'/tmp/elfrun-smoke-{uuid.uuid4().hex}.sock'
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


def start_instance(launcher, root, control, supervisors, home=None):
    command = [launcher, 'instance', '--rootfs', root]
    if home is not None:
        command += ['--home', home]
    process = subprocess.Popen([*command, control],
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    supervisors.append((control, process))
    deadline = time.monotonic() + 10
    while not control.is_socket():
        if process.poll() is not None:
            raise AssertionError(f'instance exited during startup: {process.stderr.read()!r}')
        require(time.monotonic() < deadline, 'instance did not start')
        time.sleep(0.02)


def clean_instances(supervisors):
    for _, supervisor in supervisors:
        if supervisor.poll() is None:
            supervisor.terminate()
            try:
                supervisor.wait(timeout=5)
            except subprocess.TimeoutExpired:
                supervisor.kill()
                supervisor.wait(timeout=5)
        supervisor.stderr.close()


def check_macos_tmux_session(launcher, root, timeout):
    with tempfile.TemporaryDirectory(prefix='elfrun-tmux-', dir='/private/tmp') as temporary:
        control = Path(temporary) / 'control.sock'
        supervisors = []
        try:
            start_instance(launcher, root, control, supervisors)
            check_tmux_session([launcher, 'run', '--instance', control, '/usr/bin/tmux'], timeout)
        finally:
            clean_instances(supervisors)


def check_instance(binary, launcher):
    macos = launcher is not None
    with tempfile.TemporaryDirectory(prefix='elfrun-instance-', dir='/private/tmp' if macos else None) as temporary:
        base = Path(temporary)
        children, supervisors = [], []
        socket_path = '/tmp/peer.sock'

        def root(label, contents):
            directory = base / label
            (directory / 'etc').mkdir(parents=True)
            (directory / 'tmp').mkdir()
            (directory / 'etc/alpine-release').write_bytes(contents)
            shutil.copy2(binary, directory / 'probe')
            if not macos:
                return ['chroot', directory, '/probe'], None, directory
            control = base / f'{label}.sock'
            start_instance(launcher, directory, control, supervisors)
            return [launcher, 'run', '--instance', control, '/probe'], control, directory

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
            first, first_control, first_root = root('first', b'first root\n')
            second, second_control, second_root = root('second', b'second root\n')
            server = start(first, 'server')
            require(line(server) == b'ready\n', 'first guest did not open the listener')
            expect(run([*second, 'missing', socket_path]), 0, b'')
            other = start(second, 'server')
            require(line(other) == b'ready\n', 'second guest could not bind the same pathname')
            if macos:
                require(all(not (path / socket_path.lstrip('/')).exists() for path in (first_root, second_root)),
                        'instance modified the rootfs with a host socket')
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
                expect(run([launcher, 'instance-stop', first_control], timeout=10), 0)
                require(line(survivor) == b'' and not first_control.exists(), 'instance left a descendant or control socket')
                # A different instance still admits requests after its neighbor has stopped.
                expect(run([*second, 'pair', socket_path]), 0, b'')
                expect(run([launcher, 'instance-stop', second_control], timeout=10), 0)
                for _, supervisor in supervisors:
                    require(supervisor.wait(timeout=10) == 0, 'instance supervisor failed')
        finally:
            clean_instances(supervisors)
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
    with tempfile.TemporaryDirectory(prefix='elfrun-vfs-', dir='/private/tmp') as temporary:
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
        control = base / 'control.sock'
        supervisors = []
        try:
            start_instance(launcher, root, control, supervisors, home)
            command = [launcher, 'run', '--instance', control]
            check_vfs_publication([*command, '/probe'])
            require((home / 'versions/current').read_bytes() == binary.read_bytes(),
                    'published file differs from source ELF')
            require(marker.read_bytes() == b'base' and not (root / 'readonly/new').exists(),
                    'guest modified the read-only rootfs')
            require(not (root / 'tmp').exists() and not (root / 'root').exists(),
                    'guest mount data leaked into rootfs')
            expect(run([launcher, 'instance-stop', control]), 0)
            require(supervisors[-1][1].wait(timeout=10) == 0, 'first VFS instance failed during teardown')

            start_instance(launcher, root, control, supervisors, home)
            expect(run([*command, '/probe', 'restarted']), 0, b'installed ELF is running\n')
            expect(run([*command, '/root/claude', 'payload']), 0, b'installed ELF is running\n')
            expect(run([launcher, 'instance-stop', control]), 0)
            require(supervisors[-1][1].wait(timeout=10) == 0, 'second VFS instance failed during teardown')
        finally:
            clean_instances(supervisors)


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


def aot_pack_report(stderr, status):
    metrics = re.search(rb'elfrun AOT pack=(\w+) scanned_words=(\d+) region_runs=(\d+)\n', stderr)
    require(metrics and metrics[1] == status.encode(), f'unexpected AOT pack status {stderr[-800:]!r}')
    scanned, regions = int(metrics[2]), int(metrics[3])
    require((scanned == 0) == (status == 'hit'), 'unexpected amount of AOT discovery work')
    return regions


def check_claude_version(binary, interpreter, launcher):
    with tempfile.TemporaryDirectory(prefix='elfrun-claude-', dir='/private/tmp' if launcher else None) as temporary:
        root = Path(temporary)
        (root / 'lib').mkdir()
        shutil.copy2(interpreter, root / ARM64_MUSL_PATH.lstrip('/'))
        shutil.copy2(binary, root / 'claude')
        command = [launcher, 'run', '--rootfs', root] if launcher else ['chroot', root]
        start = time.monotonic()
        result = run([*command, '/claude', '--version'], timeout=120)
        expect(result, 0, f'{CLAUDE_VERSION} (Claude Code)\n'.encode())
        require(not result.stderr, f'Claude --version wrote to stderr: {result.stderr[:500]!r}')
        metrics = {'elapsed_seconds': round(time.monotonic() - start, 3)}
        if launcher:
            environment = clean_environment(ELFRUN_FIXED_AOT='1', ELFRUN_TRACE='1')
            result = run([*command, '/claude', '--version'], environment=environment, timeout=120)
            expect(result, 0, f'{CLAUDE_VERSION} (Claude Code)\n'.encode())
            zero = re.search(rb'elfrun AOT zero_runs=(\d+) zero_bytes=(\d+)\n', result.stderr)
            require(zero, 'missing Claude AOT counters')
            metrics.update(aot_zero_runs=int(zero[1]), aot_zero_bytes=int(zero[2]))
            head = re.search(rb'elfrun AOT head_runs=(\d+)\n', result.stderr)
            require(head, 'missing AOT side-exit counters')
            metrics.update(aot_head_runs=int(head[1]))
            pinned_interpreter = file_sha256(interpreter) == ALPINE_ARM64[ARM64_MUSL_PATH]
            if pinned_interpreter:
                require(metrics['aot_zero_runs'] > 0, 'Claude --version did not hit the native zero loop')
                require(metrics['aot_head_runs'] > 0, 'Claude --version did not hit a region with side exits')
            pack = run([launcher, 'aot-pack', '--rootfs', root, '/claude'], timeout=120)
            expect(pack, 0)
            path = Path(temporary) / 'claude.aot'
            path.write_bytes(pack.stdout)
            result = run([*command, '/claude', '--version'], timeout=120,
                         environment=environment | {'ELFRUN_AOT_PACK': str(path)})
            expect(result, 0, f'{CLAUDE_VERSION} (Claude Code)\n'.encode())
            aot_pack_report(result.stderr, 'hit')
            cached_zero = re.search(rb'elfrun AOT zero_runs=(\d+) zero_bytes=(\d+)\n', result.stderr)
            require(cached_zero, 'missing cached Claude AOT counters')
            cached_head = re.search(rb'elfrun AOT head_runs=(\d+)\n', result.stderr)
            require(cached_head, 'missing cached Claude side-exit counters')
            # These are independent launches of a multithreaded application.
            # The fixed ELF fixture separately checks exact deterministic counts.
            if pinned_interpreter:
                require(int(cached_zero[1]) > 0 and int(cached_head[1]) > 0, 'cached Claude missed the native regions')
            metrics.update(aot_pack_bytes=path.stat().st_size, aot_pack_status='hit',
                           aot_cached_zero_runs=int(cached_zero[1]), aot_cached_zero_bytes=int(cached_zero[2]),
                           aot_cached_head_runs=int(cached_head[1]))
        return metrics


def check_fixed_aot(binary, variant, launcher):
    prefix = b'fixed ELF AOT preserved registers and flags\n'
    command = [launcher, 'run', binary] if launcher else [binary]

    def timed(environment):
        result = run(command, environment=environment, timeout=60)
        expect(result, 0)
        require(result.stdout.startswith(prefix) and len(result.stdout) == len(prefix) + 8,
                f'bad AOT fixture output {result.stdout!r}')
        elapsed, = struct.unpack('<Q', result.stdout[len(prefix):])
        require(elapsed > 0, 'missing hot loop elapsed time')
        return result.stderr, elapsed

    def counters(stderr, entered, invalidated):
        stats = re.search(rb'elfrun AOT compiled=(\d+) entered=(\d+) invalidated=(\d+) compile_ns=(\d+)\n',
                          stderr)
        require(stats and int(stats[1]) >= 6 and int(stats[3]) == invalidated and
                (int(stats[2]) > 0 if entered is None else int(stats[2]) == entered),
                f'unexpected AOT counters {stderr[-800:]!r}')
        return int(stats[4])

    def nested_counters(stderr):
        stats = re.search(rb'elfrun AOT nested_runs=(\d+) nested_blocks=(\d+) nested_fuel_exits=(\d+) '
                          rb'nested_memory_exits=(\d+)\n', stderr)
        require(stats, f'missing nested-region counters {stderr[-800:]!r}')
        return tuple(map(int, stats.groups()))

    def inherited_terminal(command):
        master, slave = os.openpty()
        try:
            result = subprocess.run([*command, 'termios'], stdin=slave, stdout=slave,
                                    stderr=subprocess.PIPE, timeout=10, env=clean_environment())
            require(result.returncode == 0, f'inherited termios exit={result.returncode}, stderr={result.stderr[:700]!r}')
        finally:
            os.close(slave)
            os.close(master)

    baseline_stderr, baseline_ns = timed(clean_environment())
    require(not baseline_stderr, f'unexpected baseline stderr {baseline_stderr[-500:]!r}')
    expect(run([*command, 'multi-block']), 0, b'')
    expect(run([*command, 'data-loop']), 0, b'')
    expect(run([*command, 'fair-scheduling'], timeout=10), 0, b'')
    expect(run([*command, 'anonymous-code-discard']), 0, b'')
    expect(run([*command, 'vector-loop']), 0, b'')
    expect(run([*command, 'pointer-loop']), 0, b'')
    for mode in ('loop-in-page', 'cross-page'):
        expect(run([*command, mode]), 0, b'')
    expect(run([*command, 'scan-bitset']), 0, b'')
    for mode in ('equal', 'exit-early'):
        expect(run([*command, mode]), 0, b'')
    zero_commands = command, ([launcher, 'run', variant] if launcher else [variant])
    if not launcher:
        inherited_terminal(command)
        expect(run([*command, 'revoke']), -11, b'')
        expect(run([*command, 'guard-data']), -11, b'')
        expect(run([*command, 'keep-pointer-read-only']), -11, b'')
        expect(run([*command, 'blocked-nested-write']), -11, b'')
        expect(run([*command, 'x-page-fault']), -11, b'')
        zero_statuses = []
        for target in zero_commands:
            zero = run([*target, 'zero'])
            require(zero.returncode in (0, 77) and not zero.stdout, 'Linux cache-line zero failed')
            zero_statuses.append(zero.returncode)
            if zero.returncode == 0:
                expect(run([*target, 'write-protected']), -11, b'')
        if zero_statuses[-1] == 0:
            expect(run([*zero_commands[-1], 'near-miss']), 0, b'')
        return {'native_loop_ns': baseline_ns, 'zero_line_tested': zero_statuses == [0, 0]}

    environment = clean_environment(ELFRUN_FIXED_AOT='1', ELFRUN_TRACE='1')
    stderr, aot_ns = timed(environment)
    compilation_ns = counters(stderr, entered=None, invalidated=0)
    require(nested_counters(stderr)[1] > 0, 'hot loop did not fuse across the outer backedge')
    require(b'elfrun translated fast_clocks=2\n' in stderr, 'translated clock calls missed the fast path')
    scheduled = run([*command, 'fair-scheduling'], environment=environment, timeout=10)
    expect(scheduled, 0, b'')
    entered, _, fuel_exits, _ = nested_counters(scheduled.stderr)
    require(entered > 0 and fuel_exits > 0, 'sibling missed the nested-region scheduling boundary')
    revoked = run([*command, 'revoke'], environment=environment)
    expect(revoked, 139, b'')
    counters(revoked.stderr, entered=1, invalidated=1)
    for target in zero_commands:
        expect(run([*target, 'zero']), 0, b'')
        zero = run([*target, 'zero'], environment=environment)
        expect(zero, 0, b'')
        counters(zero.stderr, entered=1, invalidated=0)
        require(b'elfrun AOT zero_runs=1 zero_bytes=320\n' in zero.stderr, 'zero fill did not run natively')
        protected = run([*target, 'write-protected'], environment=environment)
        expect(protected, 139, b'')
        counters(protected.stderr, entered=0, invalidated=0)
    different_base = run([*zero_commands[-1], 'near-miss'], environment=environment)
    expect(different_base, 0, b'')
    counters(different_base.stderr, entered=0, invalidated=0)
    region = run([*command, 'multi-block'], environment=environment)
    expect(region, 0, b'')
    require(aot_pack_report(region.stderr, 'none') == 1, 'did not run the linked region')
    vector = run([*command, 'vector-loop'], environment=environment)
    expect(vector, 0, b'')
    require(b'elfrun AOT vector_runs=1\n' in vector.stderr, 'integer SIMD region missed the AOT path')
    with tempfile.TemporaryDirectory(prefix='elfrun-aot-pack-', dir='/private/tmp') as temporary:
        root = Path(temporary)
        compiled = run([launcher, 'aot-pack', binary])
        expect(compiled, 0)
        expect(run([launcher, 'aot-pack', binary]), 0, compiled.stdout)
        pack = root / 'fixture.aot'
        pack.write_bytes(compiled.stdout)
        cached = environment | {'ELFRUN_AOT_PACK': str(pack)}
        region = run([*command, 'multi-block'], environment=cached)
        expect(region, 0, b'')
        require(aot_pack_report(region.stderr, 'hit') == 1, 'did not run the cached linked region')
        vector = run([*command, 'vector-loop'], environment=cached)
        expect(vector, 0, b'')
        require(aot_pack_report(vector.stderr, 'hit') == 0 and b'elfrun AOT vector_runs=1\n' in vector.stderr,
                'cached integer SIMD region missed the AOT path')
        pointer = run([*command, 'pointer-loop'], environment=cached)
        expect(pointer, 0, b'')
        require(aot_pack_report(pointer.stderr, 'hit') == 0 and b'elfrun AOT pointer_runs=1\n' in pointer.stderr,
                'cached pointer loop missed the AOT path')
        readonly = run([*command, 'keep-pointer-read-only'], environment=cached)
        expect(readonly, 139, b'')
        require(aot_pack_report(readonly.stderr, 'hit') == 0 and b'elfrun AOT pointer_runs=0\n' in readonly.stderr,
                'pointer loop accepted a store into read-only guest data')
        nested = run([*command, 'loop-in-page'], environment=cached)
        expect(nested, 0, b'')
        aot_pack_report(nested.stderr, 'hit')
        entries, blocks, fuel, memory = nested_counters(nested.stderr)
        require(entries == 1 and blocks >= 12 and fuel == memory == 0,
                'nested loop left the validated page or split into multiple entries')
        crossed = run([*command, 'cross-page'], environment=cached)
        expect(crossed, 0, b'')
        require(nested_counters(crossed.stderr)[3] > 0, 'cross-page access missed the precise fallback')
        fault = run([*command, 'x-page-fault'], environment=cached)
        expect(fault, 139, b'')
        require(nested_counters(fault.stderr)[3] == 1 and b'elfrun: translated ARM64 stopped' in fault.stderr,
                'cross-page fault did not return through the guest fault path')
        readonly = run([*command, 'blocked-nested-write'], environment=cached)
        expect(readonly, 139, b'')
        require(nested_counters(readonly.stderr)[0] == 0, 'nested region entered with a read-only window')
        bitset = run([*command, 'scan-bitset'], environment=cached)
        expect(bitset, 0, b'')
        aot_pack_report(bitset.stderr, 'hit')
        stats = re.search(rb'elfrun AOT bitset_runs=1 bitset_blocks=(\d+)\n', bitset.stderr)
        require(stats and int(stats[1]) >= 3, 'bitset walk missed the guarded native region')
        for mode in ('equal', 'exit-early'):
            compare = run([*command, mode], environment=cached)
            expect(compare, 0, b'')
            require(b'elfrun AOT head_runs=1\n' in compare.stderr, 'side-exit region missed the AOT path')
        data_region = run([*command, 'data-loop'], environment=cached)
        expect(data_region, 0, b'')
        require(aot_pack_report(data_region.stderr, 'hit') == 1, 'did not run the cached scalar memory region')
        guarded = run([*command, 'guard-data'], environment=cached)
        expect(guarded, 139, b'')
        require(aot_pack_report(guarded.stderr, 'hit') == 0, 'accepted a store into read-only guest data')
        revoked = run([*command, 'revoke'], environment=cached)
        expect(revoked, 139, b'')
        counters(revoked.stderr, entered=1, invalidated=1)
        aot_pack_report(revoked.stderr, 'hit')
        other = run([*zero_commands[-1], 'multi-block'], environment=cached)
        expect(other, 0, b'')
        require(aot_pack_report(other.stderr, 'rejected') == 1, 'mismatched ELF did not rebuild')
        supervisors = []
        control = root / 'control.sock'
        rootfs = root / 'rootfs'
        rootfs.mkdir()
        shutil.copy2(binary, rootfs / 'fixture')
        inherited_terminal([launcher, 'run', '--rootfs', rootfs, '/fixture'])
        try:
            start_instance(launcher, rootfs, control, supervisors)
            region = run([launcher, 'run', '--instance', control, '/fixture', 'multi-block'], environment=cached)
            expect(region, 0, b'')
            require(aot_pack_report(region.stderr, 'hit') == 1, 'instance did not use the cache')
        finally:
            clean_instances(supervisors)
        # The final word is the emitted return in the last region. A mismatch
        # must discard the entire cache, even when earlier records were accepted.
        corrupted = bytearray(compiled.stdout)
        corrupted[-1] ^= 1
        pack.write_bytes(corrupted)
        result = run([*command, 'multi-block'], environment=cached)
        expect(result, 0, b'')
        require(aot_pack_report(result.stderr, 'rejected') == 1, 'modified native text was accepted')
    return {'dbt_loop_ns': baseline_ns, 'aot_loop_ns': aot_ns, 'aot_compilation_ns': compilation_ns,
            'aot_pack_bytes': len(compiled.stdout), 'aot_pack_status': 'hit', 'sandbox': 'App Sandbox'}


def check_claude_install(launcher, rootfs, resolver):
    with tempfile.TemporaryDirectory(prefix='elfrun-claude-install-', dir='/private/tmp') as temporary:
        root, home, control = [Path(temporary) / name for name in ('rootfs', 'home', 'control.sock')]
        shutil.copytree(rootfs, root, symlinks=True)
        home.mkdir()
        guest_resolver = root / 'etc/resolv.conf'
        guest_resolver.unlink(missing_ok=True)
        shutil.copyfile(resolver, guest_resolver)
        supervisors = []
        command = [launcher, 'run', '--instance', control]
        curl = [*command, '/usr/bin/curl', '-fsSL', '--connect-timeout', '20']
        start = time.monotonic()
        try:
            start_instance(launcher, root, control, supervisors, home)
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
            expect(run([launcher, 'instance-stop', control]), 0)
            require(supervisors[-1][1].wait(timeout=10) == 0, 'installer instance did not stop')
            start_instance(launcher, root, control, supervisors, home)
            result = run([*command, '/root/.local/bin/claude', '--version'], timeout=60)
            expect(result, 0, f'{version} (Claude Code)\n'.encode())
            require(not result.stderr, f'Claude --version wrote to stderr: {result.stderr[:500]!r}')
            return {'version': version, 'fixture_sha256': digest, 'installer_sha256': file_sha256(installer),
                    'installed_bytes': platform_release['size'], 'sandbox': 'App Sandbox',
                    'elapsed_seconds': round(time.monotonic() - start, 3)}
        finally:
            clean_instances(supervisors)


def execute(args, cases, fixture, host_arch, worker=None):
    results = []
    built = {}
    sources = Path(__file__).resolve().parent / 'fixtures'
    windows = []
    if args.backend == 'windows-runtime':
        if args.crossover_wine:
            windows = [CrossOver(args.crossover_wine, args.crossover_bottle,
                                 args.windows_dir / 'elfrun-engine-test.exe')]
        else:
            windows = [args.windows_dir / 'elfrun.exe']

    def rootfs_program(name, pack, record):
        executable = f'/usr/bin/{name}'
        binary = args.rootfs / executable.lstrip('/')
        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
        if args.backend == 'windows-runtime':
            return [*windows, 'run', '--rootfs', args.windows_dir / pack,
                    '--interp', X86_MUSL_PATH, fixture.interpreter, '--argv0', executable, binary]
        if args.backend == 'macos-runtime':
            return [worker, 'run', '--rootfs', args.rootfs, executable]
        return ['chroot', args.rootfs, executable]

    def guest(arguments, payload, executable=None):
        if args.backend == 'macos-runtime':
            return run([worker, 'run', '--rootfs', args.rootfs, '/bin/busybox', *arguments], payload)
        if executable:
            command = with_fds([executable, *arguments], fixture.binary, fixture.interpreter)
            return run(command, payload, cwd=worker.parent)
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
                            sources / source, *flags, '-o', binary]), 0)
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

        for trial in range(1, args.repeat + 1):
            for case in cases:
                record = {'case': case, 'trial': trial, 'result': 'PASS'}
                try:
                    if case in CORE_FIXTURES:
                        core = args.runtime_dir / 'core'
                        fixture, implementation = CORE_FIXTURES[case]
                        binary = compile_fixture(fixture, '-I', core, core / implementation, '-lm')
                        expect(run([binary]), 0, b'')
                    elif case in MAC_JIT_CASES:
                        mode, stdout = MAC_JIT_CASES[case]
                        bundle = worker.parent / 'ELFRuntimeWorker.app'
                        probe = bundle / 'Contents/MacOS/ELFRuntimeWorker'
                        expect(run([probe, '--jit-probe', mode]), 0, stdout)
                        record['guest_page_size'] = 4096
                    elif case == MAC_SYSCALL_CASE:
                        binary = cross_compile_pie('syscall_entry_aarch64.S')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        record.update(check_syscall_veneer([worker, 'run', binary]))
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
                        command = [worker, 'run', binary] if args.backend == 'macos-runtime' else [binary]
                        expect(run(command), 0, b'epoll/eventfd: wake, timeout, pipes and FD reuse OK\n')
                    elif case == PROC_FD_REOPEN_CASE:
                        source = 'proc_fd_reopen.c'
                        if windows:
                            binary = args.windows_dir / 'proc_fd_reopen_x86_64.elf'
                        elif args.backend == 'macos-runtime':
                            binary = cross_compile_pie(source)
                        else:
                            binary = args.proc_fd_reopen_elf or compile_fixture(
                                source, '-nostdlib', '-ffreestanding', '-fno-stack-protector', '-fPIE', '-pie',
                                '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                            command = [binary]
                        record['fixture_sha256'] = file_sha256(binary)
                        local = b'proc fd reopen: rights, offsets and shared data OK\n'
                        transferred = local + b'proc fd reopen: SCM_RIGHTS child OK\n'
                        if args.backend == 'macos-runtime':
                            expect(run([worker, 'run', binary]), 0, local)
                            with tempfile.TemporaryDirectory(prefix='elfrun-proc-fd-', dir='/private/tmp') as folder:
                                root = Path(folder) / 'root'
                                root.mkdir()
                                shutil.copy2(binary, root / 'probe')
                                control = Path(folder) / 'control.sock'
                                supervisors = []
                                try:
                                    start_instance(worker, root, control, supervisors)
                                    expect(run([worker, 'run', '--instance', control, '/probe']), 0, transferred)
                                    expect(run([worker, 'instance-stop', control]), 0)
                                finally:
                                    clean_instances(supervisors)
                        elif windows:
                            expect(windows_desktop_fixture(args, '/proc_fd_reopen'), 0, transferred)
                        else:
                            expect(run(command), 0, transferred)
                    elif case == X86_FD_EVENTS_CASE:
                        if windows:
                            binary = args.windows_dir / 'fd_events_x86_64.elf'
                            command = [*windows, 'run', binary]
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
                            command = [*windows, 'run', binary]
                        elif args.backend == 'macos-runtime':
                            binary = args.vdso_elf or cross_compile_pie('vdso.c')
                            command = [worker, 'run', binary]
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
                        command = [worker, 'run', binary] if worker else [binary]
                        record['fixture_sha256'] = file_sha256(binary)
                        expect(run(command), 0, b'UDP IPv4/IPv6 datagrams OK\n')
                    elif case == CLAUDE_INSTALL_CASE:
                        record.update(check_claude_install(worker, args.rootfs, args.dns_config))
                    elif case == TCP_HTTP_CASE:
                        if windows:
                            binary = args.windows_dir / 'tcp_http_x86_64.elf'
                            command = [*windows, 'run', '--network', binary]
                        elif args.backend == 'macos-runtime':
                            binary = args.tcp_elf or cross_compile_pie('tcp_http.c')
                            command = [worker, 'run', binary]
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
                        record['fixture_sha256'] = file_sha256(binary)
                        command = [worker, 'run', binary] if macos else [binary]
                        expect(run(command, b'Z'), 0, b'fixed ELF kept its guest addresses\n')
                        stats_env = clean_environment(ELFRUN_SYSCALL_STATS='1')
                        budget = run([*command, 'thread-budget'], environment=stats_env)
                        expect(budget, 0, b'')
                        folded = re.search(rb'translated folded_branches=(\d+)', budget.stderr)
                        if folded:
                            record['folded_branches'] = int(folded[1])
                            require(record['folded_branches'] > 0, 'the thread fixture did not fold a branch')
                        for mode in ('protection', 'boundary', 'noexec', 'xpage-noexec'):
                            protected = run([*command, mode], environment=stats_env)
                            expect(protected, 139 if macos else -11, None if mode == 'protection' else b'')
                            if mode == 'protection':
                                require(len(protected.stdout) == 8, 'missing expected guest fault PC')
                            if macos:
                                require(b'elfrun: translated ARM64 stopped' in protected.stderr,
                                        f'{mode} must fault in the guest translator')
                                if mode == 'protection':
                                    guest_pc, = struct.unpack('<Q', protected.stdout)
                                    require(f'elfrun: translated ARM64 stopped at {guest_pc:#x} '.encode()
                                            in protected.stderr, 'the store fault must restore its exact guest PC')
                                if mode == 'xpage-noexec':
                                    require(b'UC_ERR_FETCH_PROT' in protected.stderr,
                                            'the warm cross-page branch must fault when it fetches RW code')
                            if mode == 'protection' and folded:
                                protection_folds = re.search(rb'translated folded_branches=(\d+)', protected.stderr)
                                require(protection_folds and int(protection_folds[1]) > 0,
                                        'the protection fixture did not fold its branch before faulting')
                        expect(run([*command, 'lookup-page'], environment=stats_env), 0, b'')
                        stores = run([*command, 'stores'], environment=stats_env)
                        expect(stores, 0, b'')
                        invalidation = re.search(rb'translated RWX writes=(\d+) invalidated_blocks=(\d+)',
                                                 stores.stderr)
                        if invalidation:
                            writes, blocks = map(int, invalidation.groups())
                            require(writes > 0 and blocks > 0, 'rewriting cached RWX code must invalidate a block')
                            record.update(rwx_write_checks=writes, invalidated_blocks=blocks)
                        pairs = run([*command, 'good-pair'], environment=stats_env)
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
                        for mode, access in (('jump-load-fault', 'READ'), ('kill-store-fault', 'WRITE')):
                            fault = run([*command, mode], environment=stats_env)
                            expect(fault, 139 if macos else -11)
                            require(len(fault.stdout) == 16, f'{mode} did not report the pair PC and fault address')
                            if macos:
                                pc, address = struct.unpack('<QQ', fault.stdout)
                                location = f'elfrun: translated ARM64 stopped at {pc:#x} (address {address:#x})'
                                require(location.encode() in fault.stderr,
                                        f'{mode} must restore the pair instruction PC and fault on the second access')
                                require(f'UC_ERR_{access}_'.encode() in fault.stderr,
                                        f'{mode} must report a guest {access.lower()} fault')
                        pair_rwx = run([*command, 'vm-pair-rwx'], environment=stats_env)
                        expect(pair_rwx, 0, b'')
                        if invalidation:
                            pair_invalidation = re.search(rb'translated RWX writes=(\d+) invalidated_blocks=(\d+)',
                                                          pair_rwx.stderr)
                            require(pair_invalidation, 'missing counts for writes through the executable mapping')
                            pair_writes, pair_blocks = map(int, pair_invalidation.groups())
                            require(pair_writes >= 2 and pair_blocks > 0,
                                    'the pair must check both writes and invalidate cached code')
                            record.update(pair_rwx_write_checks=pair_writes, pair_invalidated_blocks=pair_blocks)
                        trace_pattern = (rb'translated traces samples=(\d+) promotions=(\d+) compiled=(\d+) '
                                         rb'side_exits=(\d+) demotions=(\d+)')
                        trace_env = stats_env | {'ELFRUN_HOT_TRACES': '1'}
                        for mode in ('hot-trace', 'alternating'):
                            result = run([*command, mode], environment=trace_env)
                            expect(result, 0, b'')
                            trace = re.search(trace_pattern, result.stderr)
                            if not trace:
                                continue
                            samples, promotions, compiled, side_exits, demotions = map(int, trace.groups())
                            if mode == 'hot-trace':
                                require(promotions >= 4 and compiled > promotions and side_exits >= 16 and demotions > 0,
                                        f'trace did not retrain or recompile after an RWX write: {trace.groups()!r}')
                                record.update(trace_samples=samples, trace_promotions=promotions,
                                              trace_compilations=compiled, trace_side_exits=side_exits,
                                              trace_demotions=demotions)
                            else:
                                require(0 < samples <= 16 and promotions == compiled == side_exits == demotions == 0,
                                        f'balanced branch should finish training without a trace: {trace.groups()!r}')
                                record['balanced_trace_samples'] = samples
                        if macos:
                            expect(run([*command, 'raw-svc']), 132, b'')
                            record['sandbox'] = 'App Sandbox'
                            if 'trace_promotions' in record:
                                with tempfile.TemporaryDirectory(prefix='elfrun-trace-', dir='/private/tmp') as temporary_root:
                                    root = Path(temporary_root)
                                    shutil.copy2(binary, root / 'guest')
                                    control = root / 'control.sock'
                                    supervisors = []
                                    try:
                                        start_instance(worker, root, control, supervisors)
                                        cmd = [worker, 'run', '--instance', control, '/guest', 'hot-trace']
                                        result = run(cmd, environment=trace_env)
                                        expect(result, 0, b'')
                                        require(re.search(trace_pattern, result.stderr),
                                                'instance did not forward the trace option')
                                    finally:
                                        clean_instances(supervisors)
                    elif case == NATIVE_REBASE_CASE:
                        source = 'native_rebase_aarch64.S'
                        lazy = cross_compile_pie(source, fixed=True)
                        eager = cross_compile_pie(source, fixed=True, link_flags=('--emit-relocs',))
                        environment = clean_environment(ELFRUN_NATIVE_REBASE='1', ELFRUN_TRACE='1')
                        for binary, fixups, misses in ((eager, 4, False), (lazy, 1, True)):
                            check_fixed_binary(binary)
                            translated = run([worker, 'run', binary])
                            expect(translated, 0, b'')
                            require(not translated.stderr, 'ordinary fixed ELF unexpectedly used native rebase')
                            result = run([worker, 'run', binary], environment=environment)
                            expect(result, 0, b'')
                            require(f' fixups={fixups}\n'.encode() in result.stderr, 'native rebase did not run')
                            for marker in (b'native rebase data:', b'native rebase pair:', b'native rebase branch:'):
                                require((marker in result.stderr) == misses, f'unexpected {marker!r} replay')
                            for mode in ('protection', 'boundary'):
                                protected = run([worker, 'run', binary, mode], environment=environment)
                                expect(protected, 139, b'')
                                require(b'elfrun fault signal=' in protected.stderr, f'{mode} did not fault')
                            expect(run([worker, 'run', binary, 'raw'], environment=environment), 133, b'')
                        invalid = eager.with_name('native-rebase-invalid.elf')
                        malformed = bytearray(eager.read_bytes())
                        struct.pack_into('<H', malformed, 58, 0)  # e_shentsize
                        invalid.write_bytes(malformed)
                        invalid.chmod(0o755)
                        deferred = run([worker, 'run', invalid], environment=environment)
                        expect(deferred, 0, b'')
                        require(b'native rebase deferred: invalid ELF section table' in deferred.stderr,
                                'malformed relocation metadata did not select translated execution')
                        with tempfile.TemporaryDirectory(prefix='elfrun-rebase-', dir='/private/tmp') as temporary_root:
                            root = Path(temporary_root)
                            shutil.copy2(eager, root / 'guest')
                            control = root / 'control.sock'
                            supervisors = []
                            try:
                                start_instance(worker, root, control, supervisors)
                                result = run([worker, 'run', '--instance', control, '/guest'], environment=environment)
                                expect(result, 0, b'')
                                require(b' fixups=4\n' in result.stderr, 'instance did not route native rebase')
                            finally:
                                clean_instances(supervisors)
                        record.update(fixture_sha256=file_sha256(lazy), static_reloc_sha256=file_sha256(eager),
                                      sandbox='App Sandbox')
                    elif case == FIXED_AOT_CASE:
                        source = 'fixed_aot_aarch64.S'
                        if worker:
                            binary = cross_compile_pie(source, fixed=True)
                            variant = cross_compile_pie(source, fixed=True, defines=('AOT_ZERO_VARIANT',))
                        else:
                            flags = ('-nostdlib', '-no-pie', '-Wl,-Ttext-segment=0x200000,-z,max-page-size=16384')
                            binary = compile_fixture(source, *flags, output='fixed-aot')
                            variant = compile_fixture(source, *flags, '-DAOT_ZERO_VARIANT', output='fixed-aot-variant')
                        check_fixed_binary(binary)
                        check_fixed_binary(variant)
                        record['fixture_sha256'] = file_sha256(binary)
                        record['variant_sha256'] = file_sha256(variant)
                        record.update(check_fixed_aot(binary, variant, worker))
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
                            command = [*windows, 'run', binary]
                        elif args.backend == 'macos-runtime':
                            command = [worker, 'run', binary]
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
                        command = ([worker, 'run', '--rootfs', args.rootfs] if args.backend == 'macos-runtime'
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
                            check_node_jit(command, (sources / 'node_v8_jit.cjs').read_text(), record, jitless_only,
                                           macos=bool(worker))
                    elif case in WINDOWS_NODE_CASES:
                        binary = args.rootfs / 'usr/bin/node'
                        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
                        require(digest == '450418725e4129ba7b7d9cef72fd4f2dcfc5302c4a12af67f3a08832a0aeb7c1',
                                'expected the stock Alpine x86-64 Node.js 22.23.5 ELF')
                        record['fixture_sha256'] = digest
                        network_option = ['--network'] if case == WINDOWS_NODE_HTTP_CASE else []
                        command = [*windows, 'run', *network_option, '--rootfs', args.windows_dir / 'node-rootfs.bin',
                                   '--interp', X86_MUSL_PATH, fixture.interpreter, '--argv0', '/usr/bin/node', binary]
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
                        command = [worker, 'run', binary] if macos else [binary]
                        record.update(check_elf_jit_shadow(command, macos))
                    elif case == ELF_JIT_BATCH:
                        source = 'jit_publish_batch_aarch64.c'
                        macos = args.backend == 'macos-runtime'
                        binary = cross_compile_pie(source) if macos else compile_fixture(
                            source, '-ffreestanding', '-ffixed-x18', '-fno-stack-protector', '-mno-outline-atomics', '-fPIE',
                            '-nostdlib', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        command = [worker, 'run', binary] if macos else [binary]
                        record.update(check_elf_jit_batch(command, macos))
                        growth_defines = ('BATCH_EPOCHS=400', 'BATCH_CALLS=64')
                        growth = cross_compile_pie(source, defines=growth_defines) if macos else compile_fixture(
                            source, '-ffreestanding', '-ffixed-x18', '-fno-stack-protector', '-mno-outline-atomics',
                            '-fPIE', '-nostdlib', '-pie', '-Wl,--no-dynamic-linker,-z,max-page-size=16384',
                            *[f'-D{value}' for value in growth_defines], output='batch-growth')
                        growth_command = [worker, 'run', growth] if macos else [growth]
                        record['cache_growth'] = check_elf_jit_batch(growth_command, macos, epochs=400, calls=64)
                        if macos:
                            distant = cross_compile_pie(source, defines=('BATCH_FAR_BSS',))
                            record['large_bss'] = check_elf_jit_batch([worker, 'run', distant], True)['publisher_modes']
                    elif case in ELF_JIT_CASES:
                        source = 'jit_alias_aarch64.S'
                        if host_arch != 'aarch64':
                            record.update(result='SKIP', detail='ELF JIT fixture requires AArch64')
                        else:
                            if args.backend == 'macos-runtime':
                                binary = cross_compile_pie(source)
                                command = [worker, 'run', binary]
                            else:
                                binary = compile_fixture(source, '-nostdlib', '-pie',
                                                         '-Wl,--no-dynamic-linker,-z,max-page-size=16384')
                                command = [binary]
                            record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                            record['guest_page_size'] = 4096
                            record.update(check_elf_jit(case, command, args.backend == 'macos-runtime'))
                    elif args.backend == 'windows-runtime' and case in WINDOWS_ALPINE_CASES:
                        record.update(check_windows_alpine(case, windows, args.windows_dir, fixture))
                    elif case in ABI_CASES:
                        if args.backend == 'macos-poc':
                            for executable in (args.poc_dir / 'run', worker):
                                try:
                                    check_abi(case, lambda a, p: guest(a, p, executable), fixture.architecture)
                                except AssertionError as error:
                                    raise AssertionError(f'{executable.name}: {error}') from error
                        else:
                            check_abi(case, guest, fixture.architecture)
                    elif case in ALPINE_CASES:
                        command = ([worker, 'run', '--rootfs', args.rootfs] if args.backend == 'macos-runtime'
                                   else ['chroot', args.rootfs])
                        check_alpine(case, command, (args.rootfs / 'etc/alpine-release').read_bytes())
                    elif case in ALPINE_MAC_ONLY:
                        check_rootfs_boundary(case, worker, fixture, args.control_dir)
                    elif case in ('loader.static-pie-x86-64', 'process.exec-x86-64'):
                        if args.backend == 'windows-runtime':
                            binary = args.windows_dir / 'static_entry_x86_64.elf'
                            command = [*windows, 'run', binary]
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
                    elif case == SESSION_TREE_CASE:
                        binary = compile_fixture('session_process_tree.c', '-static-pie', '-pthread', '-O2')
                        sequence = Path(temporary) / 'session-sequence'
                        sequence.write_bytes(b'ABCDE')
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        result = run([binary, sequence], cwd=temporary)
                        ready = re.match(rb'session baseline ready parent=(\d+) child=(\d+) threads=4\n', result.stdout)
                        require(ready is not None and ready[1] != ready[2],
                                f'missing distinct parent and child PIDs: {result.stdout!r}, {result.stderr!r}')
                        expect(result, 0, ready[0] + b'session baseline: TLS, shared offset, pipe, memory and wait passed\n')
                    elif case in ('memory.red-zone-x86-64', 'rewrite.generated-code-x86-64'):
                        name = ('red_zone_x86_64' if case == 'memory.red-zone-x86-64' else 'generated_code_x86_64')
                        if args.backend == 'windows-runtime':
                            binary = args.windows_dir / f'{name}.elf'
                            command = [*windows, 'run', binary]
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
                            command = [*windows, 'run', binary, mode]
                        else:
                            binary = compile_fixture('thread_tls_x86_64.S', '-nostdlib', '-pie',
                                                     '-Wl,--no-dynamic-linker,-z,max-page-size=4096')
                            command = [binary, mode]
                        record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                        expect(run(command), 46, stdout)
                    elif case == 'isolation.windows-appcontainer':
                        check_windows_isolation(args.windows_dir / 'elfrun.exe', args.control_dir or Path.home())
                    elif case in THREAD_CASES:
                        source, mode, stdout = THREAD_CASES[case]
                        arguments = [] if mode is None else [mode]
                        if args.thread_fixtures:
                            name = Path(source).stem
                            binary = args.thread_fixtures / f'{name}.elf'
                            record['fixture_sha256'] = hashlib.sha256(binary.read_bytes()).hexdigest()
                            if thread_root:
                                command = [worker, 'run', '--rootfs', thread_root, f'/{binary.name}', *arguments]
                                expect(run(command), 0, stdout)
                            elif worker:
                                command = with_fds([worker, '--thread-fixture', name, *arguments],
                                                   binary, fixture.interpreter)
                                expect(run(command, cwd=worker.parent), 0, stdout)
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
                            command = [worker, 'run', binary] if args.backend == 'macos-runtime' else [binary]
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
                    elif case == 'rewrite.x18-interrupt':
                        record.update(check_interrupt(args.poc_dir))
                    elif args.backend == 'macos-runtime':
                        source = 'raw_darwin_aarch64.S'
                        probe = cross_compile_pie(source)
                        control = compile_fixture(source, output='raw-darwin-control')
                        check_runtime_isolation(case, worker, control, probe, args.control_dir)
                    else:
                        record.update(check_isolation(args.poc_dir, worker, args.control_dir))
                except (AssertionError, OSError, json.JSONDecodeError, subprocess.TimeoutExpired) as error:
                    record.update(result='FAIL', detail=str(error))
                detail = ' ' + record['detail'] if 'detail' in record else ''
                print(f"{record['result']} {case} [{trial}/{args.repeat}]{detail}", flush=True)
                results.append(record)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--backend', choices=('macos-poc', 'macos-runtime', 'windows-runtime', 'linux-native'))
    parser.add_argument('--rootfs', type=lambda path: Path(path).resolve())
    parser.add_argument('--poc-dir', type=lambda path: Path(path).resolve())
    parser.add_argument('--control-dir', type=lambda path: Path(path).resolve())
    parser.add_argument('--thread-fixtures', type=lambda path: Path(path).resolve(),
                        help='use matching prebuilt musl thread ELF files on both backends')
    parser.add_argument('--runtime-dir', type=lambda path: Path(path).resolve(),
                        default=Path(__file__).resolve().parents[3] / 'runtime/legacy')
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
    parser.add_argument('--unicorn', type=lambda path: Path(path).resolve(),
                        help='ARM64 Unicorn installation containing headers and a static library')
    parser.add_argument('--fixed-elf', type=lambda path: Path(path).resolve(),
                        help='reuse the exact fixed-address ARM64 fixture')
    parser.add_argument('--claude-elf', type=lambda path: Path(path).resolve(),
                        help='official Linux ARM64 musl Claude Code ELF')
    parser.add_argument('--vfs-elf', type=lambda path: Path(path).resolve(),
                        help='prebuilt Alpine AArch64 vfs_install.c executable')
    parser.add_argument('--gvisor-elf', type=lambda path: Path(path).resolve(),
                        help='prebuilt gVisor common-suite ELF for the selected backend')
    parser.add_argument('--proc-fd-reopen-elf', type=lambda path: Path(path).resolve(),
                        help='reuse a prebuilt fd.proc-reopen ELF on linux-native')
    parser.add_argument('--windows-dir', type=lambda path: Path(path).resolve(),
                        help='directory with elfrun.exe and its matching x86-64 smoke ELF')
    parser.add_argument('--crossover-wine', type=lambda path: Path(path).resolve(),
                        help='run the Windows engine test executable with this CrossOver Wine binary')
    parser.add_argument('--crossover-bottle', help='CrossOver bottle name or absolute path')
    parser.add_argument('--linux-chroot', action='store_true',
                        help='run Alpine rootfs cases using native Linux chroot with --rootfs')
    parser.add_argument('--case', action='append',
                        choices=(ABI_CASES + MAC_CASES + NATIVE_CASES + tuple(THREAD_CASES)
                                 + ('isolation.inherited-fd',) + ALPINE_CASES + ALPINE_MAC_ONLY
                                 + X86_LINUX_CASES + tuple(MAC_JIT_CASES) + ELF_JIT_CASES
                                 + (ELF_JIT_SHADOW, ELF_JIT_BATCH, MAC_SYSCALL_CASE, FIXED_ELF_CASE, FIXED_AOT_CASE,
                                    CLAUDE_VERSION_CASE, NATIVE_REBASE_CASE)
                                 + NODE_CASES + WINDOWS_NODE_CASES + PYTHON_CASES + CLI_CASES
                                 + (FD_EVENTS_CASE, PROC_FD_REOPEN_CASE, TCP_HTTP_CASE, UDP_CASE, INSTANCE_CASE, VFS_INSTALL_CASE, GVISOR_COMMON_CASE, WINDOWS_ISOLATION_CASE,
                                    CLAUDE_INSTALL_CASE, WINDOWS_PROC_CASE,
                                    'loader.interpreter-handle-x86-64')))
    parser.add_argument('--cc', default='cc', help='native compiler executable')
    parser.add_argument('--list', action='store_true', help='show backend coverage')
    parser.add_argument('--repeat', type=int, default=1)
    parser.add_argument('--json', type=Path, help='write results to this path')
    args = parser.parse_args()
    if args.list:
        print(f'{TCP_HTTP_CASE}\tlinux-native, macos-runtime, windows-runtime')
        print(f'{UDP_CASE}\tlinux-native, macos-runtime (AArch64)')
        print(f'{CLAUDE_INSTALL_CASE}\tmacos-runtime (live HTTPS, Alpine install-tools rootfs, --unicorn)')
        print(f'{INSTANCE_CASE}\tmacos-runtime, linux-native (with chroot permission)')
        print(f'{VFS_INSTALL_CASE}\tmacos-runtime (with --rootfs and --vfs-elf)')
        print(f'{FIXED_ELF_CASE}\tmacos-runtime (with --unicorn), linux-native (AArch64)')
        print(f'{FIXED_AOT_CASE}\tmacos-runtime (with --unicorn), linux-native (AArch64)')
        print(f'{NATIVE_REBASE_CASE}\tmacos-runtime (with --unicorn)')
        print(f'{CLAUDE_VERSION_CASE}\tmacos-runtime (with --unicorn), linux-native (with --linux-chroot)')
        print(f'{GVISOR_COMMON_CASE}\tlinux-native, macos-runtime, windows-runtime (with --gvisor-elf)')
        for case in ABI_CASES:
            print(f'{case}\tmacos-poc, macos-runtime, windows-runtime, linux-native (with rootfs)')
        for case in MAC_CASES:
            backend = 'macos-poc, macos-runtime' if case == 'isolation.raw-open' else 'macos-poc'
            print(f'{case}\t{backend}')
        for case in NATIVE_CASES:
            backend = 'linux-native'
            if case == VDSO_CASE:
                backend += ', macos-runtime, windows-runtime'
            if case in ('loader.static-entry', 'loader.static-pie'):
                backend += ' (AArch64)'
            if case == 'loader.static-pie' or case in CORE_FIXTURES:
                backend += ', macos-runtime'
            print(f'{case}\t{backend}')
        print('isolation.inherited-fd\tmacos-runtime')
        for case in MAC_JIT_CASES:
            print(f'{case}\tmacos-runtime (16 KiB host pages)')
        print(f'{ELF_JIT_ALIAS}\tmacos-runtime, linux-native (AArch64)')
        print(f'{ELF_JIT_THREADS}\tmacos-runtime (AArch64)')
        print(f'{ELF_JIT_HOT}\tmacos-runtime (AArch64)')
        print(f'{ELF_JIT_SHADOW}\tmacos-runtime, linux-native (AArch64)')
        print(f'{ELF_JIT_BATCH}\tmacos-runtime, linux-native (AArch64)')
        print(f'{MAC_SYSCALL_CASE}\tmacos-runtime (AArch64)')
        print(f'{FD_EVENTS_CASE}\tmacos-runtime, linux-native (AArch64)')
        print(f'{PROC_FD_REOPEN_CASE}\tmacos-runtime, linux-native (AArch64 and x86-64), windows-runtime')
        for case in NODE_CASES:
            print(f'{case}\tmacos-runtime, linux-native (opt-in, AArch64 Node rootfs)')
        for case in PYTHON_CASES:
            print(f'{case}\tmacos-runtime, windows-runtime, linux-native (opt-in, Alpine python3 rootfs)')
        for case in CLI_CASES:
            print(f'{case}\tmacos-runtime, windows-runtime, linux-native (opt-in, Alpine CLI rootfs)')
        for case in THREAD_CASES:
            windows = ', windows-runtime (with rootfs)' if case == 'thread.pthread-tls-join' else ''
            macos = ', macos-runtime (prebuilt musl fixtures)' if case in MUSL_THREAD_CASES else ''
            print(f'{case}\tlinux-native, macos-poc (prebuilt fixtures){macos}{windows}')
        for case in ALPINE_CASES:
            print(f'{case}\tmacos-runtime (with rootfs), linux-native (with chroot)')
        for case in ALPINE_MAC_ONLY:
            print(f'{case}\tmacos-runtime (with rootfs)')
        for case in X86_SHARED_CASES:
            print(f'{case}\twindows-runtime, linux-native (x86-64)')
        print('process.fork-x86-64\tlinux-native (x86-64)')
        print('isolation.windows-appcontainer\twindows-runtime')
        print('loader.interpreter-handle-x86-64\twindows-runtime (with rootfs)')
        print(f'{WINDOWS_PROC_CASE}\twindows-runtime (with rootfs)')
        for case in WINDOWS_NODE_CASES:
            print(f'{case}\twindows-runtime (with --nodejs build and x86-64 rootfs)')
        return 0
    if not args.backend:
        parser.error('select --backend or --list')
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
    install_selected = CLAUDE_INSTALL_CASE in (args.case or ())
    if install_selected and (args.backend != 'macos-runtime' or not args.rootfs or not args.unicorn):
        parser.error('app.claude-install-arm64 requires macos-runtime with --rootfs and --unicorn')
    if UDP_CASE in (args.case or ()) and args.backend not in ('macos-runtime', 'linux-native'):
        parser.error('net.udp-arm64 requires macos-runtime or linux-native')
    fixed_selected = bool(set(args.case or ()) & {FIXED_ELF_CASE, FIXED_AOT_CASE, CLAUDE_VERSION_CASE, CLAUDE_INSTALL_CASE})
    if fixed_selected and (host_arch != 'aarch64' or args.backend not in ('macos-runtime', 'linux-native')
                           or (args.backend == 'macos-runtime' and not args.unicorn)):
        parser.error('fixed ARM64 cases require linux-native or macos-runtime with --unicorn')
    if NATIVE_REBASE_CASE in (args.case or ()) and (
            args.backend != 'macos-runtime' or host_arch != 'aarch64' or not args.unicorn):
        parser.error('native rebase requires macos-runtime with ARM64 --unicorn')
    if CLAUDE_VERSION_CASE in (args.case or ()) and (
            not args.claude_elf or not args.rootfs or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('app.claude-version-arm64 requires --claude-elf and --rootfs (with --linux-chroot on Linux)')
    if set(args.case or ()) & {FD_EVENTS_CASE, ELF_JIT_SHADOW, ELF_JIT_BATCH, UDP_CASE} and host_arch != 'aarch64':
        parser.error('the selected FD or JIT shadow fixture requires AArch64')
    node_selected = any(case in NODE_CASES for case in (args.case or ()))
    python_selected = any(case in PYTHON_CASES for case in (args.case or ()))
    cli_selected = any(case in CLI_CASES for case in (args.case or ()))
    crossover = bool(args.crossover_wine)
    if (crossover != bool(args.crossover_bottle) or
            (crossover and (args.backend != 'windows-runtime' or sys.platform != 'darwin'))):
        parser.error('supply both CrossOver options with windows-runtime on macOS')
    if set(args.case or ()) & set(WINDOWS_NODE_CASES) and (args.backend != 'windows-runtime' or not args.rootfs):
        parser.error('Windows Node cases require windows-runtime and an x86-64 --rootfs with Node')
    if GVISOR_COMMON_CASE in (args.case or ()) and (not args.gvisor_elf or args.backend == 'macos-poc'):
        parser.error('gvisor.common requires --gvisor-elf on Linux or a runtime worker')
    if node_selected and (host_arch != 'aarch64' or not args.rootfs
                          or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('Node cases require an AArch64 --rootfs with Node and --linux-chroot on Linux')
    if python_selected and (not args.rootfs or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('Python cases require an Alpine --rootfs with python3 and --linux-chroot on Linux')
    if cli_selected and (not args.rootfs or args.backend == 'macos-poc'
                         or (args.backend == 'linux-native' and not args.linux_chroot)):
        parser.error('CLI cases require an Alpine --rootfs with ripgrep, Vim and tmux and --linux-chroot on Linux')
    if args.backend == 'macos-poc':
        if not (args.poc_dir and args.control_dir and args.rootfs):
            parser.error('macos-poc requires --poc-dir, --control-dir and --rootfs')
        if set(args.case or ()) - set(ABI_CASES + MAC_CASES + tuple(THREAD_CASES)):
            parser.error('the selected fixtures are unavailable on macos-poc')
        if not args.thread_fixtures and set(args.case or ()) & set(THREAD_CASES):
            parser.error('macos-poc thread cases require --thread-fixtures')
        cases = args.case or (ABI_CASES + MAC_CASES + (tuple(THREAD_CASES) if args.thread_fixtures else ()))
    elif args.backend == 'macos-runtime':
        alpine = ABI_CASES + ALPINE_CASES + ALPINE_MAC_ONLY if args.rootfs else ()
        available = RUNTIME_MAC_CASES + alpine + (MUSL_THREAD_CASES if args.thread_fixtures else ())
        cases = args.case or available
        choices = (available + NODE_CASES + PYTHON_CASES + CLI_CASES
                   + (GVISOR_COMMON_CASE, TCP_HTTP_CASE, INSTANCE_CASE, VFS_INSTALL_CASE,
                      FIXED_ELF_CASE, FIXED_AOT_CASE, CLAUDE_VERSION_CASE, CLAUDE_INSTALL_CASE, UDP_CASE, NATIVE_REBASE_CASE))
        if set(cases) - set(choices):
            parser.error('the selected fixtures are unavailable on macos-runtime')
        if set(cases) & set(('isolation.raw-open', 'isolation.inherited-fd') + ALPINE_MAC_ONLY) and not args.control_dir:
            parser.error('macos-runtime isolation tests require --control-dir')
    elif args.backend == 'windows-runtime':
        available = (WINDOWS_ENGINE_CASES if crossover else WINDOWS_CASES) + (
            WINDOWS_ALPINE_CASES if args.rootfs else ())
        cases = args.case or available
        if (set(cases) - set(available + WINDOWS_NODE_CASES + PYTHON_CASES + CLI_CASES + (GVISOR_COMMON_CASE, TCP_HTTP_CASE))
                or not args.windows_dir):
            parser.error('select Windows cases and supply --windows-dir')
    else:
        runtime_only = (MAC_CASES + tuple(MAC_JIT_CASES) + ALPINE_MAC_ONLY
                        + ('isolation.inherited-fd', WINDOWS_ISOLATION_CASE, 'loader.interpreter-handle-x86-64',
                           ELF_JIT_THREADS, ELF_JIT_HOT, MAC_SYSCALL_CASE))
        if set(args.case or ()) & set(runtime_only):
            parser.error('the selected tests require a macOS or Windows runtime backend')
        if set(X86_LINUX_CASES) & set(args.case or ()) and host_arch != 'x86_64':
            parser.error('the selected fixtures require native x86-64 Linux')
        if not args.linux_chroot and set(args.case or ()) & set(ALPINE_CASES):
            parser.error('Alpine Linux rootfs cases require --linux-chroot')
        cases = args.case or ((ABI_CASES if args.rootfs else ()) + NATIVE_CASES + (PROC_FD_REOPEN_CASE,) + tuple(THREAD_CASES)
                              + (ALPINE_CASES if args.linux_chroot else ())
                              + ((ELF_JIT_ALIAS, ELF_JIT_SHADOW, ELF_JIT_BATCH, FD_EVENTS_CASE)
                                 if host_arch == 'aarch64' else ())
                              + (X86_LINUX_CASES if host_arch == 'x86_64' else ()))
        if not args.rootfs and set(cases) & set(ABI_CASES):
            parser.error('selected BusyBox cases require --rootfs')
    try:
        if args.backend.startswith('macos-'):
            require(sys.platform == 'darwin' and host_arch == 'aarch64', 'the macOS backend requires Apple Silicon')
        elif args.backend == 'windows-runtime':
            require(crossover or (sys.platform == 'win32' and host_arch in ('x86_64', 'aarch64')),
                    'windows-runtime requires 64-bit Windows')
        else:
            require(sys.platform.startswith('linux'), 'linux-native requires a Linux host')
            if args.linux_chroot or INSTANCE_CASE in cases:
                require(os.geteuid() == 0, '--linux-chroot requires root in the Linux test environment')
        fixture = find_fixture(args.rootfs) if args.rootfs else None
        if args.backend == 'macos-poc':
            macos_fixture(args.rootfs, fixture)
            with sandboxed_worker(args.poc_dir) as worker:
                results = execute(args, cases, fixture, host_arch, worker)
        elif args.backend == 'macos-runtime':
            jit_probe = any(case in MAC_JIT_CASES for case in cases)
            with runtime_launcher(args.runtime_dir, args.rootfs, jit_probe, node_selected,
                                  args.thread_fixtures, network=bool(set(cases) & {TCP_HTTP_CASE, NODE_HTTP_CASE, UDP_CASE, CLAUDE_INSTALL_CASE}),
                                  python_profile=python_selected, cli_profile=cli_selected,
                                  test_elf=args.vfs_elf, unicorn=args.unicorn, install_tools=install_selected) as launcher:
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
                  'guest_arch': ('x86_64' if args.backend == 'windows-runtime' else
                                 fixture.architecture if fixture else host_arch), 'results': results}
        if crossover:
            report['windows_runner'] = 'CrossOver engine test'
        if args.json:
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
