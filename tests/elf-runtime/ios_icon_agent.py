"""Check iconservicesagent, its Settings cache and an optional General capture."""
import argparse
import math
from pathlib import Path
import re
import struct
import subprocess
import tempfile
from uuid import UUID


# iOS 26.1 (23B86) ISIcon type digests for the General and Accessibility rows.
ROW_DIGESTS = {"gear": UUID("A9A11A74-CC99-3498-9359-DA418488C560"),
               "accessibility": UUID("C0F52B2B-BB57-38E7-9348-6BF3A264F630")}

# The 23B86 reduced installation. Identified from the cached bitmaps
# and settled General frame, independently of the order of agent writes.
GENERAL_DIGESTS = {
    "About": UUID("45ADFC25-34A8-3D51-B5D8-8EB483975A18"),
    "Health Data": UUID("7D3AC1FF-0CDF-3F98-BA4D-D8EBB047B994"),
    "In-App Web Browsing": UUID("7CA95089-B911-373B-B6B1-79FF0559FBE6"),
    "Photo Library": UUID("EE24B82F-5CDE-3431-8BD4-2DC40A630CE3"),
    "Screen Capture": UUID("492516EB-95EA-3CDA-8668-A5A1469BAB24"),
    "Local Capture": UUID("1DA9C0AF-78A4-3915-8867-77F2955FBEEB"),
    "AutoFill & Passwords": UUID("3C91BB75-BDBD-3278-86D6-2DF63078F2E4"),
    "Dictionary": UUID("62422869-6DFA-3721-8151-B9427076DC47"),
}

# A default 29 pt @3x request can produce identical pixels under a different
# descriptor. Only this descriptor was observed on the 23B86 Settings list.
SETTINGS_DESCRIPTOR = UUID("32AFEB06-1183-3764-B197-7B175B199D11")
GENERAL_HEADER_DESCRIPTOR = UUID("9E1D8C88-D314-329D-BE0F-1D262142B74B")


def cache_entry(index, name, *, header=False):
    points, descriptor = (60, GENERAL_HEADER_DESCRIPTOR) if header else (29, SETTINGS_DESCRIPTOR)
    key = (ROW_DIGESTS | GENERAL_DIGESTS)[name].bytes
    pos = index.find(key)
    candidates = set()
    while pos >= 0:
        # The same key can occur for different descriptors (e.g. 60 pt gear).
        if (pos + 152 <= len(index) and index[pos+28:pos+44] == key
                and struct.unpack_from("<ddI", index, pos + 52) == (points, points, 3)
                and index[pos+72:pos+88] == descriptor.bytes):
            candidates.add(UUID(bytes=index[pos+88:pos+104]))
        pos = index.find(key, pos + 1)
    if len(candidates) != 1:
        raise RuntimeError(f"{name}: expected one {points} pt cache entry, found {len(candidates)}")
    return candidates.pop()


def cached_bitmap(index, directory, name, *, header=False):
    """Read the observed 29 pt row or 60 pt General header at 3x."""
    entry = cache_entry(index, name, header=header)
    points = 60 if header else 29
    path = directory / (str(entry).upper() + ".isdata")
    length = (points * 3) ** 2 * 4
    with path.open("rb") as source:
        data = source.read(48 + length + 1)
    if (len(data) != 48 + length or
            struct.unpack_from("<4Iff", data) != (9, length, 0, 3, points, points)):
        raise RuntimeError(f"{path}: unsupported or truncated icon bitmap")
    return data[48:]


def cached_row(index, directory, name):
    pixels = cached_bitmap(index, directory, name)
    return b"".join(pixels[(87 * y + 12) * 4:(87 * y + 75) * 4] for y in range(12, 75))


def check_row_readback(directory, reference):
    """Verify the writer's complete RGBA images against the two indexed files."""
    index = read_index(directory)
    with reference.open("rb") as source:
        for name in ("gear", "accessibility"):
            pixels = cached_bitmap(index, directory, name)
            if source.read(len(pixels)) != pixels:
                raise RuntimeError(f"{name}: client readback differs from cached bitmap")
        if source.read(1):
            raise RuntimeError("trailing client readback bytes")


def read_index(directory):
    with (directory / "store.index").open("rb") as source:
        # Read a bounded snapshot. A concurrent cache reset can truncate the
        # file and invalidate pages in a mapped index.
        limit = 8 * 1024 * 1024
        index = source.read(limit + 1)
        if not index or len(index) > limit:
            raise RuntimeError("empty or oversized icon index")
    return index


def check_settings_cache(directory):
    """Diagnose stored pixels separately from what a client or viewer shows."""
    index = read_index(directory)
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


def normalized(values):
    mean = sum(values) / len(values)
    centered = [v - mean for v in values]
    length = math.sqrt(sum(v*v for v in centered))
    return [v / length for v in centered] if length else centered


def reference_patches(row):
    # 852 points @3x rendered into a 720-pixel viewer. Compare green so
    # BGRA/RGBA ordering and differences in overall brightness do not matter.
    # Use a 4x4 box per pixel, allowing half a pixel of alignment error.
    def starts(shift):
        return [round(31 + (i - 7.5 + shift) * (852 * 3 / 720) - 1.5) for i in range(16)]

    green = row[1::4]
    for dx in (-0.5, 0, 0.5):
        for dy in (-0.5, 0, 0.5):
            xs, ys = starts(dx), starts(dy)
            yield normalized([sum(sum(green[i:i+4]) for i in range(y*63+x, (y+4)*63+x, 63))
                              for y in ys for x in xs])


def match_rows(rows, samples):
    if rows.keys() != samples.keys() or len(rows) < 2:
        raise RuntimeError("expected the same set of at least two cached and visible rows")
    refs = {name: list(reference_patches(row)) for name, row in rows.items()}
    scores = {}
    failures = []
    for name, patches in samples.items():
        candidates = [normalized(patch) for patch in patches if max(patch) - min(patch) >= 40]
        if not candidates:
            failures.append(f"{name}: no icon detail")
            continue
        ranking = {key: max(sum(x*y for x, y in zip(patch, ref))
                            for patch in candidates for ref in variants)
                   for key, variants in refs.items()}
        best = max(ranking, key=ranking.get)
        score = ranking.pop(name)
        if score < 0.75 or score - max(ranking.values()) < 0.08:
            failures.append(f"{name}: weak or ambiguous match ({score:.3f}, best {best})")
        scores[name] = score
    if failures:
        raise RuntimeError(", ".join(failures))
    return scores


def match_header(bitmap, sample):
    """Compare the inner 40x40 viewer pixels with the 180x180 placard image."""
    if len(bitmap) != 180 * 180 * 4 or len(sample) != 40 * 40:
        raise RuntimeError("invalid General header dimensions")
    if max(sample) - min(sample) < 40:
        raise RuntimeError("General header: no icon detail")
    # The viewer samples 852 points at 3x into 720 rows. Allow a
    # pixel of rounding in each direction around the placard center.
    offsets = [[int(90 + (i - 19.5 + shift / 4) * (3 * 852 / 720)) for i in range(40)]
               for shift in range(-4, 5)]
    green = bitmap[1::4]
    actual = normalized(sample)
    best = 0
    for xs in offsets:
        for ys in offsets:
            ref = normalized([green[y * 180 + x] for y in ys for x in xs])
            best = max(best, sum(a * b for a, b in zip(actual, ref)))
    if best < 0.75:
        raise RuntimeError(f"General header: weak match ({best:.3f})")
    return best


def check_frame(directory, image, page, *, header=False):
    from ios_navigation import GENERAL_PRIVACY, SETTINGS, decode, measure, viewer_patch
    with tempfile.TemporaryDirectory() as tmp:
        data = decode(image, Path(tmp) / "frame.bmp")
    if measure(data, image).page != page:
        raise RuntimeError(f"expected a settled {page} frame")
    index = read_index(directory)
    patch = viewer_patch(data, image)
    if header:
        bitmap = cached_bitmap(index, directory, "gear", header=True)
        return {"header": match_header(bitmap, patch(507, 96, 40, 40)[1::3])}
    # These two positions are common to the full and reduced installations.
    centers = ({"gear": SETTINGS["General"], "accessibility": SETTINGS["Accessibility"]}
               if page == "Settings" else GENERAL_PRIVACY)
    rows = {name: cached_row(index, directory, name) for name in centers}
    samples = {name: [patch(504, y - 8, 16, 16)[1::3] for y in range(center - 2, center + 3)]
               for name, center in centers.items()}
    return match_rows(rows, samples)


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


def check_relaunch(lines, directory):
    """Require evidence that both indexed rows predate the second Preferences launch."""
    index = read_index(directory)
    entries = {name: str(cache_entry(index, name)).upper() for name in ROW_DIGESTS}
    agent = None
    clients = []
    started = set()
    indexed = set()
    for line in lines:
        if "iconservicesagent" in line:
            state = re.search(r"/com\.apple\.iconservices\.iconservicesagent \[(\d+)\]\) <[^>]+>: (.*)", line)
            if state:
                pid, status = state.groups()
                if status.startswith("exited due to") or (agent and pid != agent):
                    raise RuntimeError("icon service changed during relaunch test")
                if status.strip() == "service state: running":
                    agent = pid
            record = re.search(r"\biconservicesagent\[(\d+):\d+\] \[default\] (.*)", line)
            if not record or not clients:
                continue
            if record[1] != agent:
                raise RuntimeError("icon service changed during relaunch test")
            message = record[2].strip()
            if message.startswith("Resetting icon cache"):
                raise RuntimeError("icon cache reset after first Settings launch")
            # The gear also has a 60 pt entry. Match the exact store UUID
            # before accepting the type digest, even with interleaved writes.
            for name, uid in entries.items():
                if message == f"ADDING_NEW_STORE_ENTRY with UUID: {uid}":
                    started.add(name)
                if name in started and message == f"ADDED_INDEX_ITEM: {str(ROW_DIGESTS[name]).upper()}":
                    indexed.add(name)
        elif "Successfully spawned Preferences[" in line:
            spawn = re.search(r"Successfully spawned Preferences\[(\d+)\]", line)
            if not spawn or spawn[1] in clients:  # launchd also mirrors notices to stderr
                continue
            if not agent:
                raise RuntimeError("no running icon service before Settings")
            if clients and indexed != entries.keys():
                raise RuntimeError("both Settings rows must be indexed before relaunch")
            clients.append(spawn[1])
    if len(clients) != 2:
        raise RuntimeError("expected two distinct Preferences processes")
    return agent, *clients


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="launchd.log or combined output from one Simulator run")
    parser.add_argument("--settings-cache", type=Path, help="also check a 23B86 Settings store.index directory")
    parser.add_argument("--settings-frame", type=Path, help="compare General and Accessibility with --settings-cache")
    parser.add_argument("--relaunch-frame", type=Path, help="check Settings after relaunch with the same icon service")
    parser.add_argument("--general-frame", type=Path, help="compare reduced 23B86 General rows with --settings-cache")
    parser.add_argument("--general-header-frame", type=Path, help="compare the General placard with the 60 pt gear")
    args = parser.parse_args()
    frames = (("Settings", args.settings_frame, False), ("Settings", args.relaunch_frame, False),
              ("General", args.general_frame, False), ("General", args.general_header_frame, True))
    if not args.settings_cache and any(image for _, image, _ in frames):
        parser.error("frame checks require --settings-cache")
    try:
        with args.log.open(errors="replace") as source:
            check_icon_agent(source)
            if args.relaunch_frame:
                source.seek(0)
                agent, first, second = check_relaunch(source, args.settings_cache)
                print(f"iconservicesagent[{agent}] indexed Settings rows between Preferences[{first}] and [{second}]")
        if args.settings_cache:
            for name, (opaque, span, colored) in check_settings_cache(args.settings_cache).items():
                print(f"{name}: cached 63x63 center, {opaque} opaque, green span {span}, {colored} colored")
    except (OSError, RuntimeError) as error:
        parser.exit(1, f"{args.log}: {error}\n")
    print(f"{args.log}: iconservicesagent ran without a recorded abnormal exit")
    failures = []
    for page, image, header in frames:
        if image:
            try:
                for name, score in check_frame(args.settings_cache, image, page, header=header).items():
                    print(f"{image.name} {page} {name}: cache correlation {score:.3f}")
            except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
                failures.append(f"{image}: {error}")
    if failures:
        parser.exit(1, "\n".join(failures) + "\n")
