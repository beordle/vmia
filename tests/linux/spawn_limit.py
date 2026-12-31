#!/usr/bin/env python3
"""The host's limit on threads and processes, met by an instance (host/linux/spawn_limit.h).

    spawn_limit.py PROGRAM VMIA RUN_ARGUMENTS...

RUN_ARGUMENTS end with the guest program, tests/linux/spawn_limit.c. PROGRAM `start` gives vmia a
limit it cannot start under; `running` lowers the soft limit of an instance that runs, and raises it
again. The limit is RLIMIT_NPROC, which does not bind root: started as root, this script gives root up.
"""
import os
import resource
import subprocess
import sys
import tempfile

ADVICE = b'vmia: the host refused another thread or process (EAGAIN)'
NOBODY = 65534


def descendants(root):
    children = {}
    for name in filter(str.isdigit, os.listdir('/proc')):
        try:
            with open(f'/proc/{name}/stat') as stat:
                parent = int(stat.read().rsplit(')', 1)[1].split()[1])
        except OSError:
            continue  # it ended
        children.setdefault(parent, []).append(int(name))
    found, left = [], [root]
    while left:
        pid = left.pop()
        found.append(pid)
        left += children.get(pid, [])
    return found


def set_soft(pids, soft):
    for pid in pids:
        _, hard = resource.prlimit(pid, resource.RLIMIT_NPROC)
        resource.prlimit(pid, resource.RLIMIT_NPROC, (hard if soft is None else soft, hard))


def main():
    mode, command = sys.argv[1], sys.argv[2:]
    if os.geteuid() == 0:
        os.setgroups([])
        os.setgid(NOBODY)
        os.setuid(NOBODY)
    with tempfile.TemporaryDirectory() as home:
        limit = (lambda: resource.setrlimit(resource.RLIMIT_NPROC, (1, 1))) if mode == 'start' else None
        vmia = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                cwd='/', env={**os.environ, 'HOME': home, 'VMIA_HOME': home}, preexec_fn=limit)
        said = b''
        if mode == 'running':
            for soft in (1, None):
                said += vmia.stdout.readline()
                set_soft(descendants(vmia.pid), soft)
                try:
                    vmia.stdin.write(b'\n')
                    vmia.stdin.flush()
                except BrokenPipeError:
                    break  # its status says why
        out, errors = vmia.communicate(timeout=60)
    sys.stdout.buffer.write(said + out)
    sys.stderr.buffer.write(errors)
    sys.stdout.flush()
    if errors.count(ADVICE) != 1:
        sys.exit(f'spawn_limit.py: the limits were named {errors.count(ADVICE)} times, not once')
    if mode == 'start':
        if vmia.returncode != 125 or b'cannot' not in errors:
            sys.exit(f'spawn_limit.py: status {vmia.returncode}, not vmia\'s own failure')
        return 0
    return vmia.returncode


sys.exit(main())
