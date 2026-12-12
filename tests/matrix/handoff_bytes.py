"""Offline size experiment for trusted VMIASNAP v2 test fixtures, never a restore path.

Keep all metadata intact. Substitute exact page references in the payloads
of page runs, including nested cold streams. Recreate the original LZ4 bytes
and require a byte-for-byte match. No guest bytes leave the test process.
"""
from collections import Counter
import ctypes as c
import hashlib
import json
from pathlib import Path
import stat
import struct


PAGE = 4096
HEADER = struct.Struct("<8sQ32s32s32s")  # version, original length, snapshot, pack and optional base digests
RUN = struct.Struct("<BHI")  # original codec (1 raw, 2 LZ4), pages, stored residual length
LITERAL = struct.Struct("<BI")  # tag 0, byte count


def check(ok):
    if not ok:
        raise ValueError("invalid fixture or non-identical snapshot reconstruction")


def digest(data):
    return hashlib.sha256(data).digest()


class Codec:
    """Use vMIA's exact block codec, including its match and literal choices."""

    def __init__(self, library):
        lib = c.CDLL(str(Path(library).resolve()))
        self.encode = lib.snapshot_lz4_compress
        self.decode = lib.snapshot_lz4_decompress
        args = [c.c_char_p, c.c_size_t, c.c_void_p, c.c_size_t]
        self.encode.argtypes = [*args, c.POINTER(c.c_size_t)]
        self.decode.argtypes = args

    def compress(self, data):
        if not data:
            return b""
        out = c.create_string_buffer(len(data) + len(data) // 255 + 32)
        n = c.c_size_t()
        check(self.encode(data, len(data), out, len(out), c.byref(n)) == 0)
        return out.raw[:n.value]

    def decompress(self, data, size):
        check(0 < size <= 64 * PAGE)
        out = c.create_string_buffer(size)
        check(self.decode(data, len(data), out, size) == 0)
        return out.raw


def runs(snapshot, codec):
    """Yield disjoint byte offsets into the original stream and decoded run bytes."""
    def walk(start, end, cold=False, depth=0):
        check(depth <= 2 and snapshot[start:start+16] == struct.pack("<8sII", b"VMIASNAP", 2, 0))
        pos = start + 16
        while pos < end:
            kind, _, size = struct.unpack_from("<IIQ", snapshot, pos)
            body = pos + 16
            pos = body + size
            check(pos <= end)
            if kind == 0:
                check(size == 0 and pos == end)
                return
            if kind == 1:
                check(size >= 6 and struct.unpack_from("<I", snapshot, body + 2)[0] == PAGE)
            elif kind in (16, 27):  # SESSION_MEMBER (pid prefix), COLD_BLOB
                yield from walk(body + (4 if kind == 16 else 0), pos, kind == 27, depth + 1)
            elif kind in (4, 22):  # PAGES, PAGES_COMPRESSED
                offset = body + (8 if kind == 4 else 16)
                check(offset < pos)
                raw = snapshot[offset:pos]
                if kind == 22:
                    length, method = struct.unpack_from("<IB", snapshot, body + 8)
                    check(method == 2)
                    raw = codec.decompress(raw, length)
                check(len(raw) <= 64 * PAGE and len(raw) % PAGE == 0)
                yield offset, pos, kind == 22, raw, cold
            elif kind in (23, 24):
                raise ValueError("external page sources are outside this experiment")
        check(cold)  # the cold substream can end without an END record

    yield from walk(0, len(snapshot))


def pages(data):
    for pos in range(0, len(data), PAGE):
        yield data[pos:pos + PAGE]


def pack_index(pack):
    """Match bytes exactly at guest-file page boundaries, including unaligned files."""
    magic, count, pool_end = struct.unpack_from("<8sQQ", pack)
    check(magic == b"ELFROOT3" and 24 + 40 * count <= pool_end <= len(pack))
    index = {}
    for i in range(count):
        name, offset, length, mode = struct.unpack_from("<QQQI", pack, 24 + 40 * i)
        if not stat.S_ISREG(mode) or length < PAGE:
            continue
        path = pack[name:pack.index(b"\0", name, pool_end)].decode(errors="replace")
        check(pool_end <= offset <= offset + length <= len(pack))
        for at in range(offset, offset + length - PAGE + 1, PAGE):
            index.setdefault(pack[at:at + PAGE], (at, path))
    return index


def encode(snapshot, pack, index, codec, base=b""):
    # Positive references are absolute pack offsets. Negative references
    # index unique pages in the preceding cut's stream order. Zero consumes a miss.
    prior = {}
    if base:
        for _, _, _, raw, _ in runs(base, codec):
            for page in pages(raw):
                prior.setdefault(page, -len(prior) - 1)
    wire = bytearray(HEADER.pack(b"MEASURE1", len(snapshot), digest(snapshot), digest(pack), digest(base)))
    stats, files = Counter(), Counter()

    def literal(start, end):
        if end > start:
            wire.extend(LITERAL.pack(0, end - start))
            wire.extend(snapshot[start:end])

    cursor = 0
    for start, end, compressed, raw, cold in runs(snapshot, codec):
        stats["raw_bytes"] += len(raw)
        stats["cold_payload" if cold else "hot_payload"] += end - start
        stats["lz4_payload" if compressed else "raw_payload"] += end - start
        offsets, missing = [], bytearray()
        for page in pages(raw):
            if page in index:
                offset, name = index[page]
                files[name] += PAGE
                stats["pack_bytes"] += PAGE
            elif page in prior:
                offset = prior[page]
                stats["prior_bytes"] += PAGE
            else:
                offset = 0
                missing.extend(page)
            offsets.append(offset)
        category = "unmatched" if len(missing) == len(raw) else "mixed" if missing else "matched"
        stats[category + "_payload"] += end - start
        if category == "unmatched":
            continue
        # Keep residual bytes only when the original codec can reproduce the
        # block deterministically. A literal fallback always remains possible.
        residual = codec.compress(bytes(missing))
        if len(residual) >= len(missing):
            residual = missing
        cost = RUN.size + len(offsets) * 8 + len(residual)
        if cost + LITERAL.size >= end - start or (compressed and codec.compress(raw) != snapshot[start:end]):
            stats["fallback_payload"] += end - start
            continue
        literal(cursor, start)
        wire.extend(RUN.pack(2 if compressed else 1, len(offsets), len(residual)))
        wire.extend(struct.pack(f"<{len(offsets)}q", *offsets))
        wire.extend(residual)
        stats["residual_payload"] += len(residual)
        stats["replaced_payload"] += end - start
        cursor = end
    literal(cursor, len(snapshot))
    payload = stats["lz4_payload"] + stats["raw_payload"]
    check(payload and payload == sum(stats[k + "_payload"] for k in ("matched", "mixed", "unmatched")))
    stats["metadata"] = len(snapshot) - payload
    stats["framing"] = len(wire) - (len(snapshot) - stats["replaced_payload"]) - stats["residual_payload"]
    return bytes(wire), dict(stats), dict(files.most_common(8))


def reconstruct(wire, pack, codec, base=b""):
    magic, size, sha, root, previous = HEADER.unpack_from(wire)
    check(magic == b"MEASURE1" and root == digest(pack) and previous == digest(base))
    prior = []
    if base:
        prior = list(dict.fromkeys(page for _, _, _, raw, _ in runs(base, codec) for page in pages(raw)))
    pos = HEADER.size
    restored = bytearray()
    while pos < len(wire):
        if wire[pos] == 0:
            _, length = LITERAL.unpack_from(wire, pos)
            pos += LITERAL.size
            restored.extend(wire[pos:pos + length])
            pos += length
            continue
        kind, count, length = RUN.unpack_from(wire, pos)
        check(kind in (1, 2) and 0 < count <= 64)
        pos += RUN.size
        refs = struct.unpack_from(f"<{count}q", wire, pos)
        pos += count * 8
        remaining = refs.count(0) * PAGE
        check(length <= remaining)
        data = wire[pos:pos + length]
        pos += length
        missing = pages(codec.decompress(data, remaining) if length < remaining else data)
        raw = b"".join(pack[at:at+PAGE] if at > 0 else prior[-at-1] if at < 0 else next(missing) for at in refs)
        check(len(raw) == count * PAGE)
        restored.extend(codec.compress(raw) if kind == 2 else raw)
    check(pos == len(wire) and len(restored) == size and digest(restored) == sha)
    return restored


def measure(store, authority, root, library, mode):
    codec = Codec(library)
    pack = root.read_bytes()
    check(digest(pack).hex() == authority.head()["pack"])
    index = pack_index(pack)
    cuts = authority.db.execute("SELECT * FROM receipt WHERE phase='granted' ORDER BY base").fetchall()
    check([row["base"] for row in cuts] == [0, 1])
    previous = b""
    for cut in cuts:
        snapshot = (store / (cut["attempt"] + ".snap")).read_bytes()
        check(digest(snapshot).hex() == cut["snapshot"])
        for base in ([b"", previous] if previous else [b""]):
            wire, stats, files = encode(snapshot, pack, index, codec, base)
            check(reconstruct(wire, pack, codec, base) == snapshot)
            print("node bytes", json.dumps(dict(stats, snapshot=len(snapshot), encoded=len(wire),
                  direction="return" if previous else "outbound", outbound_mode=mode,
                  reuse="pack+prior" if base else "pack", files=files, verified=True)), flush=True)
        previous = snapshot
