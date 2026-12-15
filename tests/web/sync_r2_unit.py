#!/usr/bin/env python3
"""What runtime/embed/web/cloudflare/sync_r2.py sends, deletes and keeps (refactor/39-terminals.md,
section 6.3): a content-addressed pack no longer built stays KEEP_DAYS for the shared sessions that
name it, then goes; the script's own .sync/ objects are never deleted. Exits 1 when a check fails.

    python3 tests/web/sync_r2_unit.py
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "runtime/embed/web/cloudflare"))
import sync_r2  # noqa: E402

failures = 0


def check(name, ok, detail=""):
    global failures
    print(f"sync_r2: {name} {'ok' if ok else 'FAILED ' + str(detail)}")
    failures += not ok


old, new = "rootfs-" + "a" * 64 + ".pack", "rootfs-" + "b" * 64 + ".pack"
day = 86400
now = 100 * day
remote = {"index.html": "1", "page.mjs": "2", "gone.mjs": "3", old: "4", ".sync/retired.json": "5", "rootfs.pack": "6"}
local = {"index.html": "1", "page.mjs": "9", new: "7", "rootfs.pack": "8"}
send, delete, kept = sync_r2.plan(remote, local, {}, now)
check("send what changed or is new", send == sorted(["page.mjs", "rootfs.pack", new]), send)
check("delete what is no longer built, keep the old pack", delete == ["gone.mjs"] and kept == {old: now}, (delete, kept))
send, delete, kept = sync_r2.plan(remote, local, {old: now - 7 * day}, now)
check("the old pack kept within the days", delete == ["gone.mjs"] and kept == {old: now - 7 * day}, (delete, kept))
send, delete, kept = sync_r2.plan(remote, local, {old: now - sync_r2.KEEP_DAYS * day}, now)
check("the old pack deleted after them", delete == ["gone.mjs", old] and kept == {}, (delete, kept))
send, delete, kept = sync_r2.plan({**remote, old: "4"}, {**local, old: "4"}, {old: now - 30 * day}, now)
check("a pack built again is no longer retired", old not in delete and kept == {}, (delete, kept))
check("not a pack: rootfs-x.pack is not kept",
      sync_r2.plan({"rootfs-x.pack": "1"}, {}, {}, now)[1] == ["rootfs-x.pack"])
check("the digest follows the files", sync_r2.site_digest(local) != sync_r2.site_digest({**local, "page.mjs": "0"}) and
      sync_r2.site_digest(local) == sync_r2.site_digest(dict(reversed(list(local.items())))))
sys.exit(1 if failures else 0)
