"""Memory of a process tree, for tests/perf/bench.py (the mem.* cases), which imports it.

    python3 memory.py PID...

Prints, summed over each PID and all its descendants: the number of processes, Rss, Pss, private
memory (clean and dirty), and the size of private writable mappings, which is what Linux charges
to the commit limit (Committed_AS) for them. Sizes are in KiB.

Memory is summed once per address space, not per process. A process made with clone(CLONE_VM)
without CLONE_THREAD (the Linux worker's keeper is one) is a process of its own whose smaps shows
the address space it shares, every page of it again; counting it would add that memory twice.
Processes are told apart by kcmp(KCMP_VM), the kernel's own answer to whether two share an mm.
"""

import ctypes
import errno
import os
import platform
import sys

KCMP_VM = 1
SYS_KCMP = {"x86_64": 312, "aarch64": 272}

_libc = ctypes.CDLL(None, use_errno=True)


def same_address_space(a, b):
    """Whether processes A and B share one address space; None if either has gone."""
    number = SYS_KCMP.get(platform.machine())
    if number is None:
        raise RuntimeError(f"memory.py: no kcmp system call number for {platform.machine()}")
    result = _libc.syscall(number, a, b, KCMP_VM, 0, 0)
    if result >= 0:
        return result == 0
    error = ctypes.get_errno()
    if error == errno.ESRCH:
        return None
    # Without kcmp a shared address space would be counted twice: refuse rather than report it.
    raise RuntimeError(f"memory.py: kcmp({a}, {b}, KCMP_VM): {os.strerror(error)}")


def children():
    """Maps each pid to the pids whose parent it is."""
    tree = {}
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        try:
            with open(f"/proc/{name}/stat") as f:
                # The command name is in parentheses and may contain spaces.
                fields = f.read().rsplit(")", 1)[1].split()
        except OSError:
            continue
        tree.setdefault(int(fields[1]), []).append(int(name))
    return tree


def descendants(root):
    tree, found, todo = children(), [], [root]
    while todo:
        pid = todo.pop()
        found.append(pid)
        todo.extend(tree.get(pid, []))
    return found


def measure(pid):
    totals = {"Rss": 0, "Pss": 0, "Private": 0, "Commit": 0}
    writable_private = False
    try:
        with open(f"/proc/{pid}/smaps") as f:
            for line in f:
                parts = line.split()
                if "-" in parts[0] and len(parts) >= 2 and len(parts[1]) == 4:
                    perms = parts[1]
                    writable_private = perms[1] == "w" and perms[3] == "p"
                    continue
                key = parts[0].rstrip(":")
                if key == "Size" and writable_private:
                    totals["Commit"] += int(parts[1])
                elif key in ("Rss", "Pss"):
                    totals[key] += int(parts[1])
                elif key in ("Private_Clean", "Private_Dirty"):
                    totals["Private"] += int(parts[1])
    except OSError:
        return None
    return totals


def shares_with(pid, counted):
    """Whether PID's address space is one of COUNTED's; None if PID has gone."""
    for other in counted:
        same = same_address_space(pid, other)
        if same is None and not os.path.exists(f"/proc/{pid}"):
            return None
        if same:
            return True
    return False


def tree(roots):
    """Sums over ROOTS and all their descendants, memory once per address space:
    {"processes", "address_spaces", "Rss", "Pss", "Private", "Commit"}."""
    pids = [pid for root in roots for pid in descendants(int(root))]
    sums = {"processes": 0, "address_spaces": 0, "Rss": 0, "Pss": 0, "Private": 0, "Commit": 0}
    counted = []
    for pid in pids:
        shared = shares_with(pid, counted)
        m = None if shared else measure(pid)
        if shared is None or (not shared and m is None):
            continue
        sums["processes"] += 1
        if shared:
            continue
        counted.append(pid)
        sums["address_spaces"] += 1
        for key in m:
            sums[key] += m[key]
    return sums


def main():
    sums = tree(sys.argv[1:])
    print(f"processes {sums['processes']} address_spaces {sums['address_spaces']} rss {sums['Rss']} "
          f"pss {sums['Pss']} private {sums['Private']} commit {sums['Commit']}")


if __name__ == "__main__":
    main()
