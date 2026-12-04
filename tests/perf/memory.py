"""Memory of a process tree, for tests/perf/bench.py (the mem.* cases), which imports it.

    python3 memory.py PID...

Prints, summed over each PID and all its descendants: the number of processes, Rss, Pss, private
memory (clean and dirty), and the size of private writable mappings, which is what Linux charges
to the commit limit (Committed_AS) for them. Sizes are in KiB.
"""

import os
import sys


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


def tree(roots):
    """Sums over ROOTS and all their descendants: {"processes", "Rss", "Pss", "Private", "Commit"}."""
    pids = [pid for root in roots for pid in descendants(int(root))]
    sums = {"processes": 0, "Rss": 0, "Pss": 0, "Private": 0, "Commit": 0}
    for pid in pids:
        m = measure(pid)
        if m is None:
            continue
        sums["processes"] += 1
        for key in m:
            sums[key] += m[key]
    return sums


def main():
    sums = tree(sys.argv[1:])
    print(f"processes {sums['processes']} rss {sums['Rss']} pss {sums['Pss']} private {sums['Private']} "
          f"commit {sums['Commit']}")


if __name__ == "__main__":
    main()
