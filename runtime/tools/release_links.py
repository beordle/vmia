"""Rewrite a document's relative links for a release archive.

    python3 release_links.py DOCUMENT STAGE SOURCE_URL > PACKAGED_DOCUMENT

A relative link (one with no scheme, host or leading '#') stays when STAGE holds what it names, and
becomes SOURCE_URL/PATH otherwise, so a link never breaks in the archive
(tests/release/verify_archive.py checks it; refactor/51-release.md).
"""
import re
import sys
from pathlib import Path
from urllib.parse import unquote, urlsplit


def rewrite(text, stage, source):
    def link(match):
        target = match.group(1)
        url = urlsplit(target)
        if url.scheme or url.netloc or not url.path:
            return match.group(0)
        if (stage / unquote(url.path)).exists():
            return match.group(0)
        return f"]({source.rstrip('/')}/{target})"
    return re.sub(r"\]\(([^)\s]+)\)", link, text)


def main():
    document, stage, source = sys.argv[1:]
    sys.stdout.write(rewrite(Path(document).read_text(encoding="utf-8"), Path(stage), source))


if __name__ == "__main__":
    main()
