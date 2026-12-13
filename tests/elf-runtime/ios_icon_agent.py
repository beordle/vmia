"""Check one launchd_sim log for iconservicesagent startup and abnormal exits."""
import argparse
from pathlib import Path
import re
import struct
from uuid import UUID


# iOS 26.1 (23B86) ISIcon type digests for the General and Accessibility rows.
ROW_DIGESTS = {"gear": UUID("A9A11A74-CC99-3498-9359-DA418488C560"),
               "accessibility": UUID("C0F52B2B-BB57-38E7-9348-6BF3A264F630")}


# A default 29 pt @3x request can produce identical pixels under a different
# descriptor. Only this descriptor was observed on the 23B86 Settings list.
SETTINGS_DESCRIPTOR = UUID("32AFEB06-1183-3764-B197-7B175B199D11")


def cached_row(index, directory, name):
    """Read only the observed 29 pt @3x, single 8-bit bitmap layout."""
    key = ROW_DIGESTS[name].bytes
    pos = index.find(key)
    candidates = set()
    while pos >= 0:
        # The same key can occur for different descriptors (e.g. 60 pt gear).
        if (pos + 152 <= len(index) and index[pos+28:pos+44] == key
                and struct.unpack_from("<ddI", index, pos + 52) == (29, 29, 3)
                and index[pos+72:pos+88] == SETTINGS_DESCRIPTOR.bytes):
            candidates.add(UUID(bytes=index[pos+88:pos+104]))
        pos = index.find(key, pos + 1)
    if len(candidates) != 1:
        raise RuntimeError(f"{name}: expected one 29 pt cache entry, found {len(candidates)}")
    path = directory / (str(candidates.pop()).upper() + ".isdata")
    length = 87 * 87 * 4
    with path.open("rb") as source:
        data = source.read(48 + length + 1)
    if (len(data) != 48 + length or
            struct.unpack_from("<4Iff", data) != (9, length, 0, 3, 29, 29)):
        raise RuntimeError(f"{path}: unsupported or truncated icon bitmap")
    return b"".join(data[48 + (87 * y + 12) * 4:48 + (87 * y + 75) * 4] for y in range(12, 75))


def check_settings_cache(directory):
    """Diagnose stored pixels separately from what a client or viewer shows."""
    with (directory / "store.index").open("rb") as source:
        # Read a bounded snapshot. A concurrent cache reset can truncate the
        # file and invalidate pages in a mapped index.
        limit = 8 * 1024 * 1024
        index = source.read(limit + 1)
        if not index or len(index) > limit:
            raise RuntimeError("empty or oversized icon index")
    rows = {name: cached_row(index, directory, name) for name in ROW_DIGESTS}
    if rows["gear"] == rows["accessibility"]:
        raise RuntimeError("identical cached icons")
    results = {}
    for name, pixels in rows.items():
        opaque = [i for i in range(0, len(pixels), 4) if pixels[i + 3] >= 230]
        green = [pixels[i + 1] for i in opaque]
        span = max(green) - min(green) if green else 0
        colored = sum(abs(pixels[i] - pixels[i + 2]) > 40 for i in opaque)
        if len(opaque) < 2000 or span < 40 or (name == "accessibility" and colored <= 256):
            raise RuntimeError(f"{name}: insufficient detail in cached icon")
        results[name] = (len(opaque), span, colored)
    return results


def check_registration(lines):
    """Require a clean database build in a fresh Simulator data directory."""
    builder = None
    system_saved = session_saved = False
    complete = False
    incomplete = None
    for line in lines:
        if "lsd[" not in line:
            continue
        match = re.search(r"\blsd\[(\d+):\d+\] ", line)
        if not match:
            continue
        if "#LSDatabaseBuilder Seeding database with UID:" in line:
            builder = match[1]
            system_saved = session_saved = False
            complete = False
            incomplete = None
        elif "PartialResultsReturned = YES" in line or "Database seeding is incomplete" in line:
            # A completion notification can follow a partial MobileInstallation
            # result. Only a new build can clear that failure.
            incomplete = incomplete or line.strip()
        elif ("could not write out system content database!" in line or
              "Failed to save database to " in line or "_LSSessionSave: error saving database" in line):
            # lsd can publish an in-memory database even if CSStore could not
            # replace the previous file. A subsequent launch sees the old seed.
            incomplete = incomplete or line.strip()
        elif builder == match[1]:
            if "Saved system content database to " in line:
                system_saved = True
            elif "_LSSessionSave: saved database for session" in line:
                session_saved = True
            elif "posting LSNotificationDatabaseSeedingComplete" in line:
                complete = system_saved and session_saved
    if incomplete:
        raise RuntimeError(f"Launch Services registration incomplete: {incomplete}")
    if not complete:
        raise RuntimeError("Launch Services has no completed database build")


def check_icon_agent(lines, *, require_lsd=False):
    # A client can receive a placeholder of the requested size and exit normally
    # even after launchd has restarted the service. Check the entire request.
    lsd_running = False
    running = False
    missing = set()
    for line in lines:
        if require_lsd and "/com.apple.lsd " in line:
            if "Service could not initialize:" in line or ("exited due to" in line and "exit(0)" not in line):
                raise RuntimeError(f"Launch Services failure: {line.strip()}")
            if "service state: running" in line:
                lsd_running = True
        if "iconservicesage" not in line:
            continue
        # launchd_sim can truncate the requestor to 15 characters. Keep only
        # lookups made by this service, excluding the client's later fallback.
        lookup = re.search(r"failed lookup: name = ([^,]+), .*requestor = iconservicesage(?:nt)?\[(\d+)\]", line)
        if lookup:
            missing.add((lookup[2], lookup[1]))
        event = re.search(r"/com\.apple\.iconservices\.iconservicesagent \[(\d+)\]\) <[^>]+>: (.*)", line)
        if not event:
            continue
        pid, status = event.groups()
        if status.startswith("Service could not initialize:"):
            raise RuntimeError(f"iconservicesagent[{pid}] {status}")
        if status.startswith("exited due to ") and not status.startswith("exited due to exit(0)"):
            names = sorted(name for requester, name in missing if requester == pid)
            detail = f" (prior failed lookups include {', '.join(names)})" if names else ""
            raise RuntimeError(f"iconservicesagent[{pid}] {status}{detail}")
        if status == "service state: running":
            running = True
    if require_lsd and not lsd_running:
        raise RuntimeError("lsd has no recorded running event")
    if not running:
        raise RuntimeError("iconservicesagent has no recorded running event")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="launchd.log or combined output from one Simulator run")
    parser.add_argument("--settings-cache", type=Path, help="also check a 23B86 Settings store.index directory")
    args = parser.parse_args()
    try:
        with args.log.open(errors="replace") as source:
            check_icon_agent(source)
        if args.settings_cache:
            for name, (opaque, span, colored) in check_settings_cache(args.settings_cache).items():
                print(f"{name}: cached 63x63 center, {opaque} opaque, green span {span}, {colored} colored")
    except (OSError, RuntimeError) as error:
        parser.exit(1, f"{args.log}: {error}\n")
    print(f"{args.log}: iconservicesagent ran without a recorded abnormal exit")
