"""Exercise release guards with synthetic data only."""
from contextlib import redirect_stdout
import gzip
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import check_distribution as dist
import check_snapshot_refs as refs


class DistributionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_snapshot_magic_regardless_of_name(self):
        path = self.root / "fixture.bin"
        for encode in (bytes, gzip.compress):
            with self.subTest(encode=encode):
                path.write_bytes(encode(b"VMIASNAP" + bytes(24)))
                with self.assertRaisesRegex(ValueError, "captured snapshot"):
                    dist.check_snapshot(path)
                path.write_bytes(encode(b"other fixture"))
                dist.check_snapshot(path)

    def test_source_export_does_not_use_parent_checkout(self):
        path = self.root / "subdir" / "snapshot.gz"
        path.parent.mkdir()
        path.write_bytes(gzip.compress(b"VMIASNAP" + bytes(24)))
        with patch.object(dist, "ROOT", self.root):
            with self.assertRaisesRegex(ValueError, "captured snapshot"):
                dist.check_source_snapshots()

    def test_truncated_gzip(self):
        path = self.root / "fixture.gz"
        path.write_bytes(b"\x1f\x8b")
        with self.assertRaisesRegex(ValueError, "unreadable gzip"):
            dist.check_snapshot(path)

    def test_git_scan_reads_blob_content_without_printing_it(self):
        entries = [(b"tree", b"VMIASNAP"), (b"blob", b"plain"),
                   (b"blob", b"VMIASNAP-private"), (b"blob", gzip.compress(b"VMIASNAP-private"))]
        stream = io.BytesIO()
        ids = []
        for i, (kind, data) in enumerate(entries):
            oid = f"{i:040x}".encode()
            ids.append(oid)
            stream.write(b"%s %s %d\n%s\n" % (oid, kind, len(data), data))
        stream.seek(0)
        output = io.StringIO()
        with redirect_stdout(output):
            self.assertEqual(refs.scan(stream, ids), (3, 2))
        self.assertNotIn("private", output.getvalue())

    def test_incomplete_scan_fails_closed(self):
        for response in (b"abc missing\n", b"abc blob 12\nshort\n", b"def blob 1\nx\n"):
            with self.assertRaises(ValueError):
                refs.scan(io.BytesIO(response), [b"abc"])
        with patch.object(refs, "git", return_value=b"true\n"):
            with self.assertRaisesRegex(ValueError, "shallow"):
                refs.object_ids(["HEAD"])

    def test_missing_manifest_entry(self):
        manifest = Path("runtime/tools/release_notices.txt")
        entries = (dist.ROOT / manifest).read_text().splitlines()
        entries.remove("LICENSES/virglrenderer.txt")
        (self.root / manifest).parent.mkdir(parents=True)
        (self.root / manifest).write_text("\n".join(entries))
        with patch.object(dist, "ROOT", self.root):
            with self.assertRaisesRegex(ValueError, "missing release notices"):
                dist.check_notices(self.root)

    def test_missing_or_modified_package_notice(self):
        entries = (dist.ROOT / "runtime/tools/release_notices.txt").read_text().splitlines()
        for name in ["LICENSE", "SECURITY.md", *entries]:
            target = self.root / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes((dist.ROOT / name).read_bytes())
        dist.check_notices(self.root)
        path = self.root / "LICENSES/zig.txt"
        path.unlink()
        with self.assertRaisesRegex(ValueError, "zig.txt"):
            dist.check_notices(self.root)
        path.write_text("incomplete")
        with self.assertRaisesRegex(ValueError, "zig.txt"):
            dist.check_notices(self.root)


if __name__ == "__main__":
    unittest.main()
