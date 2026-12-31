"""Small raw-page regression for check L. The paired run covers the real LZ4 codec."""
import hashlib
import io
from pathlib import Path
import random
import struct
import sys
import tempfile

from handoff_bytes import PAGE, check, encode, pack_index, reconstruct

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "runtime/tools"))
import handoff  # noqa: E402


def test_wire(work):
    owner = handoff.token()
    source = work / "cut.snap"
    prior = fixture(b"A" * PAGE)
    # Change metadata but preserve the stored group in the pool.
    current = prior.replace(struct.pack("<HI", 62, PAGE), struct.pack("<HI", 183, PAGE))
    check(current != prior)
    source.write_bytes(current)
    sha = handoff.digest(source)
    with handoff.cached_cut(source, sha) as cached:
        check(cached is not None)
    for path, expected in ((source, "0" * 64), (work / "evicted", sha)):
        with handoff.cached_cut(path, expected) as cached:
            check(cached is None)
    for n, base in enumerate((None, io.BytesIO(fixture(b"B" * PAGE)), io.BytesIO(prior))):
        buf = io.BytesIO()
        sent = handoff.transmit(source, buf, owner, indexed=handoff.index_runs(base))
        check((sent < len(current)) == (n == 2))
        check(len(buf.getvalue().split(b"\n", 1)[1]) == sent)
        buf.seek(0)
        target = work / str(n)
        check(handoff.receive(buf, target, base) == (owner, sha, sent))
        check(target.read_bytes() == current)
    wire = buf.getvalue()
    # Include the nested headers, literal gaps, skipped records, and bytes
    # after the last indexed run. No second pass over the current cut.
    class ForwardOnly(io.BytesIO):
        consumed = 0

        def read(self, count=-1):
            check(self.tell() == self.consumed and 0 <= count <= handoff.WINDOW)
            part = super().read(count)
            self.consumed += len(part)
            return part

    for data in (current, current[:-1], current + b"tail", b"unrecognized", prior[:35]):
        reader = ForwardOnly(data)
        checksum = hashlib.sha256()
        handoff.make_delta(reader, len(data), handoff.index_runs(io.BytesIO(prior)), checksum)
        check(reader.consumed == len(data) and checksum.digest() == hashlib.sha256(data).digest())

    for n, (offer, base) in enumerate(((wire, b""), (wire, fixture(b"X" * PAGE)),
                                       (wire[:-1], prior), (wire[:-1] + b"x", prior),
                                       (wire.replace(sha.encode(), b"0" * 64), prior))):
        try:
            handoff.receive(io.BytesIO(offer), work / ("bad" + str(n)), io.BytesIO(base) if base else None)
        except RuntimeError:
            continue
        raise AssertionError("accepted an incomplete or mismatched return")
    for span in ((1, 0), (0, 100), (len(prior), 100), (1, 101)):
        try:
            patch = struct.pack("<QQQ", 100, *span)
            handoff.apply_delta(io.BytesIO(patch), len(patch), io.BytesIO(prior), io.BytesIO())
        except RuntimeError:
            continue
        raise AssertionError("accepted invalid span")
    # An unchanged stored run between two changed runs should survive a
    # shifted start without matching the original offset or decoding LZ4.
    def mixed(a, b):
        return HEADER + record(4, a) + record(4, b"stored" * 100, PACKED) + record(4, b) + record(0, b"")

    base = mixed(b"X" * PAGE, b"Y" * PAGE)
    updated = mixed(b"Z" * (2 * PAGE), b"W" * PAGE)
    source.write_bytes(updated)
    wire = io.BytesIO()
    indexed = handoff.index_runs(io.BytesIO(base))
    sent = handoff.transmit(source, wire, owner, indexed=indexed)
    check(sent < len(updated))
    wire.seek(0)
    handoff.receive(wire, work / "mixed", io.BytesIO(base))
    check((work / "mixed").read_bytes() == updated)
    test_groups(work, owner)
    print("PASS full and incremental transfers, cache eviction and rejection of changed inputs")


def test_groups(work, owner):
    """Groups are found wherever they are in the pool, compressed ones whole, others page by page."""
    size = 16 * PAGE
    noise = [random.Random(n).randbytes(size) for n in range(6)]  # stored as they are
    packed = [random.Random(-n).randbytes(9000) for n in range(1, 5)]  # as if LZ4 had made them

    def cut(name, *groups):
        path = work / name
        path.write_bytes(HEADER + record(1, struct.pack("<HI", 62, PAGE)) + pool(size, *groups) + record(0, b""))
        return path

    def moved(old, new):
        with old.open("rb") as base:
            wire = io.BytesIO()
            sent = handoff.transmit(new, wire, owner, indexed=handoff.index_runs(base))
            wire.seek(0)
            target = work / (new.name + ".back")
            check(handoff.receive(wire, target, base) == (owner, handoff.digest(new), sent))
            check(target.read_bytes() == new.read_bytes() and not wire.read())
            return sent

    old = cut("groups", noise[0], (2, packed[0]), noise[1], (3, 0), (2, packed[1]), noise[2], noise[3])
    framing = 400  # the header, the index and the spans
    check(moved(old, old) < framing)
    # A new group first, so that all others have another number and offset, and one gone from the middle.
    check(moved(old, cut("moved", (2, packed[2]), noise[0], (2, packed[0]), (3, 1), noise[2], noise[3]))
          < len(packed[2]) + framing)
    # A page changed in the first group, after a new one and in a group that follows such a group.
    def dirty(data, page):
        return data[:page * PAGE] + bytes(PAGE) + data[(page + 1) * PAGE:]
    check(moved(old, cut("dirty", dirty(noise[0], 0), (2, packed[0]), noise[1], (3, 0), (2, packed[1]),
                         dirty(noise[2], 15), dirty(noise[3], 7))) < 3 * PAGE + framing)
    # A changed compressed group is sent whole. A group of the last cut may be named more than once.
    check(9000 < moved(old, cut("again", noise[0], (2, packed[3]), noise[1], noise[0])) < 9000 + framing)
    # No more is taken from the base than all of it, which is what a receiver allows.
    once = cut("once", noise[0])
    check(moved(once, cut("twice", noise[0], noise[0], noise[0])) > 2 * size)
    # A damaged index leaves the rest literal.
    broken = once.read_bytes().replace(struct.pack("<II", size, 1), struct.pack("<II", size, 1 << 29))
    (work / "broken").write_bytes(broken)
    check(moved(old, work / "broken") == len(broken))


def test_large(work):
    # Cross the former cutoff on both sides. Touch one interior page per MiB.
    old, new = work / "old", work / "new"
    run = 16 * PAGE
    body = b"A" * run
    dirty = body[:PAGE] + b"B" * PAGE + body[2*PAGE:]
    with old.open("wb") as a, new.open("wb") as b:
        for f in (a, b):
            f.write(HEADER)
        for n in range(1024):
            addr = struct.pack("<Q", n * run)
            a.write(record(4, addr + body))
            b.write(record(4, addr + (body if n % 16 else dirty)))
    wire = io.BytesIO()
    owner, sha = handoff.token(), handoff.digest(new)
    with handoff.cached_cut(old, handoff.digest(old)) as base:
        sent = handoff.transmit(new, wire, owner, indexed=handoff.index_runs(base))
        check(64 * PAGE <= sent < 128 * PAGE)
        check(wire.tell() - sent < 160)
        wire.seek(0)
        check(handoff.receive(wire, work / "large", base) == (owner, sha, sent))
        check(not wire.read())

    # An actual literal span and patch above 64 MiB must also stream.
    with new.open("ab") as f:
        f.write(struct.pack("<IIQ", 1, 1, (64 << 20) + 1))
        f.truncate(f.tell() + (64 << 20) + 1)
    with old.open("rb") as base, tempfile.TemporaryFile(dir=work) as wire:
        sha = handoff.digest(new)
        sent = handoff.transmit(new, wire, owner, indexed=handoff.index_runs(base))
        check(64 << 20 < sent < 65 << 20)
        wire.seek(0)
        check(handoff.receive(wire, work / "literal", base) == (owner, sha, sent))
        check(not wire.read())

    # Exercise high offset bits without writing a multi-GiB fixture.
    offset = (1 << 32) + PAGE
    with tempfile.TemporaryFile(dir=work) as sparse:
        sparse.seek(offset)
        sparse.write(body)
        patch = struct.pack("<QQQ", run, offset + 1, run)
        restored = io.BytesIO()
        handoff.apply_delta(io.BytesIO(patch), len(patch), sparse, restored)
        check(restored.getvalue() == body)
    print("PASS large file-backed delta, partial raw runs and 64-bit offsets")


class Stored:
    # Leave all residuals uncompressed, so their byte counts are deterministic.
    compress = staticmethod(bytes)


HEADER = struct.pack("<8sII", b"VMIASNAP", 3, 0)
PACKED = 1 << 8


def record(kind, body, flags=0):
    return struct.pack("<IIQ", kind, 1 | flags, len(body)) + body


def pool(size, *groups):
    """A pool of groups: bytes stored as they are, or (codec, stored), or (3, the same one's number)."""
    words, stored = b"", b""
    for group in groups:
        codec, data = (0, group) if isinstance(group, bytes) else group
        if codec == 3:
            words += struct.pack("<I", 3 << 30 | data)
        else:
            words += struct.pack("<I", codec << 30 | len(data))
            stored += data
    return record(35, struct.pack("<II", size, len(groups)) + words + stored)


def fixture(raw):
    end = record(0, b"")
    member = HEADER + record(1, struct.pack("<HI", 62, PAGE)) + end
    return HEADER + record(16, struct.pack("<I", 1) + member) + pool(len(raw), raw, (3, 0)) + end


def test(pack):
    index = pack_index(pack)
    image = next(iter(index))
    old, new = b"A" * PAGE, b"B" * PAGE
    check(old not in index and new not in index)
    prior = fixture(image + old)
    current = fixture(image + old + 2 * new)
    for base, extra in ((b"", 0), (prior, PAGE)):
        wire, stats, _ = encode(current, pack, index, Stored, base)
        check(stats["pack_bytes"] == PAGE and stats.get("prior_bytes", 0) == extra)
        check(stats["mixed_payload"] == stats["cold_payload"] == 4 * PAGE)
        check(stats["residual_payload"] == 3 * PAGE - extra)
        check(len(wire) == stats["metadata"] + stats["framing"] + stats["residual_payload"] < len(current))
        check(reconstruct(wire, pack, Stored, base) == current)
        for data, root, previous in ((wire, pack + b"x", base), (wire, pack, current),
                                     (wire[:-1] + b"x", pack, base)):
            try:
                reconstruct(data, root, Stored, previous)
            except ValueError:
                continue
            raise AssertionError("accepted a changed input")
    print("PASS handoff byte accounting and reconstruction")


if __name__ == "__main__":
    test(Path(sys.argv[1]).read_bytes())
    with tempfile.TemporaryDirectory() as directory:
        test_wire(Path(directory))
        test_large(Path(directory))
