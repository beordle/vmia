#!/usr/bin/env python3
"""The release notes of one version, from CHANGELOG.md (Keep a Changelog; refactor/51-release.md, section 5.1).

    python3 runtime/tools/changelog.py VERSION [CHANGELOG]

VERSION is a release tag (v0.1.0-alpha.5, whose section is "## [0.1.0-alpha.5] - DATE"; "[v0.1.0-alpha.5]"
is taken too) or Unreleased (the nightly's notes). Prints the section's body, without its heading and
without the link references at the end of the file; exits 1, saying why, when the file has no such
section or the section is empty, so that release.yml refuses to publish a tag without notes. The
default CHANGELOG is the one at the top of the repository.
"""
import re
import sys
from pathlib import Path

HEADING = re.compile(r"^## \[([^\]]+)\](?:\s+-\s+(\S.*))?\s*$")
LINK = re.compile(r"^\[[^\]]+\]:\s+\S+\s*$")
TAG = re.compile(r"^v?[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?$")


def key(name):
    """What a heading's name and a tag are compared by: Unreleased in any case, a version without its v."""
    return "unreleased" if name.lower() == "unreleased" else name.removeprefix("v")


def section(text, version):
    """The body of VERSION's section, or None when there is none."""
    wanted = key(version)
    body = None
    for line in text.splitlines():
        if line.startswith("# ") or line.startswith("## "):
            # A heading of the file or of a version ends the section ("### Added" and the like do not).
            if body is not None:
                break
            heading = HEADING.match(line)
            if heading and key(heading.group(1)) == wanted:
                body = []
            continue
        if body is not None and not LINK.match(line):
            body.append(line)
    if body is None:
        return None
    return "\n".join(body).strip("\n")


def main(argv):
    if len(argv) not in (2, 3):
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    version = argv[1]
    if version.lower() != "unreleased" and not TAG.match(version):
        print(f"changelog: not a release tag or Unreleased: {version}", file=sys.stderr)
        return 2
    path = Path(argv[2]) if len(argv) == 3 else Path(__file__).resolve().parents[2] / "CHANGELOG.md"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        print(f"changelog: {error}", file=sys.stderr)
        return 1
    body = section(text, version)
    name = "Unreleased" if version.lower() == "unreleased" else version.removeprefix("v")
    if body is None:
        print(f"changelog: {path.name} has no section \"## [{name}]\"; add one before tagging", file=sys.stderr)
        return 1
    if not body.strip():
        print(f"changelog: the section \"## [{name}]\" of {path.name} is empty", file=sys.stderr)
        return 1
    print(body)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
