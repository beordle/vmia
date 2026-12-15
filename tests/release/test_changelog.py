"""runtime/tools/changelog.py on synthetic changelogs, and on the repository's own (check A)."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "runtime/tools/changelog.py"

SAMPLE = """# Changelog

Some words.

## [Unreleased]

### Added

- Next thing.

## [0.2.0-alpha.1] - 2027-01-10

### Fixed

- A fix.

## [v0.1.0] - 2026-12-20

- First.

## [0.0.9] - 2026-12-01

[Unreleased]: https://github.com/beordle/vmia/compare/v0.2.0-alpha.1...main
[0.2.0-alpha.1]: https://github.com/beordle/vmia/releases/tag/v0.2.0-alpha.1
"""


class Changelog(unittest.TestCase):
    def run_tool(self, version, text=SAMPLE):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "CHANGELOG.md"
            path.write_text(text, encoding="utf-8")
            return subprocess.run([sys.executable, "-I", str(TOOL), version, str(path)],
                                  capture_output=True, text=True)

    def test_sections(self):
        result = self.run_tool("v0.2.0-alpha.1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "### Fixed\n\n- A fix.\n")
        result = self.run_tool("Unreleased")
        self.assertEqual(result.stdout, "### Added\n\n- Next thing.\n")
        # A heading written with the tag's v, and one asked for without it.
        self.assertEqual(self.run_tool("v0.1.0").stdout, "- First.\n")
        self.assertEqual(self.run_tool("0.2.0-alpha.1").stdout, "### Fixed\n\n- A fix.\n")

    def test_refusals(self):
        missing = self.run_tool("v0.3.0")
        self.assertEqual(missing.returncode, 1)
        self.assertIn('no section "## [0.3.0]"', missing.stderr)
        self.assertEqual(missing.stdout, "")
        # The last section holds only the link references: empty.
        empty = self.run_tool("v0.0.9")
        self.assertEqual(empty.returncode, 1)
        self.assertIn("is empty", empty.stderr)
        # A prefix of a version is not the version.
        self.assertEqual(self.run_tool("v0.2.0").returncode, 1)
        for bad in ("nightly", "v1", "", "v1.2.3;x"):
            self.assertEqual(self.run_tool(bad).returncode, 2, bad)

    def test_repository(self):
        # The repository's own CHANGELOG.md has the section the nightly's notes come from (empty
        # just after a release).
        result = subprocess.run([sys.executable, "-I", str(TOOL), "Unreleased"], capture_output=True, text=True)
        self.assertTrue(result.returncode == 0 or "is empty" in result.stderr, result.stderr)


if __name__ == "__main__":
    unittest.main()
