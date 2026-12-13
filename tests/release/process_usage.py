import mmap, os, time
from pathlib import Path

def usage(pid):
    proc = Path("/proc") / str(pid)
    fields = (proc / "stat").read_text().rsplit(")", 1)[1].split()
    cpu = int(fields[11]) + int(fields[12])
    vsz, rss = int(fields[20]) // 1024, int(fields[21]) * 4
    print("pid", pid, "cpu ticks", cpu, "VSZ KiB", vsz, "RSS KiB", rss, flush=True)
    return cpu, vsz, rss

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
    os.write(writer, b"y")
    time.sleep(2.5)
    after = usage(pid)
    assert after[0] >= high[0] and high[1] - after[1] >= 48 * 1024
    assert high[2] - after[2] >= 32 * 1024
finally:
    os.close(writer)
    assert os.waitpid(pid, 0) == (pid, 0)
print("Live per-process CPU, VSZ, RSS and unmap passed")
