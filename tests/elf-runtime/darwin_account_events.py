"""Watch a single account creation in a disposable boot-darwin guest."""

import argparse
import json
from pathlib import Path
import subprocess
import sys


def check_events(lines):
    # Read only the format, never print log lines, record names or arguments.
    create = change = False
    failure = None
    for line in lines:
        try:
            event = json.loads(line)
        except ValueError:
            continue  # log stream can also print a header and a footer
        if not isinstance(event, dict):
            continue
        image, fmt = event.get("processImagePath"), event.get("formatString")
        if not isinstance(image, str) or Path(image).name != "opendirectoryd" or not isinstance(fmt, str):
            continue
        if "ODNodeCreateRecord request" in fmt:
            create = True
        if not create:
            continue
        if "ODRecordChangePassword request" in fmt:
            change = True
        if not change or failure:
            continue
        if "Failed creating new AKS verifier" in fmt:
            failure = "opendirectoryd could not create the AKS verifier"
        elif "Failed" in fmt and "SEP credential" in fmt:
            failure = "opendirectoryd failed to set the SEP credential"
        elif "Failed creating first unlock record" in fmt:
            failure = "opendirectoryd could not create the first unlock record"
        elif "Change password failed" in fmt:
            failure = "opendirectoryd failed to set the account password"
    if failure:
        raise RuntimeError(failure)
    if not create or not change:
        raise RuntimeError("Incomplete setup observation. Expected record creation followed by password setup")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vm", type=Path)
    parser.add_argument("control", type=Path)
    parser.add_argument("--seconds", type=int, default=360)
    args = parser.parse_args()
    if args.seconds < 1 or not args.control.is_socket():
        parser.error("Expected a positive duration and a live guest control socket")
    predicate = ('process == "opendirectoryd" AND (eventMessage CONTAINS "ODNodeCreateRecord" OR '
                 'eventMessage CONTAINS "ODRecordChangePassword" OR eventMessage CONTAINS "Failed creating" OR '
                 'eventMessage CONTAINS "SEP credential" OR eventMessage CONTAINS "Change password failed")')
    cmd = [args.vm, "exec-darwin", args.control, "/usr/bin/log", "stream", "--style", "ndjson",
           "--level", "info", "--timeout", str(args.seconds), "--predicate", predicate]
    try:
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              text=True, errors="replace") as proc:
            check_events(proc.stdout)
            if proc.wait():
                raise RuntimeError("Guest log stream failed")
    except (OSError, RuntimeError) as exc:
        print(exc, file=sys.stderr)
        return 1
    print("Observed setup requests without a known failure. Login remains unverified.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
