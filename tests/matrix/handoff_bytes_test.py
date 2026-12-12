"""Small raw-page regression for check L. The paired run covers the real LZ4 codec."""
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
    check(handoff.cached_cut(source, sha) == current)
    check(not handoff.cached_cut(source, "0" * 64))
    check(not handoff.cached_cut(work / "evicted", sha))
    for n, base in enumerate((b"", fixture(b"B" * PAGE), prior)):
        buf = io.BytesIO()
        sent = handoff.transmit(source, buf, owner, sha, base)
        check((sent < len(current)) == (base == prior))
        check(len(buf.getvalue().split(b"\n", 1)[1]) == sent)
        buf.seek(0)
        target = work / str(n)
        check(handoff.receive(buf, target, base) == (owner, sha, sent))
        check(target.read_bytes() == current)
    wire = buf.getvalue()
    for n, (offer, base) in enumerate(((wire, b""), (wire, fixture(b"X" * PAGE)),
                                       (wire[:-1], prior), (wire[:-1] + b"x", prior),
                                       (wire.replace(sha.encode(), b"0" * 64), prior))):
        try:
            handoff.receive(io.BytesIO(offer), work / ("bad" + str(n)), base)
        except RuntimeError:
            continue
        raise AssertionError("accepted an incomplete or mismatched return")
    for span in ((1, 0), (0, 100), (len(prior), 100), (1, 101)):
        try:
            handoff.apply_delta(struct.pack("<III", 100, *span), prior, io.BytesIO())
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
    delta = handoff.make_delta(updated, base)
    check(delta and len(delta) < len(updated))
    restored = io.BytesIO()
    handoff.apply_delta(delta, base, restored)
    check(restored.getvalue() == updated)
    print("PASS full and incremental transfers, cache eviction and rejection of changed inputs")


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
