import mmap, os, sys, time
from pathlib import Path

def usage(pid, quiet=False):
    proc = Path("/proc") / str(pid)
    fields = (proc / "stat").read_text().rsplit(")", 1)[1].split()
    cpu = int(fields[11]) + int(fields[12])
    vsz, rss = int(fields[20]) // 1024, int(fields[21]) * 4
    if not quiet:
        print("pid", pid, "cpu ticks", cpu, "VSZ KiB", vsz, "RSS KiB", rss, flush=True)
    assert 0 < rss <= vsz
    return cpu, vsz, rss

# Allocate a sparse mapping large enough to exercise working-set filtering.
# Merely observing it must not fault pages into the guest.
own = os.getpid()
base = usage(own)
sparse = mmap.mmap(-1, 384 << 20, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
empty = usage(own)
assert empty[1] >= base[1] + 384 * 1024 and abs(empty[2] - base[2]) < 8192
for offset in range(0, len(sparse), 16 * 4096):
    sparse[offset] = 1
time.sleep(1.15)
touched = usage(own)
assert 20 * 1024 < touched[2] - empty[2] < 28 * 1024
sparse.close()
released = usage(own)
assert abs(released[2] - base[2]) < 8192
print("Sparse guest RSS and immediate unmap passed", flush=True)

reader, writer = os.pipe()
pid = os.fork()
if not pid:
    os.close(writer)
    if os.read(reader, 1) != b"x": os._exit(1)
    data = mmap.mmap(-1, 48 << 20, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
    for offset in range(0, len(data), 4096): data[offset] = 42
    stop = time.monotonic() + 3.4
    while time.monotonic() < stop: pass
    os.read(reader, 1)
    data.close()
    if os.read(reader, 1) == b"z":
        for _ in range(40):
            tmp = mmap.mmap(-1, 2 << 20, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
            tmp[0] = 1
            time.sleep(0.005)
            tmp.close()
            time.sleep(0.005)
        os.read(reader, 1)
    os._exit(0)

os.close(reader)
try:
    time.sleep(1.4)
    before = usage(pid)
    parent = usage(os.getpid())
    os.write(writer, b"x")
    time.sleep(2.6)
    high = usage(pid)
    idle = usage(os.getpid())
    assert high[0] - before[0] > idle[0] - parent[0] + 10
    assert high[1] - before[1] >= 48 * 1024 and high[2] - before[2] >= 32 * 1024
    assert abs(idle[1] - parent[1]) < 8192
    proc = Path("/proc") / str(pid)
    status = {k: int(v.split()[0]) for k,v in (line.split(":",1) for line in
              (proc / "status").read_text().splitlines()) if k in ("VmRSS","VmSize")}
    pages = list(map(int,(proc / "statm").read_text().split()))
    assert len(pages) == 7 and pages[0] * 4 == status["VmSize"] == high[1]
    assert abs(pages[1] * 4 - status["VmRSS"]) < 2048
    assert abs(high[2] - status["VmRSS"]) < 2048
    os.write(writer, b"y")
    time.sleep(2.5)
    after = usage(pid)
    assert after[0] >= high[0] and high[1] - after[1] >= 48 * 1024
    assert high[2] - after[2] >= 32 * 1024
    os.write(writer, b"z")
    for _ in range(64):
        usage(pid, quiet=True)  # RSS and VSZ must describe the same set of mappings.
        time.sleep(0.004)
    print("Concurrent map/unmap and remote RSS reads passed", flush=True)
finally:
    os.close(writer)
    assert os.waitpid(pid, 0) == (pid, 0)
print("Live per-process CPU, VSZ, RSS and unmap passed")

# Only VMIA scopes /proc/meminfo to the processes in this test.
if "--instance" in sys.argv:
    import ctypes
    class Info(ctypes.Structure):
        _fields_ = [("uptime", ctypes.c_long), ("loads", ctypes.c_ulong * 3),
                    ("total", ctypes.c_ulong), ("free", ctypes.c_ulong),
                    ("shared", ctypes.c_ulong), ("rest", ctypes.c_byte * 128)]
    info = Info()
    libc = ctypes.CDLL(None)
    length = 24 << 20
    shared = mmap.mmap(-1, length, flags=mmap.MAP_SHARED | mmap.MAP_ANONYMOUS)
    for offset in range(0, length, 4096):
        shared[offset] = 42
    ready, notify = os.pipe()
    reader, writer = os.pipe()
    child = os.fork()
    if not child:
        os.close(ready)
        os.close(writer)
        private = mmap.mmap(-1, length, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
        for offset in range(0, length, 4096):
            private[offset] = shared[offset]
        shared[0] = 99
        os.write(notify, b"x")
        os.read(reader, 1)
        os._exit(0)
    os.close(notify)
    os.close(reader)
    try:
        assert os.read(ready, 1) == b"x" and shared[0] == 99
        time.sleep(1.2)
        mem = {k.rstrip(":"): int(v) for k,v,*_ in (s.split() for s in Path("/proc/meminfo").read_text().splitlines())}
        used = mem["MemTotal"] - mem["MemFree"]
        total = usage(own)[2] + usage(child)[2]
        print("Instance KiB", used, "sum RSS", total, "Shmem", mem["Shmem"], flush=True)
        assert abs(mem["Shmem"] - length // 1024) < 2048
        assert abs(total - used - length // 1024) < 2048
        assert libc.sysinfo(ctypes.byref(info)) == 0
        assert info.total // 1024 == mem["MemTotal"]
        assert abs(info.free // 1024 - mem["MemFree"]) < 2048
        assert info.shared // 1024 == mem["Shmem"]
    finally:
        os.close(writer)
        os.close(ready)
        assert os.waitpid(child, 0) == (child, 0)
    shared.close()
    time.sleep(1.2)
    mem = {k.rstrip(":"): int(v) for k,v,*_ in (s.split() for s in Path("/proc/meminfo").read_text().splitlines())}
    assert mem["Shmem"] < 2048 and abs(mem["MemTotal"] - mem["MemFree"] - usage(own)[2]) < 2048
    print("Shared page deduplication and child exit passed")
