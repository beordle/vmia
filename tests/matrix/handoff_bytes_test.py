"""Small raw-page regression for check L. The paired run covers the real LZ4 codec."""
import hashlib
import io
from pathlib import Path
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
    # Change metadata but preserve the stored run in the nested cold stream.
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
        header = struct.pack("<8sII", b"VMIASNAP", 2, 0)
        return header + record(4, a) + record(22, b"stored" * 100) + record(4, b) + record(0, b"")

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
    print("PASS full and incremental transfers, cache eviction and rejection of changed inputs")


def test_large(work):
    # Cross the former cutoff on both sides. Touch one interior page per MiB.
    old, new = work / "old", work / "new"
    run = 16 * PAGE
    body = b"A" * run
    dirty = body[:PAGE] + b"B" * PAGE + body[2*PAGE:]
    with old.open("wb") as a, new.open("wb") as b:
        for f in (a, b):
            f.write(struct.pack("<8sII", b"VMIASNAP", 2, 0))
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


def record(kind, body):
    return struct.pack("<IIQ", kind, 1, len(body)) + body


def fixture(raw):
    header = struct.pack("<8sII", b"VMIASNAP", 2, 0)
    end = record(0, b"")
    cold = header + record(4, bytes(8) + raw)
    member = header + record(1, struct.pack("<HI", 62, PAGE)) + record(27, cold) + end
    return header + record(16, struct.pack("<I", 1) + member) + end


def test(pack):
    index = pack_index(pack)
    image = next(iter(index))
    old, new = b"A" * PAGE, b"B" * PAGE
    check(old not in index and new not in index)
    prior = fixture(image + old)
    current = fixture(image + old + new)
    for base, extra in ((b"", 0), (prior, PAGE)):
        wire, stats, _ = encode(current, pack, index, Stored, base)
        check(stats["pack_bytes"] == PAGE and stats.get("prior_bytes", 0) == extra)
        check(stats["mixed_payload"] == stats["cold_payload"] == 3 * PAGE)
        check(stats["residual_payload"] == 2 * PAGE - extra)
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
