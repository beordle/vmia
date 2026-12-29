#!/usr/bin/env python3
"""What the processes of a hung test are doing, before the harness ends them (50-flaky.md, section 4).

    python3 tests/flaky/state.py PID...        # writes the report on standard output

It answers two questions a killed test leaves open: was it stuck or only slow (each thread's CPU time
over two samples, beside the machine's load), and where does each thread stand (its system call, a
futex's word against the value it waits for, and its host stack). It needs nothing but /proc: no
debugger on the runner. The processes are STOPPED for the stacks and left so: the caller kills them.

The stack is a scan, not an unwind: the words above the stack pointer that point just after a call
instruction in a mapped file, named from the file's symbol table. A frame that has returned may be
among them; the first few are what counts. On AArch64 the caller of a function that calls nothing (libc's
syscall()) is in a register /proc does not show, and is missing. Linux only (elsewhere it says so).
"""

import bisect
import os
from pathlib import Path
import platform
import re
import signal
import struct
import sys
import time

INTERVAL = 1.0          # seconds between the two samples
MAX_PROCESSES = 24      # described in full: the oldest, which others wait for, and the newest
MAX_THREADS = 24        # of a process
MAX_FRAMES = 14
STACK_BYTES = 16 * 1024
STOP_WAIT = 2.0         # seconds for the stopped threads to be stopped
X86 = platform.machine() == 'x86_64'
# The calls a thread sleeps in; any other is given by its number.
CALLS = ({0: 'read', 1: 'write', 7: 'poll', 23: 'select', 34: 'pause', 35: 'nanosleep', 45: 'recvfrom',
          47: 'recvmsg', 61: 'wait4', 128: 'rt_sigtimedwait', 130: 'rt_sigsuspend', 202: 'futex',
          230: 'clock_nanosleep', 232: 'epoll_wait', 247: 'waitid', 270: 'pselect6', 271: 'ppoll',
          281: 'epoll_pwait', 449: 'futex_waitv'} if X86 else
         {22: 'epoll_pwait', 63: 'read', 64: 'write', 72: 'pselect6', 73: 'ppoll', 95: 'waitid', 98: 'futex',
          101: 'nanosleep', 115: 'clock_nanosleep', 133: 'rt_sigsuspend', 137: 'rt_sigtimedwait',
          207: 'recvfrom', 212: 'recvmsg', 260: 'wait4', 449: 'futex_waitv'})


def _read(path):
    try:
        return Path(path).read_text(errors='replace')
    except OSError:
        return ''


def _stat(path):
    """(name, state, parent, CPU ticks) of a /proc/.../stat, or None."""
    text = _read(path)
    if ')' not in text:
        return None
    name, rest = text[text.index('(') + 1:text.rindex(')')], text.rsplit(')', 1)[1].split()
    return name, rest[0], int(rest[1]), int(rest[11]) + int(rest[12])


def _threads(pid):
    try:
        return sorted(int(name) for name in os.listdir(f'/proc/{pid}/task'))
    except OSError:
        return []


class _Symbols:
    """The functions of ELF files, by the files' own addresses; each file is read once."""

    def __init__(self):
        self.files = {}

    def _load(self, path):
        with open(path, 'rb') as file:
            data = file.read()
        if data[:6] != b'\x7fELF\x02\x01':
            return [], [], []
        program, sections = struct.unpack_from('<QQ', data, 32)
        program_size, programs, section_size, count = struct.unpack_from('<HHHH', data, 54)
        loads = []
        for index in range(programs):
            kind, _, offset, address, _, size = struct.unpack_from('<IIQQQQ', data, program + index * program_size)
            if kind == 1:
                loads.append((offset, size, address))
        headers = [struct.unpack_from('<IIQQQQII', data, sections + index * section_size) for index in range(count)]
        functions = {}
        for kind in (2, 11):  # SHT_SYMTAB, else SHT_DYNSYM
            for header in headers:
                if header[1] != kind:
                    continue
                names = headers[header[6]][4]
                for at in range(header[4], header[4] + header[5], 24):
                    name, info, _, section, value, size = struct.unpack_from('<IBBHQQ', data, at)
                    if info & 15 == 2 and section:
                        end = data.index(b'\0', names + name)
                        functions[value] = (data[names + name:end].decode(errors='replace'), size)
            if functions:
                break
        starts = sorted(functions)
        return loads, starts, [functions[start] for start in starts]

    def name(self, path, offset):
        """'function+0x12' of a file offset, or None where the file does not say."""
        if path not in self.files:
            try:
                self.files[path] = self._load(path)
            except (OSError, ValueError, IndexError, struct.error):
                self.files[path] = [], [], []
        loads, starts, functions = self.files[path]
        for start, size, address in loads:
            if start <= offset < start + size:
                value = address + offset - start
                index = bisect.bisect_right(starts, value) - 1
                if index >= 0 and value <= starts[index] + max(functions[index][1], 1):
                    return f'{functions[index][0]}+{value - starts[index]:#x}'
        return None


class _Memory:
    def __init__(self, pid, symbols):
        self.symbols = symbols
        self.code = []    # (start, end, file offset, path) of the executable mappings of files
        for line in _read(f'/proc/{pid}/maps').splitlines():
            fields = line.split(None, 5)
            if len(fields) == 6 and 'x' in fields[1] and fields[5].startswith('/'):
                start, end = (int(part, 16) for part in fields[0].split('-'))
                self.code.append((start, end, int(fields[2], 16), fields[5]))
        try:
            self.file = os.open(f'/proc/{pid}/mem', os.O_RDONLY)
        except OSError:
            self.file = -1

    def close(self):
        if self.file >= 0:
            os.close(self.file)

    def read(self, address, size):
        try:
            return os.pread(self.file, size, address) if self.file >= 0 else b''
        except (OSError, OverflowError):
            return b''

    def where(self, address):
        for start, end, offset, path in self.code:
            if start <= address < end:
                name = self.symbols.name(f'{path}', address - start + offset)
                return name or f'{os.path.basename(path)}+{address - start + offset:#x}'
        return None

    def returns_to(self, address):
        """Whether a call instruction ends at address, in a mapped file."""
        if not any(start < address < end for start, end, _, _ in self.code):
            return False
        if X86:
            before = self.read(address - 7, 7)
            if len(before) < 7:
                return False
            # call rel32; call r/m64, whose ModRM byte has 2 in its middle field, of 2 to 7 bytes
            return before[2] == 0xE8 or any(before[at] == 0xFF and before[at + 1] >> 3 & 7 == 2 for at in range(6))
        word = self.read(address - 4, 4)
        if len(word) < 4:
            return False
        value = struct.unpack('<I', word)[0]
        return value >> 26 == 0x25 or value & 0xFFFFFC1F == 0xD63F0000  # bl, blr

    def stack(self, pointer):
        data = b''
        while len(data) < STACK_BYTES:
            piece = self.read(pointer + len(data), 4096 - (pointer + len(data)) % 4096)
            if not piece:
                break
            data += piece
        frames = []
        for (word,) in struct.iter_unpack('<Q', data[:len(data) & ~7]):
            if self.returns_to(word):
                frames.append(self.where(word))
                if len(frames) == MAX_FRAMES:
                    break
        return frames


def _call(line, memory):
    """A /proc/.../syscall line in words."""
    fields = line.split()
    if len(fields) < 9:
        return 'in no system call' if line.startswith('-1 ') else line or 'gone'
    number, arguments = int(fields[0]), [int(field, 16) for field in fields[1:7]]
    name = CALLS.get(number, f'system call {number}')
    if name == 'futex':
        word = memory.read(arguments[0], 4)
        value = struct.unpack('<I', word)[0] if len(word) == 4 else None
        operation = arguments[1] & 127
        if operation in (0, 9) and value is not None:  # FUTEX_WAIT, FUTEX_WAIT_BITSET
            expected = arguments[2] & 0xFFFFFFFF
            timed = '' if arguments[3] else ', no timeout'
            return (f'futex wait on {arguments[0]:#x} for a change from {expected:#x}: it is {value:#x}'
                    f'{"" if value == expected else " (CHANGED: its wake is on its way, or was lost)"}{timed}')
        return f'futex operation {operation} on {arguments[0]:#x}'
    return f'{name}({", ".join(f"{argument:#x}" for argument in arguments[:4])})'


def _same_call(before, stopped):
    """Whether a thread that slept in the call `before` was in it until the stop, which made its line
    `stopped`, of no call: its stack is the same, and its place too, or the call's instruction again,
    where the kernel puts a thread that is to restart the call."""
    if stopped[:1] != ['-1'] or len(stopped) < 3 or len(before) < 9 or not before[0].isdigit():
        return False
    return before[-2] == stopped[-2] and int(before[-1], 16) - int(stopped[-1], 16) in (0, 4)


def _sample(pids):
    return {(pid, thread): _stat(f'/proc/{pid}/task/{thread}/stat') for pid in pids for thread in _threads(pid)}


def _stop(pids):
    for pid in pids:
        try:
            os.kill(pid, signal.SIGSTOP)
        except OSError:
            pass
    deadline = time.monotonic() + STOP_WAIT
    while time.monotonic() < deadline:
        states = [stat[1] for stat in _sample(pids).values() if stat]
        if all(state in 'TtZXx' for state in states):
            return
        time.sleep(0.02)


def report(pids):
    """The report of the processes, which it leaves stopped."""
    if sys.platform != 'linux':
        return 'state: only read on Linux\n'
    pids = [pid for pid in dict.fromkeys(pids) if _stat(f'/proc/{pid}/stat')]
    ticks = os.sysconf('SC_CLK_TCK')
    first, began = _sample(pids), time.monotonic()
    time.sleep(INTERVAL)
    second, elapsed = _sample(pids), time.monotonic() - began
    used = sum(stat[3] - first[key][3] for key, stat in second.items() if stat and first.get(key)) / ticks
    lines = [f'state: {len(pids)} processes; load {_read("/proc/loadavg").strip()}; '
             f'{os.cpu_count()} CPUs, {len(os.sched_getaffinity(0))} of them the harness\'s',
             f'state: in {elapsed:.1f} s its threads used {used:.2f} s of CPU time: '
             + ('none ran: it is stuck' if used == 0 else 'some ran: it is slow, or it spins')]
    pressure = _read('/proc/pressure/cpu').splitlines()
    if pressure:
        lines.append(f'state: CPU pressure {pressure[0]}')
    # AArch64 forgets the call a thread sleeps in as the stop interrupts it: asked before, too.
    asleep = {(pid, thread): _read(f'/proc/{pid}/task/{thread}/syscall').strip() for pid, thread in second}
    _stop(pids)
    shown = pids if len(pids) <= MAX_PROCESSES else pids[:MAX_PROCESSES // 2] + pids[-MAX_PROCESSES // 2:]
    if len(shown) < len(pids):
        lines.append(f'state: {len(pids) - len(shown)} processes between the oldest and the newest are left out')
    symbols = _Symbols()
    for pid in shown:
        stat = _stat(f'/proc/{pid}/stat')
        if not stat:
            continue
        command = _read(f'/proc/{pid}/cmdline').replace('\0', ' ').strip()
        lines.append(f'process {pid} (parent {stat[2]}, {stat[1]}): {command[:100] or stat[0]}')
        memory = _Memory(pid, symbols)
        if memory.file < 0 and stat[1] not in 'ZX':
            lines.append('  its memory cannot be read: no stacks')
        threads = [key for key in second if key[0] == pid]
        for key in threads[:MAX_THREADS]:
            if not second[key]:
                continue
            name, state, _, total = second[key]
            before = first[key][3] if first.get(key) else 0
            # Read once every thread is stopped: a futex's word and its waiter's are of one moment.
            line = _read(f'/proc/{pid}/task/{key[1]}/syscall').strip()
            stopped = line.split()
            if _same_call(asleep[key].split(), stopped):
                line = asleep[key]
            lines.append(f'  thread {key[1]} {name}: {state}, CPU {total / ticks:.2f} s (+{(total - before) / ticks:.2f}); '
                         f'{_call(line, memory)}')
            if len(stopped) >= 3 and re.fullmatch('0x[0-9a-f]+', stopped[-2]):
                pointer, counter = int(stopped[-2], 16), int(stopped[-1], 16)
                frames = [memory.where(counter) or f'{counter:#x}', *memory.stack(pointer)]
                lines.append(f'    at {" < ".join(frames)}')
        if len(threads) > MAX_THREADS:
            lines.append(f'  and {len(threads) - MAX_THREADS} more threads')
        memory.close()
    return '\n'.join(lines) + '\n'


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    sys.stdout.write(report([int(word) for word in sys.argv[1:]]))
