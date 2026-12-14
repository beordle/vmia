#!/usr/bin/env python3
"""Run shared ELF probes on one execution path and update the platform statistics."""

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import platform as host
import re
import shutil
import subprocess
import sys
import tempfile
import time

from baseline import atomic_write, record_report, render
from go_fixtures import GO_ENV, GO_WORKLOADS, fixture_path as go_fixture_path
from macos_x64_wine import cold_start_timeout
from provenance import REPOSITORY, clean_revision, finished_run
from serial_probe import check_serial_hardware, check_serial_pair, check_serial_pty
from backends import windows_run
from suite import CrossOver, check_windows_isolation, check_x86_generated_code, check_x86_red_zone
from suite import check_x86_static, clean_environment, expect, file_sha256, macos_program, run


FIXTURES = Path(__file__).resolve().parent / 'fixtures'
WINE_CHECKS = {'wine.cmd': 'cmd', 'wine.eventlog': 'eventlog', 'wine.defaultinstall': 'install',
               'wine.wow64': 'wow64', 'wine.wow64-unicode': 'wow64-unicode'}
DIRECTORY_COOKIES = 'fs.directory-cookies'
PIPE_WAKE = 'fd.pipe-wake'
PIPE_SIGNAL = 'fd.pipe-signal'
MMAP_NOREPLACE = 'memory.mmap-noreplace'
X86_COMPAT_ATOMICS = 'thread.x86-compat-atomics'
X86_COMPAT_MUTABLE_CODE = 'rewrite.x86-compat-mutable-code'
PROC_THREAD_TIMES = 'proc.thread-times'
PTRACE_TASKS = 'process.ptrace-tasks'
PTRACE_SYSCALLS = 'process.ptrace-syscalls'
STRACE_FOLLOW = 'process.strace-follow'
PERF_TRACE = 'process.perf-trace'
HOST_LOCK_PEER = 'fd.posix-lock-host-peer'
TIMERFD_ONE_SHOT = 'fd.timerfd-one-shot'
TIMERFD_PERIODIC = 'fd.timerfd-periodic'
NANOSLEEP = 'clock.nanosleep'
CLOCK_NANOSLEEP_ABSOLUTE = 'clock.nanosleep-absolute'
ITIMER_REAL = 'clock.itimer-real'
TARGETS = {
    'linux-native-x86_64': ('Linux', 'x86_64', 'x86_64'),
    'linux-native-aarch64': ('Linux', 'aarch64', 'aarch64'),
    'linux-worker-x86_64': ('Linux', 'x86_64', 'x86_64'),
    'macos-arm64': ('Darwin', 'aarch64', 'aarch64'),
    'macos-rosetta': ('Darwin', 'aarch64', 'x86_64'),
    'windows-crossover': ('Darwin', 'aarch64', 'x86_64'),
    'windows-x64': ('Windows', 'x86_64', 'x86_64'),
    'windows-arm64': ('Windows', 'aarch64', 'aarch64'),
    # vmia.wasm in Node, on any host Node runs on (system and machine None: not checked).
    'wasm-node-x86_64': (None, None, 'x86_64'),
}
NATIVE = ('linux-native-x86_64', 'linux-native-aarch64')
WASM = ('wasm-node-x86_64',)
NODE_EMBEDDER = REPOSITORY / 'runtime/embed/js/node.mjs'
# What vmia.wasm in Node cannot run at all, with the reason: recorded as NA (not applicable), never
# as a failure (refactor/49-results.md). Everything else in the lane runs and passes or fails.
WASM_NOT_APPLICABLE = {
    'devices.serial-pty': 'the Node embedder has no host serial ports',
    'devices.serial-pair': 'the Node embedder has no host serial ports',
    'devices.serial-usb': 'the Node embedder has no host serial ports',
    'fd.posix-lock-host-peer': 'no host process shares the guest\'s files: its root is a pack in memory',
    'isolation.host-boundary': 'the module reaches no host file system, only the packs it is handed',
}
SCOPE = REPOSITORY / 'tests/linux/scope.c'


@dataclass(frozen=True)
class Case:
    source: Path
    arguments: tuple = ()
    code: int = 0
    stdout: bytes | None = None
    suffix: bytes | None = None
    freestanding: bool = True
    timeout: int = 60
    windows_host_scratch: bool = False


COMMON = {
    'loader.vdso': Case(FIXTURES / 'vdso.c', stdout=b'vDSO versioned clocks and syscall parity OK\n'),
    'fd.epoll-eventfd': Case(FIXTURES / 'fd_events.c', stdout=b'epoll/eventfd: wake, timeout, pipes and FD reuse OK\n'),
    TIMERFD_ONE_SHOT: Case(FIXTURES / 'timerfd_gettime.c', ('one-shot',), freestanding=False),
    TIMERFD_PERIODIC: Case(FIXTURES / 'timerfd_gettime.c', ('periodic',), freestanding=False),
    NANOSLEEP: Case(FIXTURES / 'nanosleep.c', freestanding=False,
                    stdout=b'nanosleep waited and reported the remainder on interruption\n'),
    CLOCK_NANOSLEEP_ABSOLUTE: Case(FIXTURES / 'nanosleep.c', ('absolute',), freestanding=False,
                                   stdout=b'clock_nanosleep reached the absolute deadline and preserved remainder on interruption\n'),
    ITIMER_REAL: Case(FIXTURES / 'itimer_real.c', freestanding=False,
                     stdout=b'ITIMER_REAL belongs to the process and interrupts sleep with SIGALRM\n'),
    PIPE_WAKE: Case(FIXTURES / 'pipe_wake.c', freestanding=False, stdout=b'pipe replies and epoll wakeups OK\n'),
    'fd.pipe-async': Case(FIXTURES / 'pipe_async.c', freestanding=False,
                          stdout=b'pipe async signals followed the shared descriptions\n'),
    'fd.pipe-async-close': Case(FIXTURES / 'pipe_async_close.c', freestanding=False,
                                stdout=b'last pipe peers sent async signals on close and process death\n'),
    'fd.pipe-async-siginfo': Case(FIXTURES / 'pipe_async_siginfo.c', freestanding=False,
                                  stdout=b'pipe notifications kept their poll payload with POLL_IN and SI_SIGIO\n'),
    'fd.posix-lock-close': Case(FIXTURES / 'posix_lock_close.c', freestanding=False,
                                stdout=b'guest fd closure released POSIX locks and preserved OFD locks\n'),
    'fd.posix-lock-vfork-close': Case(FIXTURES / 'posix_lock_vfork.c', ('close',), freestanding=False,
                                      windows_host_scratch=True,
                                      stdout=b'vfork child closes preserved the parent POSIX lock\n'),
    'fd.posix-lock-vfork-owner': Case(FIXTURES / 'posix_lock_vfork.c', ('owner',), freestanding=False,
                                      windows_host_scratch=True,
                                      stdout=b'vfork child owned its POSIX lock and released it on exit\n'),
    'fd.posix-lock-vfork-exec': Case(FIXTURES / 'posix_lock_vfork.c', ('exec',), freestanding=False,
                                     windows_host_scratch=True,
                                     stdout=b'vfork child kept its own POSIX lock across exec and released it on exit\n'),
    'fd.posix-lock-vfork-exec-cloexec': Case(FIXTURES / 'posix_lock_vfork.c', ('exec-cloexec',), freestanding=False,
                                            windows_host_scratch=True,
                                            stdout=b'vfork exec closed an alias and released only the child POSIX lock\n'),
    'fd.posix-lock-vfork-exec-tmpfs': Case(FIXTURES / 'posix_lock_vfork.c', ('exec', '/dev/shm'), freestanding=False,
                                           stdout=b'vfork child kept its own POSIX lock across exec and released it on exit\n'),
    'fd.posix-lock-deadlock': Case(FIXTURES / 'posix_lock_deadlock.c', freestanding=False,
                                    stdout=b'POSIX lock cycle returned EDEADLK and original waiter finished\n'),
    'fd.posix-lock-interrupt': Case(FIXTURES / 'posix_lock_interrupt.c', freestanding=False,
                                     stdout=b'F_SETLKW returned EINTR or restarted according to the signal action\n'),
    'fd.posix-lock-range': Case(FIXTURES / 'posix_lock_range.c', freestanding=False,
                                 stdout=b'record lock bounds included the maximum file offset\n'),
    'fd.posix-lock-opath': Case(FIXTURES / 'posix_lock_opath.c', freestanding=False,
                                 stdout=b'O_PATH rejected lock operations and preserved locks on close\n'),
    'fd.fcntl-opath': Case(FIXTURES / 'fcntl_opath.c', freestanding=False,
                           stdout=b'fcntl checked path FD access and preserved descriptor operations\n'),
    'fd.opath-ioctl-getdents': Case(FIXTURES / 'opath_ioctl_getdents.c', freestanding=False,
                                   stdout=b'O_PATH kept path operations and rejected ioctl and getdents\n'),
    'fd.posix-lock-query': Case(FIXTURES / 'posix_lock_query.c', freestanding=False, windows_host_scratch=True,
                                 stdout=b'record lock queries preserved input fields and reported conflicting owners\n'),
    'fd.pipe-record-locks': Case(FIXTURES / 'pipe_record_locks.c', ('pipe',), freestanding=False,
                                 stdout=b'pipe inode locks followed the POSIX owner and open description lifetime\n'),
    'fd.fifo-record-locks': Case(FIXTURES / 'pipe_record_locks.c', ('fifo',), freestanding=False,
                                 stdout=b'pipe inode locks followed the POSIX owner and open description lifetime\n'),
    'fd.unix-record-locks': Case(FIXTURES / 'unix_record_locks.c', freestanding=False,
                                  stdout=b'AF_UNIX kept POSIX and OFD lock ownership across fork and rights transfer\n'),
    'fd.tmpfs-dir-record-locks': Case(FIXTURES / 'tmpfs_dir_record_locks.c', freestanding=False,
                                       stdout=b'tmpfs directory locks and offsets followed their owners\n'),
    'net.tcp-http': Case(FIXTURES / 'tcp_http.c',
                         stdout=b'TCP HTTP over IPv4 and IPv6, epoll and half-close OK\n'),
    'net.tcp-recvmmsg': Case(FIXTURES / 'tcp_recvmmsg.c', freestanding=False,
                             stdout=b'TCP message I/O preserves vectors, short reads, pending errors and half-close\n'),
    'net.sendmmsg': Case(FIXTURES / 'socket_sendmmsg.c', freestanding=False,
                         stdout=b'sendmmsg preserves message counts, partial sends and descriptor delivery\n'),
    'net.inet-socket-timeout': Case(FIXTURES / 'socket_timeout.c', freestanding=False,
                                    stdout=b'INET socket deadlines cover receive, send, accept and signal interruption\n'),
    'net.unix-socket-timeout': Case(FIXTURES / 'socket_timeout.c', ('unix',), freestanding=False,
                                    stdout=b'AF_UNIX socket deadlines preserve immediate attempts, wait budgets and signal restarts\n'),
    'net.socket-low-water': Case(FIXTURES / 'socket_low_water.c', freestanding=False,
                                  stdout=b'Socket receive low-water settings preserve Unix readiness and datagram boundaries\n'),
    'net.tcp-low-water': Case(FIXTURES / 'tcp_low_water.c', freestanding=False,
                              stdout=b'TCP receive low-water governs stream reads and local and remote readiness\n'),
    'net.tcp-low-water-local': Case(FIXTURES / 'tcp_low_water.c', ('--local',), freestanding=False,
                                    stdout=b'TCP receive low-water governs stream reads and local readiness\n'),
    'net.socket-identity': Case(FIXTURES / 'socket_identity.c', freestanding=False,
                                stdout=b'Socket identity survives accept, dup and fork and reports the guest ABI\n'),
    'net.socket-linger': Case(FIXTURES / 'socket_linger.c', freestanding=False,
                              stdout=b'Socket linger preserves Linux options and acts on the final TCP close\n'),
    'net.tcp-queued-bytes': Case(FIXTURES / 'tcp_queued_bytes.c', freestanding=False,
                                 stdout=b'TCP FIONREAD observes the shared receive queue without consuming it\n'),
    'net.tcp-reset-error': Case(FIXTURES / 'tcp_reset_error.c', freestanding=False,
                                stdout=b'TCP reset errors are consumed once and preserve EOF after FIN\n'),
    'net.tcp-reset-buffered': Case(FIXTURES / 'tcp_reset_error.c', ('buffered',), freestanding=False,
                                   stdout=b'TCP reset preserves queued bytes and notifies an epoll holder with no socket FD\n'),
    'net.tcp-inq': Case(FIXTURES / 'tcp_inq.c', freestanding=False,
                         stdout=b'TCP_INQ reports queue bytes, preserves peek and distinguishes FIN from reset\n'),
    'net.tcp-trunc': Case(FIXTURES / 'tcp_trunc.c', freestanding=False,
                           stdout=b'TCP MSG_TRUNC counts bytes without copying and preserves peek, TCP_INQ and EOF\n'),
    'net.tcp-trunc-large': Case(FIXTURES / 'tcp_trunc.c', ('large',), freestanding=False,
                                 stdout=b'TCP MSG_TRUNC crosses staging windows and preserves large peek and short WAITALL\n'),
    'net.tcp-receive-large': Case(FIXTURES / 'tcp_receive.c', freestanding=False,
                                  stdout=b'TCP large reads preserve payload, scatter order, peek and a protected tail\n'),
    'net.tcp-read-large': Case(FIXTURES / 'tcp_receive.c', ('files',), freestanding=False,
                               stdout=b'TCP file reads preserve large transfers, vector order and shared nonblocking state\n'),
    'net.tcp-connect-state': Case(FIXTURES / 'tcp_connect_state.c', freestanding=False,
                                  stdout=b'TCP connect reports completion once and empty receives preserve readiness and data\n'),
    'net.tcp-connect-refusal': Case(FIXTURES / 'tcp_connect_refusal.c', freestanding=False,
                                    stdout=b'TCP refused connections publish readiness and report one shared error per attempt\n'),
    'net.tcp-bind-lifecycle': Case(FIXTURES / 'tcp_connect_refusal.c', ('lifecycle',), freestanding=False,
                                   stdout=b'TCP binding lifetime follows the open description across processes and releases the port for listen\n'),
    'net.tcp-refused-bind-release': Case(FIXTURES / 'tcp_connect_refusal.c', ('release',), freestanding=False,
                                         stdout=b'TCP refusal releases the bind and preserves the reported address, aliases, and options\n'),
    'net.tcp-inherited-bind-release': Case(FIXTURES / 'tcp_connect_refusal.c', ('inherited',), freestanding=False,
                                           stdout=b'TCP refusal releases an inherited bind while the shared description can still connect\n'),
    'net.tcp-inherited-listener': Case(FIXTURES / 'tcp_connect_refusal.c', ('inherited-listener',), freestanding=False,
                                       stdout=b'TCP bind and listen after fork share the native transport and epoll readiness\n'),
    'net.tcp-inherited-death': Case(FIXTURES / 'tcp_connect_refusal.c', ('inherited-death',), freestanding=False,
                                     stdout=b'TCP last-holder death releases the inherited port for immediate rebind\n'),
    'net.tcp-inherited-kill': Case(FIXTURES / 'tcp_connect_refusal.c', ('inherited-kill',), freestanding=False,
                                     stdout=b'TCP last-holder SIGKILL releases the inherited port for immediate rebind\n'),
    'net.tcp-refusal-disconnect': Case(FIXTURES / 'tcp_connect_refusal.c', ('disconnect',), freestanding=False,
                                      stdout=b'TCP AF_UNSPEC cancels a refused attempt, preserves unread errors, and permits reconnect\n'),
    'net.tcp-timestamp': Case(FIXTURES / 'tcp_timestamp.c', freestanding=False,
                              stdout=b'TCP receive timestamps describe packet arrival and precede TCP_INQ\n'),
    'net.udp-timestamp': Case(FIXTURES / 'udp_timestamp.c', freestanding=False,
                              stdout=b'UDP arrival timestamps survive peek and fork and keep the ioctl history\n'),
    'net.udp-queued-datagram': Case(FIXTURES / 'udp_queued_datagram.c', freestanding=False,
                                   stdout=b'UDP FIONREAD reports the next datagram without consuming it\n'),
    'net.udp-shutdown': Case(FIXTURES / 'udp_shutdown.c', freestanding=False,
                            stdout=b'UDP shutdown preserves datagrams and wakes shared description waiters\n'),
    'net.udp-destination': Case(FIXTURES / 'udp_destination.c', freestanding=False,
                               stdout=b'UDP destination validation preserves autobind and shared connected errors\n'),
    'net.udp-error-ready': Case(FIXTURES / 'udp_error_ready.c', freestanding=False,
                               stdout=b'UDP errors notify FD-less epoll holders and are consumed once\n'),
    'net.udp-error-queued': Case(FIXTURES / 'udp_error_ready.c', ('queued',), freestanding=False,
                                stdout=b'A UDP error leaves an empty datagram queued after its sender closes\n'),
    'net.udp-queued-peer': Case(FIXTURES / 'udp_queued_peer.c', freestanding=False,
                               stdout=b'Queued UDP datagrams preserve source identity and receive admission across socket changes\n'),
    'net.udp-rcvbuf': Case(FIXTURES / 'udp_rcvbuf.c', freestanding=False,
                           stdout=b'UDP receive-buffer bounds and fork-shared settings work\n'),
    'net.udp-rcvbuf-maximum': Case(FIXTURES / 'udp_rcvbuf.c', ('maximum',),
                                  freestanding=False,
                                  stdout=b'An empty UDP receive queue admits the maximum IPv4 datagram\n'),
    'net.udp-recvmmsg': Case(FIXTURES / 'udp_recvmmsg.c', freestanding=False,
                             stdout=b'UDP recvmmsg preserves sender addresses, truncation and shared pending errors\n'),
    'net.unix-address-types': Case(FIXTURES / 'unix_address_types.c', freestanding=False,
                                   stdout=b'AF_UNIX abstract names route by socket type and pathname names keep inode identity\n'),
    'net.unix-cmsg-truncation': Case(FIXTURES / 'unix_cmsg_truncation.c', freestanding=False,
                                     stdout=b'AF_UNIX credential truncation preserves copied lengths, alignment and SCM_RIGHTS lifetime\n'),
    'net.unix-passcred-capture': Case(FIXTURES / 'unix_passcred_capture.c', freestanding=False,
                                      stdout=b'AF_UNIX credentials follow send-time capture and stream receive boundaries\n'),
    'net.unix-empty-rights': Case(FIXTURES / 'unix_empty_rights.c', freestanding=False,
                                   stdout=b'AF_UNIX empty SCM_RIGHTS records preserve data and neighboring descriptor records\n'),
    'net.unix-peercred': Case(FIXTURES / 'unix_peercred.c', freestanding=False,
                              stdout=b'AF_UNIX SO_PEERCRED reports unset and captured identities by endpoint state\n'),
    'net.unix-zero-recv': Case(FIXTURES / 'unix_zero_length_recv.c', freestanding=False,
                               stdout=b'AF_UNIX zero-length recvmsg handles rights and preserves stream payload\n'),
    'net.unix-queue-ioctl': Case(FIXTURES / 'unix_queue_ioctl.c', freestanding=False,
                                 stdout=b'AF_UNIX queue ioctls track readable payload and live send-buffer charges\n'),
    'net.unix-procfd-open': Case(FIXTURES / 'unix_procfd_open.c', freestanding=False,
                                 stdout=b'AF_UNIX procfd opens preserve path identity without owning the socket endpoint\n'),
    'net.unix-recvmmsg': Case(FIXTURES / 'unix_recvmmsg.c', freestanding=False,
                              stdout=b'AF_UNIX recvmmsg preserves batch results, pending errors and descriptor delivery\n'),
    'thread.pthread-tls-join': Case(FIXTURES / 'pthread_tls.c', freestanding=False,
                                   stdout=b'pthread TLS and join OK\n'),
    'signal.targeted-handler': Case(FIXTURES / 'signal_thread.c', ('cpu',), freestanding=False,
                                    stdout=b'directed handler rescued busy thread OK\n'),
    'process.fork-exec': Case(REPOSITORY / 'tests/linux/spawn.c', ('--baseline',), suffix=b'PASSED\n',
                             freestanding=False),
    'process.waitid-events': Case(FIXTURES / 'waitid_events.c', freestanding=False,
                                  stdout=b'waitid distinguishes live children, stop and continue events, and preserved exit status\n'),
    'process.wait-owner': Case(FIXTURES / 'wait_owner.c', freestanding=False,
                                 stdout=b'wait ownership follows the creating thread and moves to its surviving sibling\n'),
    'process.wait-inline': Case(FIXTURES / 'wait_inline.c', freestanding=False,
                                  stdout=b'wait selects inline and host children, preserves WNOWAIT, and wakes mixed waiters\n'),
    'process.vfork-exec': Case(FIXTURES / 'vfork_exec.c', freestanding=False, timeout=15,
                                stdout=b'vfork exec preserves PID and cwd, isolates close-on-exec, and reports exit\n'),
    'process.vfork-exec-autoreap': Case(FIXTURES / 'vfork_exec.c', ('autoreap',), freestanding=False, timeout=15,
                                        stdout=b'vfork exec with SA_NOCLDWAIT delivers SIGCHLD and leaves no waitable child\n'),
    'process.fork-sigchld-policy': Case(FIXTURES / 'fork_sigchld_policy.c', freestanding=False, timeout=15,
                                        stdout=b"child SIGCHLD preserves fork identities and follows the parent's disposition\n"),
    'process.clone3-abi': Case(FIXTURES / 'clone3_abi.c', freestanding=False, timeout=15,
                              stdout=b'clone3 accepts versioned arguments, writes fork tids, and checks its ABI\n'),
    'process.clone3-clear-sighand': Case(FIXTURES / 'clone3_clear_sighand.c', freestanding=False, timeout=20,
                                         stdout=b'clone3 clears child signal actions and preserves SIG_IGN, '
                                                b'the thread mask, and the alternate stack\n'),
    'process.clone-namespace-permission': Case(FIXTURES / 'clone_namespace_permission.c', freestanding=False,
                                                stdout=b'clone and clone3 check namespace permissions before creating a child\n'),
    'process.clone-parent': Case(FIXTURES / 'clone_parent.c', freestanding=False, timeout=20,
                                 stdout=b'CLONE_PARENT separates the creator from the parent, wait owner, and exit signal\n'),
    'process.clone-parent-pid-namespace': Case(FIXTURES / 'clone_parent_pid_namespace.c', freestanding=False,
                                               stdout=b'PID namespace init rejects CLONE_PARENT and waits for siblings '
                                                      b'created by its children\n'),
    'process.clone-parent-job-control': Case(FIXTURES / 'clone_parent_job_control.c', freestanding=False, timeout=25,
                                             stdout=b'CLONE_PARENT reports stop, continue, and exit to the guest parent\n'),
    'process.clone-parent-orphan-job-control': Case(FIXTURES / 'clone_parent_job_control.c', ('orphan',),
                                                    freestanding=False, timeout=25,
                                                    stdout=b'CLONE_PARENT reports stop, continue, and exit to the guest parent\n'),
    'process.inline-sigchld': Case(FIXTURES / 'inline_sigchld.c', freestanding=False,
                                     stdout=b"inline exits report SIGCHLD status and respect the parent's mask and SA_NOCLDWAIT\n"),
    'process.wait-rusage': Case(FIXTURES / 'wait_rusage.c', freestanding=False,
                               stdout=b'wait4 and waitid preserve child CPU time and leave rusage untouched without an event\n'),
    'process.children-rusage': Case(FIXTURES / 'wait_rusage.c', ('children',), freestanding=False,
                                   stdout=b'RUSAGE_CHILDREN counts only consumed exits, with descendants credited once\n'),
    'process.wait-clone-filter': Case(FIXTURES / 'clone_wait.c', freestanding=False,
                                      stdout=b'wait4 and waitid filter fork children by exit signal and honor __WALL\n'),
    'process.clone-exit-signal': Case(FIXTURES / 'clone_wait.c', ('clone',), freestanding=False,
                                     stdout=b'non-SIGCHLD clone children remain waitable and adoption switches them to SIGCHLD\n'),
    'process.clone-sighand': Case(FIXTURES / 'clone_sighand.c', freestanding=False,
                                  stdout=b'CLONE_SIGHAND shares dispositions while masks, pending signals and exec remain process-specific\n'),
    'process.clone-files': Case(FIXTURES / 'clone_files.c', freestanding=False,
                                stdout=b'CLONE_FILES shares descriptor slots and POSIX locks, with private close-on-exec handling\n'),
    'process.clone-fd-resources': Case(FIXTURES / 'clone_fd_resources.c', freestanding=False,
                                       stdout=b'clone shares FS state and preserves child-created pipe, eventfd and epoll after exit\n'),
    'process.clone-fs': Case(FIXTURES / 'clone_fs.c', freestanding=False,
                             stdout=b'CLONE_FS shares cwd and umask with private FD slots\n'),
    'process.clone-fs-fork': Case(FIXTURES / 'clone_fs.c', ('fork',), freestanding=False,
                                  stdout=b'fork copies cwd and umask from the active CLONE_FS context\n'),
    'process.inline-procfs': Case(FIXTURES / 'inline_procfs.c', freestanding=False,
                                  stdout=b'procfs follows private FD slots and cwd in a clone child\n'),
    'process.inline-procfs-shared-fds': Case(FIXTURES / 'inline_procfs.c', ('shared',), freestanding=False,
                                             stdout=b'procfs follows shared FD slots and private cwd in a clone child\n'),
    'objects.scm-tmpfs': Case(SCOPE, ('--tmpfs-rights',), freestanding=False,
                              stdout=(b'ok ofd-state-scm-tmpfs\n'
                                      b'ok ofd-directory-scm-tmpfs\n'
                                      b'ok ofd-exit-scm-tmpfs\n'
                                      b'ok ofd-truncated-scm-tmpfs\n'
                                      b'ok ofd-queue-close-scm-tmpfs\nDONE\n')),
    'objects.scm-event': Case(SCOPE, ('--event-rights',), suffix=b'DONE\n', freestanding=False),
    'objects.scm-epoll': Case(SCOPE, ('--epoll-rights',), suffix=b'DONE\n', freestanding=False),
}
DIRECTORY = Case(FIXTURES / 'directory_cookies.c', freestanding=False,
                 stdout=b'getdents64 cookies, shared position and rewind OK\n')
PIPE_INTERRUPTION = Case(FIXTURES / 'pipe_signal.c', freestanding=False,
                         stdout=b'pipe read signals respect EINTR and SA_RESTART\n')
CLOCK_SLEEP = Case(FIXTURES / 'clock_sleep.c', freestanding=False,
                   stdout=b'clock sleeps respect durations, deadlines and signals\n')
COMPAT_ATOMICS = Case(FIXTURES / 'rosetta_compat_atomic_x86_64.S')
COMPAT_MUTABLE_CODE = Case(FIXTURES / 'rosetta_compat_mutable_code_x86_64.S')
LIVE_THREAD_TIMES = Case(FIXTURES / 'proc_thread_times.c', freestanding=False,
                         stdout=b'live thread CPU time advanced in /proc\n')
PTRACE = Case(FIXTURES / 'ptrace_x86_64.c', freestanding=False,
              stdout=b'ptrace stopped and inspected threads across guest processes\n')
TRACE_WORKLOAD_STDOUT = (b'trace-fixture-parent\ntrace-fixture-thread\ntrace-fixture-fork\n'
                         b'trace-fixture-exec\ntrace-fixture-vfork\n')
PERF_SYSCALLS = Case(FIXTURES / 'perf_syscalls.c', freestanding=False)
PERF_EVENTS = Case(FIXTURES / 'perf_events.c', freestanding=False, timeout=120,
                   stdout=b'perf events: counters, tracepoints, filters, rings, wake-ups and inheritance OK\n')
PTRACE_TRACE_EVENTS = Case(FIXTURES / 'ptrace_syscalls_x86_64.c', freestanding=False,
                           stdout=TRACE_WORKLOAD_STDOUT + b'ptrace syscall stops and task events OK\n')
HOST_LOCK_CONTENTION = Case(FIXTURES / 'posix_lock_host_peer.c', freestanding=False,
                           stdout=b'native and guest POSIX and OFD locks contended on one inode\n')
SERIAL = {
    'devices.serial-pty': Case(FIXTURES / 'serial_port.c', freestanding=False,
                               stdout=b'host serial PTY round trip and hangup OK\n'),
    'devices.serial-pair': Case(FIXTURES / 'serial_port.c', freestanding=False,
                                stdout=b'host serial virtual pair round trip OK\n'),
    'devices.serial-usb': Case(FIXTURES / 'serial_port.c', freestanding=False,
                               stdout=b'host serial hardware loopback OK\n'),
}


def cases_for(architecture):
    cases = {'loader.static-pie': Case(FIXTURES / f'static_entry_{architecture}.S', ('ok',), 23, b'static entry ok\n')}
    if architecture == 'x86_64':
        cases.update({
            'memory.red-zone-x86-64': Case(FIXTURES / 'red_zone_x86_64.S'),
            MMAP_NOREPLACE: Case(FIXTURES / 'mmap_noreplace_x86_64.S'),
            'rewrite.generated-code': Case(FIXTURES / 'generated_code_x86_64.S'),
            'signal.cross-process-thread': Case(FIXTURES / 'thread_signals_x86_64.c',
                                               stdout=b'real-time signals reached local and peer guest threads\n'),
            'process.clone-tls-x86-64': Case(FIXTURES / 'clone_tls_x86_64.c', freestanding=False,
                                             stdout=b'x86-64 clone and clone3 reject invalid TLS before creating a child\n'),
        })
    else:
        cases.update({
            'net.udp': Case(FIXTURES / 'udp_aarch64.c', stdout=b'UDP IPv4/IPv6 datagrams OK\n'),
            'thread.clone-set-clear-tid': Case(FIXTURES / 'clone_tid.c', freestanding=False,
                                              stdout=b'clone set and clear TID OK\n'),
        })
    cases.update(COMMON)
    return cases


def elf_path(directory, architecture, case):
    return directory / architecture / (case.source.stem + '.elf')


def build_fixtures(directory, architecture, zig):
    cases = {case.source: case for case in (*cases_for(architecture).values(), *SERIAL.values())}
    cases[DIRECTORY.source] = DIRECTORY
    cases[PIPE_INTERRUPTION.source] = PIPE_INTERRUPTION
    cases[CLOCK_SLEEP.source] = CLOCK_SLEEP
    cases[LIVE_THREAD_TIMES.source] = LIVE_THREAD_TIMES
    if architecture == 'x86_64':
        cases[PERF_SYSCALLS.source] = PERF_SYSCALLS
        cases[PERF_EVENTS.source] = PERF_EVENTS
        cases[PTRACE.source] = PTRACE
        cases[PTRACE_TRACE_EVENTS.source] = PTRACE_TRACE_EVENTS
        cases[COMPAT_ATOMICS.source] = COMPAT_ATOMICS
        cases[COMPAT_MUTABLE_CODE.source] = COMPAT_MUTABLE_CODE
    cases[HOST_LOCK_CONTENTION.source] = HOST_LOCK_CONTENTION
    for source, case in cases.items():
        output = elf_path(directory, architecture, case)
        output.parent.mkdir(parents=True, exist_ok=True)
        page_size = 4096 if architecture == 'x86_64' else 16384
        command = [zig, 'cc', '-target', f'{architecture}-linux-musl', '-fPIE']
        if architecture == 'aarch64':
            command.append('-ffixed-x18')
        if case.freestanding:
            machine = 'elf_x86_64' if architecture == 'x86_64' else 'aarch64elf'
            with tempfile.TemporaryDirectory(prefix='baseline-object-') as temporary:
                obj = Path(temporary) / 'fixture.o'
                subprocess.run([*command, '-O2', '-ffreestanding', '-fno-stack-protector', '-c', source,
                                '-o', obj], check=True, timeout=240)
                subprocess.run([zig, 'ld.lld', '-m', machine, '-pie', '--no-dynamic-linker', '-z',
                                f'max-page-size={page_size}', obj, '-o', output], check=True, timeout=90)
        else:
            # Zig defines NDEBUG at -O1. Hosted fixtures use assert to run and check syscalls.
            subprocess.run([*command, '-O1', '-UNDEBUG', '-static', '-pie', f'-Wl,-z,max-page-size={page_size}',
                            '-pthread', source, '-o', output], check=True, timeout=240)
        print(f'Built {output}', flush=True)


def command_for(args, binary, case, options=(), root=None):
    """The words that run `binary` on the platform. `options` and `root` are for the Windows
    launcher alone: options of `vmia run`, and a host directory to be the guest's root."""
    platform = args.platform
    if platform in NATIVE:
        return [binary]
    if platform in WASM:
        # The fixture is in the lane's pack (wasm_pack), at /probe/NAME.
        return [args.node, NODE_EMBEDDER, '--wasm', args.worker, '--image', f'probe={args.wasm_pack}',
                'run', *options, 'probe', f'/probe/{Path(binary).name}']
    if platform == 'linux-worker-x86_64':
        # The host's own root and the probe's environment, as the native run has them.
        return [args.worker, 'run', '--env-host', '--root', '/', binary]
    if platform in ('macos-arm64', 'macos-rosetta'):
        return macos_program(args.worker, binary)
    worker = (CrossOver(args.crossover_wine, args.crossover_bottle, args.worker)
              if platform == 'windows-crossover' else args.worker)
    return windows_run([worker], binary, options, root)


def run_macos_instance_probe(launcher, binary, case, environment):
    # The run's instance provides writable /tmp and /dev/shm for the scope probes.
    with tempfile.TemporaryDirectory(prefix='baseline-instance-', dir='/private/tmp') as temporary:
        shutil.copy2(binary, Path(temporary) / binary.name)
        return run(macos_program(launcher, Path(temporary) / binary.name, *case.arguments),
                   environment=environment, timeout=case.timeout, start_new_session=True)


def check_directory_cookies(args, binary, case):
    with tempfile.TemporaryDirectory(prefix='baseline-directory-') as temporary:
        base = Path(temporary)
        entries = base / 'entries'
        entries.mkdir()
        for index in range(400):
            (entries / (f'{index:03}-' + 'x' * 60)).touch()
        if args.platform.startswith('macos-'):
            shutil.copy2(binary, base / binary.name)
            command = macos_program(args.worker, base / binary.name, '/entries')
        elif args.platform in WASM:
            command = [*command_for(args, binary, case), '/entries']  # made by wasm_pack
        else:
            command = [*command_for(args, binary, case), entries]
        expect(run(command, environment=clean_environment(), timeout=case.timeout,
                   start_new_session=True), 0, case.stdout)


def check_case(args, name, case, binary):
    command = command_for(args, binary, case)
    if name == HOST_LOCK_PEER and args.platform == 'linux-worker-x86_64':
        # The native coordinator starts the worker and must stay outside its instance.
        command = [binary, args.worker]
    if name == 'loader.static-pie' and TARGETS[args.platform][2] == 'x86_64':
        check_x86_static(command)
    elif name == 'memory.red-zone-x86-64':
        check_x86_red_zone(command)
    elif name == 'rewrite.generated-code':
        check_x86_generated_code(command)
    else:
        environment = clean_environment(**(GO_ENV if name in GO_WORKLOADS else {}))
        if name in GO_WORKLOADS and (args.platform.startswith('windows-') or args.platform in WASM):
            command = command_for(args, binary, case, options=[
                word for key, value in GO_ENV.items() for word in ('-e', f'{key}={value}')])
        if args.platform == 'macos-arm64' and name in ('fd.epoll-eventfd', PIPE_WAKE, 'objects.scm-tmpfs',
                                                      'process.waitid-events', 'process.wait-owner', 'process.wait-inline',
                                                      'process.inline-sigchld',
                                                      'process.vfork-exec', 'process.vfork-exec-autoreap',
                                                      'process.fork-sigchld-policy',
                                                      'process.clone3-abi', 'process.clone3-clear-sighand',
                                                      'process.clone-namespace-permission',
                                                      'process.clone-parent', 'process.clone-parent-pid-namespace',
                                                      'process.clone-parent-job-control',
                                                      'process.clone-parent-orphan-job-control',
                                                      'process.wait-rusage',
                                                      'process.children-rusage', 'process.wait-clone-filter',
                                                      'process.clone-exit-signal', 'process.clone-sighand', 'process.clone-files',
                                                      'process.clone-fd-resources',
                                                      'process.clone-fs', 'process.clone-fs-fork',
                                                      'process.inline-procfs', 'process.inline-procfs-shared-fds',
                                                      'objects.scm-event', 'objects.scm-epoll', 'net.tcp-low-water',
                                                      'net.socket-identity', 'net.socket-linger',
                                                      'net.tcp-reset-error', 'net.tcp-reset-buffered',
                                                      'net.tcp-inq', 'net.tcp-trunc', 'net.tcp-trunc-large', 'net.tcp-timestamp',
                                                      'net.tcp-receive-large', 'net.tcp-read-large', 'net.tcp-connect-state',
                                                      'net.tcp-connect-refusal', 'net.tcp-bind-lifecycle',
                                                      'net.tcp-refused-bind-release', 'net.tcp-inherited-bind-release',
                                                      'net.tcp-inherited-listener', 'net.tcp-inherited-death', 'net.tcp-inherited-kill',
                                                      'net.tcp-refusal-disconnect',
                                                      'net.udp-recvmmsg', 'net.udp-timestamp', 'net.udp-queued-datagram',
                                                      'net.udp-shutdown', 'net.udp-destination',
                                                      'net.udp-error-ready', 'net.udp-error-queued', 'net.udp-queued-peer',
                                                      'net.udp-rcvbuf', 'net.udp-rcvbuf-maximum'):
            result = run_macos_instance_probe(args.worker, binary, case, environment)
        elif args.platform == 'macos-arm64' and name == 'process.fork-exec':
            with tempfile.TemporaryDirectory(prefix='baseline-exec-') as temporary:
                shutil.copy2(binary, Path(temporary) / binary.name)
                command = macos_program(args.worker, Path(temporary) / binary.name)
                result = run([*command, *case.arguments], environment=environment, timeout=case.timeout,
                             start_new_session=True)
        elif args.platform.startswith('windows-') and case.windows_host_scratch:
            with tempfile.TemporaryDirectory(prefix='baseline-lock-') as temporary:
                (Path(temporary) / 'tmp').mkdir()
                command = command_for(args, binary, case, options=['-e', 'TMPDIR=/tmp'], root=Path(temporary))
                result = run([*command, *case.arguments], environment=environment, timeout=case.timeout,
                             start_new_session=os.name == 'posix')
        else:
            result = run([*command, *case.arguments], environment=environment, timeout=case.timeout,
                         start_new_session=os.name == 'posix')
        expect(result, case.code, case.stdout)
        if case.suffix and not result.stdout.endswith(case.suffix):
            raise AssertionError(f'missing completion marker, stdout={result.stdout[-400:]!r}')


def check_strace_log(result):
    expect(result, 0, TRACE_WORKLOAD_STDOUT)
    trace = result.stderr
    markers = {}
    for line in trace.splitlines():
        found = re.search(rb'write\(1, "trace-fixture-(parent|thread|fork|exec|vfork)\\n"', line)
        if found:
            pid = re.match(rb'\[pid\s+(\d+)\]', line)
            markers[found[1]] = pid[1] if pid else None
    child_pids = [markers.get(role) for role in (b'thread', b'fork', b'vfork')]
    if (set(markers) != {b'parent', b'thread', b'fork', b'exec', b'vfork'} or
            any(pid is None for pid in child_pids) or len(set(child_pids)) != 3 or
            markers[b'exec'] != markers[b'fork'] or
            b'CLONE_THREAD' not in trace or b'vfork(' not in trace or
            not re.search(rb'execve\(.*"workload"\].* = 0', trace) or
            len(re.findall(rb'\+\+\+ exited with 0 \+\+\+', trace)) != 4 or b'Stray PTRACE' in trace):
        raise AssertionError(f'incomplete strace -f output, markers={markers!r}, trace={trace[-3500:]!r}')


def check_strace_follow(args, binary):
    if args.platform == 'linux-native-x86_64':
        check_strace_log(run(['strace', '-f', binary, 'workload'], timeout=60, start_new_session=True))
        return
    with tempfile.TemporaryDirectory(prefix='vmia-strace-') as temporary:
        tools = Path(temporary) / 'tools'
        shutil.copytree(args.strace_tools, tools, symlinks=True)
        shutil.copy2(binary, tools / binary.name)
        command = [args.worker, 'run', '-v', f'{tools}:/debug:ro', '-e', 'LD_LIBRARY_PATH=/debug/usr/lib',
                   '--root', f'{args.strace_rootfs}:ro', '/debug/usr/bin/strace',
                   '-f', f'/debug/{binary.name}', 'workload']
        result = run(command, environment=clean_environment(), timeout=90, start_new_session=True)
        check_strace_log(result)


def check_perf_log(stdout, stderr):
    trace = re.sub(rb'\x1b\[[0-9;]*m', b'', stderr)
    threads = dict(re.findall(rb'perf-fixture (read|futex|epoll_wait) tid=(\d+)', stdout))
    expected = {b'read': rb'=\s*1\s*$', b'futex': rb'=\s*-1\s+ETIMEDOUT', b'epoll_wait': rb'=\s*0\s*$'}
    if threads.keys() != expected.keys() or len(set(threads.values())) != 3 or b'perf-fixture ok' not in stdout:
        raise AssertionError(f'incomplete perf workload: {stdout!r}')
    durations = {}
    for syscall, outcome in expected.items():
        prefix = (rb'\(\s*(\d+\.\d+) ms\):\s+(?:\S+/)?' + threads[syscall] +
                  rb'\s+(?:\.\.\. \[continued\]:\s+)?' + syscall + rb'\(')
        matches = [float(match[1]) for line in trace.splitlines()
                   if (match := re.search(prefix, line)) and re.search(outcome, line)]
        if not matches or max(matches) < 20:
            raise AssertionError(f'missing blocking {syscall!r} for TID {threads[syscall]!r}: {trace[-3500:]!r}')
        durations[syscall.decode()] = max(matches)
    return ', '.join(f'{name} {elapsed:.1f} ms' for name, elapsed in durations.items())


def check_perf_trace(args, binary):
    options = ['trace', '-e', 'read,futex,epoll_wait', '--']
    if args.platform == 'linux-native-x86_64':
        command = ['perf', *options, str(binary)]
        environment = clean_environment()
        result = run(command, environment=environment, timeout=90, start_new_session=True)
    elif args.platform == 'linux-worker-x86_64':
        command = [args.worker, 'run', '--env-host', '--root', '/', args.perf, *options, str(binary)]
        result = run(command, environment=clean_environment(), timeout=90, start_new_session=True)
    else:
        with tempfile.TemporaryDirectory(prefix='vmia-perf-') as temporary:
            tools = Path(temporary) / 'tools'
            shutil.copytree(args.perf_tools, tools, symlinks=True)
            shutil.copy2(binary, tools / binary.name)
            command = [args.worker, 'run', '-v', f'{tools}:/debug:ro', '--root', f'{args.perf_rootfs}:ro',
                       '/lib/ld-musl-x86_64.so.1', '--library-path', '/debug/usr/lib',
                       '/debug/usr/bin/perf', *options, f'/debug/{binary.name}']
            environment = clean_environment()
            result = run(command, environment=environment, timeout=90, start_new_session=True)
    expect(result, 0)
    return check_perf_log(result.stdout, result.stderr)


def run_probes(args):
    system, machine, architecture = TARGETS[args.platform]
    actual = host.machine().lower()
    actual = {'arm64': 'aarch64', 'amd64': 'x86_64'}.get(actual, actual)
    if system and (host.system(), actual) != (system, machine):
        raise ValueError(f'{args.platform} requires {system} {machine}')
    if args.platform not in NATIVE and (not args.worker or not args.worker.is_file()):
        raise ValueError(f'{args.platform} requires --worker pointing to its built launcher')
    if args.platform == 'windows-crossover' and not (args.crossover_wine and args.crossover_bottle):
        raise ValueError('windows-crossover requires --crossover-wine and --crossover-bottle')

    starting_revision = clean_revision()
    cases = cases_for(architecture)
    if args.platform in ('linux-native-x86_64', 'macos-rosetta'):
        cases[PTRACE_TASKS] = PTRACE
        cases[PTRACE_SYSCALLS] = PTRACE_TRACE_EVENTS
        cases[X86_COMPAT_ATOMICS] = COMPAT_ATOMICS
        cases[X86_COMPAT_MUTABLE_CODE] = COMPAT_MUTABLE_CODE
    if args.strace_rootfs or args.strace_tools:
        if args.platform != 'macos-rosetta' or not args.strace_rootfs or not args.strace_tools:
            raise ValueError('Rosetta strace requires --strace-rootfs and --strace-tools')
        if not (args.strace_tools / 'usr/bin/strace').is_file():
            raise ValueError('--strace-tools must contain usr/bin/strace from Alpine')
        cases[STRACE_FOLLOW] = PTRACE_TRACE_EVENTS
    if args.perf_rootfs or args.perf_tools:
        if args.platform != 'macos-rosetta' or not args.perf_rootfs or not args.perf_tools:
            raise ValueError('Rosetta perf requires --perf-rootfs and --perf-tools')
        if not (args.perf_tools / 'usr/bin/perf').is_file():
            raise ValueError('--perf-tools must contain usr/bin/perf from Alpine')
        cases[PERF_TRACE] = PERF_SYSCALLS
    if args.platform == 'linux-native-x86_64' and PERF_TRACE in (args.case or ()) and shutil.which('perf'):
        cases[PERF_TRACE] = PERF_SYSCALLS
    if args.perf:
        if args.platform != 'linux-worker-x86_64' or not args.perf.is_file():
            raise ValueError('--perf names a Linux x86-64 perf executable for linux-worker-x86_64')
        cases[PERF_TRACE] = PERF_SYSCALLS
    if args.platform == 'linux-native-x86_64' and shutil.which('strace'):
        cases[STRACE_FOLLOW] = PTRACE_TRACE_EVENTS
    if args.platform in (*NATIVE, 'macos-rosetta'):
        cases[PROC_THREAD_TIMES] = LIVE_THREAD_TIMES
        cases['clock.sleep'] = CLOCK_SLEEP
    if args.platform in (*NATIVE, 'linux-worker-x86_64'):
        cases[HOST_LOCK_PEER] = HOST_LOCK_CONTENTION
    if args.platform in ('linux-worker-x86_64', 'macos-rosetta'):
        cases['process.perf-events'] = PERF_EVENTS
    if args.engine_test and args.platform != 'windows-x64':
        raise ValueError('--engine-test names the Windows x64 engine-test build (build_windows.sh --engine-test)')
    if args.platform in (*NATIVE, 'linux-worker-x86_64', 'macos-arm64', 'macos-rosetta', *WASM):
        cases[DIRECTORY_COOKIES] = DIRECTORY
        cases[PIPE_SIGNAL] = PIPE_INTERRUPTION
    if args.platform in (*NATIVE, 'macos-arm64'):
        cases['devices.serial-pty'] = SERIAL['devices.serial-pty']
        if args.serial_loopback:
            cases['devices.serial-usb'] = SERIAL['devices.serial-usb']
    crossover_prefix = args.crossover_serial_prefix
    if crossover_prefix and (args.platform != 'windows-crossover' or crossover_prefix.name != args.crossover_bottle or
                             not (crossover_prefix / 'dosdevices').is_dir()):
        raise ValueError('--crossover-serial-prefix must name the selected CrossOver test bottle')
    if crossover_prefix:
        os.environ['CX_BOTTLE_PATH'] = str(crossover_prefix.parent)
    if args.serial_pair and args.platform not in ('windows-x64', 'windows-arm64'):
        raise ValueError('--serial-pair expects a native Windows virtual COM pair')
    crossover = CrossOver(args.crossover_wine, args.crossover_bottle, args.worker) if crossover_prefix else None
    if args.platform in NATIVE or args.serial_pair or crossover:
        cases['devices.serial-pair'] = SERIAL['devices.serial-pair']
    if args.serial_loopback and 'devices.serial-usb' not in cases:
        raise ValueError(f'{args.platform}: serial loopback probe is not connected to this backend')
    if args.go_fixtures:
        cases.update((name, Case(workload.source, stdout=workload.stdout, timeout=workload.timeout)) for name, workload in GO_WORKLOADS.items())

    def binary_for(name):
        if name in GO_WORKLOADS:
            return go_fixture_path(args.go_fixtures, name, architecture)
        return elf_path(args.fixtures, architecture, cases[name])

    isolated = args.platform in ('windows-x64', 'windows-arm64')
    # Recorded, not run: what the lane cannot run, with the reason (NA), and the AppContainer
    # boundary that the engine-test build does not have (SKIP).
    unrun = {}
    if args.platform in WASM:
        unrun = {name: ('NA', reason) for name, reason in WASM_NOT_APPLICABLE.items()}
    if args.engine_test:
        isolated = False
        unrun['isolation.host-boundary'] = ('SKIP', 'the engine-test build runs without the AppContainer '
                                            '(the CI runner is a service in Session 0)')
    # The Rosetta worker has its own, smaller syscall surface. Report the unprobed cases as unknown.
    selected = ('loader.static-pie', 'loader.vdso', 'clock.sleep', 'memory.red-zone-x86-64', MMAP_NOREPLACE, 'rewrite.generated-code',
                'signal.cross-process-thread', 'process.clone-tls-x86-64', DIRECTORY_COOKIES,
                PIPE_WAKE, PIPE_SIGNAL, PROC_THREAD_TIMES,
                PTRACE_TASKS, PTRACE_SYSCALLS) \
        if args.platform == 'macos-rosetta' else tuple(cases)
    if args.platform == 'macos-rosetta':
        selected += tuple(name for name in (STRACE_FOLLOW, PERF_TRACE) if name in cases)
    if isolated:
        selected += ('isolation.host-boundary',)
    if args.wine_rootfs:
        if args.platform != 'macos-rosetta':
            raise ValueError('--wine-rootfs requires --platform macos-rosetta')
        selected += ('wine.cmd', 'wine.eventlog')
    selected = tuple(dict.fromkeys(args.case or selected))
    selected = tuple(name for name in selected if name not in unrun)
    if 'wine.wow64-unicode' in selected and not args.wine_locale:
        raise ValueError('wine.wow64-unicode requires --wine-locale with glibc C.utf8 data')
    available = set(cases)
    if isolated:
        available.add('isolation.host-boundary')
    if args.wine_rootfs:
        available.update(WINE_CHECKS)
    unsupported = set(selected) - available
    if unsupported:
        raise ValueError(f'{args.platform}: no probe for {", ".join(sorted(unsupported))}')
    missing = {binary_for(name) for name in selected if name in cases and not binary_for(name).is_file()}
    if missing:
        raise ValueError(f'missing built ELF fixtures: {", ".join(map(str, sorted(missing)))}')

    results = [{'case': name, 'result': result, 'detail': reason}
               for name, (result, reason) in unrun.items() if not args.case or name in args.case]
    for row in results:
        print(f"{row['result']} {row['case']} {row['detail']}", flush=True)
    with tempfile.TemporaryDirectory(prefix='baseline-wasm-') as temporary:
        if args.platform in WASM:
            args.wasm_pack = wasm_pack(Path(temporary), {binary_for(name) for name in selected if name in cases})
        run_selected(args, selected, cases, binary_for, crossover, crossover_prefix, results)
    save_report(args, args.platform, args.platform, results, starting_revision)


def wasm_pack(directory, binaries):
    """The root of the WebAssembly lane: the fixtures in /probe and directory_cookies.c's /entries,
    packed once (tools/pack_rootfs.py) and handed to every run as the image `probe`."""
    sys.path.insert(0, str(REPOSITORY / 'runtime/tools'))
    from pack_rootfs import pack_rootfs
    root = directory / 'root'
    (root / 'probe').mkdir(parents=True)
    (root / 'tmp').mkdir(mode=0o1777)
    entries = root / 'entries'
    entries.mkdir()
    for index in range(400):
        (entries / (f'{index:03}-' + 'x' * 60)).touch()
    for binary in binaries:
        shutil.copy2(binary, root / 'probe' / binary.name)
    pack = directory / 'probe.pack'
    pack_rootfs(root, pack, ('.',))
    return pack


def run_selected(args, selected, cases, binary_for, crossover, crossover_prefix, results):
    for name in selected:
        row = {'case': name, 'result': 'PASS'}
        started = time.monotonic()
        try:
            if name == 'isolation.host-boundary':
                with tempfile.TemporaryDirectory() as temporary:
                    check_windows_isolation(args.worker, temporary)
            elif name in WINE_CHECKS:
                check = WINE_CHECKS[name]
                command = [sys.executable, FIXTURES.parent / 'macos_x64_wine.py', args.worker,
                           args.wine_rootfs, '--check', check]
                if check in ('wow64', 'wow64-unicode') and args.wine_home:
                    command += ['--wine-home', args.wine_home]
                if check == 'wow64-unicode':
                    command += ['--wine-locale', args.wine_locale]
                result = run(command, timeout=cold_start_timeout(check) + 35)
                expect(result, 0)
                row['detail'] = result.stdout.decode(errors='replace').strip()
            else:
                case = cases[name]
                binary = binary_for(name)
                row['fixture_sha256'] = file_sha256(binary)
                if name == STRACE_FOLLOW:
                    check_strace_follow(args, binary)
                elif name == PERF_TRACE:
                    row['detail'] = check_perf_trace(args, binary)
                elif name == DIRECTORY_COOKIES:
                    check_directory_cookies(args, binary, case)
                elif name == 'devices.serial-pty':
                    check_serial_pty(args.worker if args.platform == 'macos-arm64' else None,
                                     binary, clean_environment(), case.stdout)
                elif name == 'devices.serial-pair':
                    check_serial_pair(binary, clean_environment(), case.stdout,
                                      worker=args.worker if args.serial_pair else None, ports=args.serial_pair,
                                      crossover=crossover, prefix=crossover_prefix)
                elif name == 'devices.serial-usb':
                    check_serial_hardware(args.worker if args.platform == 'macos-arm64' else None,
                                          binary, args.serial_loopback, clean_environment(), case.stdout)
                else:
                    check_case(args, name, case, binary)
        except (OSError, AssertionError, subprocess.TimeoutExpired) as error:
            row.update(result='FAIL', detail=str(error))
        row['seconds'] = round(time.monotonic() - started, 3)
        results.append(row)
        print(f"{row['result']} {name} {row.get('detail', '')}".rstrip(), flush=True)


def save_report(args, platform, report_name, results, starting_revision):
    report = {'platform': platform, 'results': results, **finished_run(starting_revision)}
    atomic_write(args.out / 'raw' / f'{report_name}.json', json.dumps(report, indent=2) + '\n')
    record_report(args.out, platform, report)
    markdown = args.markdown or args.out / 'BASELINE.md'
    atomic_write(markdown, render(args.out))
    print(markdown)


def run_linux_snapshots(args):
    if host.system() != 'Linux' or host.machine() != 'x86_64':
        raise ValueError('Linux snapshot rejection tests require an x86-64 Linux host')
    starting_revision = clean_revision()
    directory = REPOSITORY / 'tests/snapshot-compat'
    with tempfile.TemporaryDirectory(prefix='baseline-snapshots-') as temporary:
        raw = Path(temporary)
        row = {'case': 'snapshot.reject-obsolete', 'result': 'FAIL'}
        try:
            result = run(['sh', directory / 'run.sh', '--linux', args.worker, raw], timeout=240)
            if result.returncode == 0 and b'v1-linux: ok' in result.stdout.splitlines():
                row['result'] = 'PASS'
                row['detail'] = 'retired v1 snapshot refused'
            print(result.stdout.decode(errors='replace'), end='')
        except (OSError, subprocess.TimeoutExpired) as error:
            row['detail'] = str(error)
    save_report(args, 'linux-worker-x86_64', 'linux-worker-x86_64-snapshots', [row], starting_revision)


def run_session_snapshots(args):
    if args.platform != 'windows-crossover' or host.system() != 'Darwin' or host.machine() != 'arm64':
        raise ValueError('windows-crossover requires an Apple Silicon macOS host')
    starting_revision = clean_revision()
    script = FIXTURES.parent / 'windows_session_checkpoint.py'
    row = {'case': 'snapshot.session', 'result': 'PASS', 'fixture_sha256': file_sha256(args.fixture)}
    try:
        result = run([sys.executable, script, args.worker, args.fixture, args.crossover_wine, args.crossover_bottle],
                     timeout=240)
        detail = result.stdout.decode(errors='replace') + result.stderr.decode(errors='replace')
        atomic_write(args.out / 'raw' / 'windows-crossover-snapshot.session.log', detail)
        if result.returncode:
            row.update(result='FAIL', detail=detail.strip().splitlines()[-1] if detail.strip() else str(result.returncode))
    except (OSError, subprocess.TimeoutExpired) as error:
        row.update(result='FAIL', detail=str(error))
    print(f"{row['result']} snapshot.session {row.get('detail', '')}".rstrip(), flush=True)
    save_report(args, args.platform, 'windows-crossover-session-snapshots', [row], starting_revision)
    if row['result'] == 'FAIL':
        raise SystemExit(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest='action', required=True)
    build = actions.add_parser('build', help='build shared Linux ELF probes')
    build.add_argument('directory', type=Path)
    build.add_argument('--arch', action='append', required=True, choices=('x86_64', 'aarch64'))
    build.add_argument('--zig', default=os.environ.get('ZIG', 'zig'))
    probe = actions.add_parser('run', help='run probes and refresh Markdown, including failed results')
    probe.add_argument('--platform', required=True, choices=TARGETS)
    probe.add_argument('--fixtures', type=lambda p: Path(p).resolve(), required=True)
    probe.add_argument('--go-fixtures', type=lambda p: Path(p).resolve(), help='also run the shared Go workloads')
    probe.add_argument('--out', type=Path, required=True)
    probe.add_argument('--markdown', type=Path)
    probe.add_argument('--worker', type=lambda p: Path(p).resolve(),
                       help='the built launcher; vmia.wasm for wasm-node-x86_64')
    probe.add_argument('--engine-test', action='store_true',
                       help='windows-x64: the worker is vmia-engine-test.exe, which has no AppContainer')
    probe.add_argument('--node', default='node', help='Node 22+ for wasm-node-x86_64 (default: node)')
    probe.add_argument('--wine-home', type=Path, help='prepared Wine home for the WoW64 probe')
    probe.add_argument('--wine-locale', type=Path, help='glibc locale directory containing C.utf8')
    probe.add_argument('--wine-rootfs', type=lambda p: Path(p).resolve(), help='clean Rosetta Alpine image with Wine')
    probe.add_argument('--strace-rootfs', type=lambda p: Path(p).resolve(), help='clean Alpine x86-64 rootfs')
    probe.add_argument('--strace-tools', type=lambda p: Path(p).resolve(),
                       help='directory containing Alpine usr/bin/strace and its usr/lib dependencies')
    probe.add_argument('--perf-rootfs', type=lambda p: Path(p).resolve(), help='clean Alpine x86-64 rootfs')
    probe.add_argument('--perf-tools', type=lambda p: Path(p).resolve(),
                       help='directory containing Alpine usr/bin/perf and its usr/lib dependencies')
    probe.add_argument('--perf', type=lambda p: Path(p).resolve(),
                       help='Linux x86-64 perf executable that the Linux worker runs as a guest')
    probe.add_argument('--crossover-wine', type=lambda p: Path(p).resolve())
    probe.add_argument('--crossover-bottle')
    probe.add_argument('--crossover-serial-prefix', type=lambda p: Path(p).resolve(),
                       help='dedicated CrossOver bottle directory for temporary virtual COM mappings')
    probe.add_argument('--serial-pair', nargs=2, metavar=('COM_A', 'COM_B'),
                       help='two connected virtual COM ports already installed on native Windows')
    probe.add_argument('--serial-loopback', type=Path, help='USB serial device with a physical TX/RX loopback')
    probe.add_argument('--case', action='append')
    snapshots = actions.add_parser('linux-snapshots', help='collect Linux results from the retired snapshot format check')
    snapshots.add_argument('--worker', type=lambda p: Path(p).resolve(), required=True)
    snapshots.add_argument('--out', type=Path, required=True)
    snapshots.add_argument('--markdown', type=Path)
    session = actions.add_parser('session-snapshots', help='run same-host whole-session checkpoint regressions')
    session.add_argument('--platform', choices=('windows-crossover',), required=True)
    session.add_argument('--worker', type=lambda p: Path(p).resolve(), required=True)
    session.add_argument('--fixture', type=lambda p: Path(p).resolve(), required=True)
    session.add_argument('--crossover-wine', type=lambda p: Path(p).resolve(), required=True)
    session.add_argument('--crossover-bottle', required=True)
    session.add_argument('--out', type=Path, required=True)
    session.add_argument('--markdown', type=Path)
    args = parser.parse_args()
    if args.action == 'build':
        for architecture in dict.fromkeys(args.arch):
            build_fixtures(args.directory.resolve(), architecture, args.zig)
    else:
        try:
            if args.action == 'linux-snapshots':
                run_linux_snapshots(args)
            elif args.action == 'session-snapshots':
                run_session_snapshots(args)
            else:
                run_probes(args)
        except ValueError as error:
            parser.error(str(error))


if __name__ == '__main__':
    main()
