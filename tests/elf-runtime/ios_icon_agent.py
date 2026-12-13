"""Check one launchd_sim log for iconservicesagent startup and abnormal exits."""
import argparse
from pathlib import Path
import re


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
    args = parser.parse_args()
    try:
        with args.log.open(errors="replace") as source:
            check_icon_agent(source)
    except (OSError, RuntimeError) as error:
        parser.exit(1, f"{args.log}: {error}\n")
    print(f"{args.log}: iconservicesagent ran without a recorded abnormal exit")
