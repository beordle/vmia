"""Small raw-page regression for check L. The paired run covers the real LZ4 codec."""
from pathlib import Path
import struct
import sys

from handoff_bytes import PAGE, check, encode, pack_index, reconstruct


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
