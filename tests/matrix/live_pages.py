"""Linux guest. Mutate fresh pack-backed pages on both sides of a handoff."""
import ctypes
import mmap
import sys
import time

# The first executable page is nonzero and appears verbatim in the pinned pack.
# Each tick changes a new group. Even when the cut moves between ticks, the
# next host starts with untouched groups and must return their later changes.
page = mmap.PAGESIZE
with open(sys.executable, "rb") as executable:
    original = executable.read(page)
assert len(original) == page and original.startswith(b"\x7fELF")
zero = bytes(page)
flags = mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS
rw = mmap.PROT_READ | mmap.PROT_WRITE
fixed = 0x10  # Linux MAP_FIXED, only within our own mapping
libc = ctypes.CDLL(None)
libc.mmap.restype = ctypes.c_void_p
groups = 60
with mmap.mmap(-1, 4 * groups * page, flags=flags, prot=rw) as memory:
    memory[:] = original * (4 * groups)
    address = ctypes.addressof(ctypes.c_char.from_buffer(memory))
    assert libc.mprotect(ctypes.c_void_p(address), len(memory), mmap.PROT_READ) == 0
    for i in range(groups):
        pos = 4 * i * page
        # Change an unsampled byte, discard a read-only page (decommit),
        # replace one without writing to it, and keep its neighbour clean.
        first = ctypes.c_void_p(address + pos)
        assert libc.mprotect(first, page, rw) == 0
        memory[pos + page - 1] ^= 1
        assert libc.mprotect(first, page, mmap.PROT_READ) == 0
        memory.madvise(mmap.MADV_DONTNEED, pos + page, page)
        third = address + pos + 2 * page
        assert libc.mmap(ctypes.c_void_p(third), page, mmap.PROT_READ, flags | fixed, -1, 0) == third
        print(i + 1, flush=True)
        time.sleep(0.08)
    changed = original[:-1] + bytes([original[-1] ^ 1])
    expected = changed + zero + zero + original
    for i in range(groups):
        assert memory[i * 4 * page:(i + 1) * 4 * page] == expected, i
print("VERIFIED", flush=True)
