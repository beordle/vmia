"""Check a live, disposable boot-darwin guest. No host UI or authentication required by this probe."""

import argparse
from pathlib import Path
import re
import subprocess
import sys
import time


def service_pid(output, label):
    # launchctl print also includes nested resource groups with their own states.
    state = re.search(r"(?m)^\tstate = (.+)$", output)
    pid = re.search(r"(?m)^\tpid = ([1-9]\d*)$", output)
    if not state or state[1] != "running" or not pid:
        raise RuntimeError(f"{label} is not running")
    runs = re.search(r"(?m)^\truns = (\d+)$", output)
    if runs and int(runs[1]) > 1:
        raise RuntimeError(f"{label} has already started {runs[1]} times")
    return int(pid[1])


def spawned_service(log, prefix, process):
    # launchd creates a per-session label. Require an actual spawn, not a request.
    labels = re.findall(r"\((system/" + re.escape(prefix) + r"\.[^ )]+) \[\d+\]\)"
                        r".*Successfully spawned " + re.escape(process) + r"\[", log)
    if not labels:
        raise RuntimeError(f"{process} has not started")
    return labels[-1]


def check_service_exits(log, uid):
    # The caller supplies a fresh upper. A restart can create a new dynamic
    # label with runs=1, so also check the earlier service's exit reason.
    service = (r"system/com\.apple\.(?:opendirectoryd|WindowServer|filesystems\.fskitd|"
               r"diskarbitrationd|storagekitd|metadata\.mds|loginwindow\.[^ ]+|security\.agent\.login\.[^ ]+)"
               rf"|gui/{uid}/com\.apple\.(?:Finder|Dock\.agent)")
    failure = re.search(r"\((" + service + r") \[\d+\]\).*?exited due to (SIG[A-Z0-9]+|exit\([1-9]\d*\))", log)
    if failure:
        raise RuntimeError(f"{failure[1]} exited due to {failure[2]}")


def check_frame(output):
    match = re.search(r"\b(\d+)x(\d+) stride=\d+ nonblack=(\d+)", output)
    if not match or int(match[3]) < max(1, int(match[1]) * int(match[2]) // 1000):
        raise RuntimeError("No usable frame (black or cursor only)")


def check_account(command, name, uid, gid):
    if not re.fullmatch(r"[a-zA-Z0-9_][a-zA-Z0-9_.-]*", name):
        raise RuntimeError("Expected a local account short name")
    if command("exec-darwin", "/usr/bin/id", "-u", name).strip() != str(uid):
        raise RuntimeError(f"Unexpected UID for {name}")
    info = command("exec-darwin", "/usr/bin/dscl", ".", "-read", f"/Users/{name}",
                   "UniqueID", "PrimaryGroupID", "NFSHomeDirectory")
    fields = dict(line.split(": ", 1) for line in info.splitlines() if ": " in line)
    if fields.get("UniqueID") != str(uid) or fields.get("PrimaryGroupID") != str(gid):
        raise RuntimeError(f"Unexpected directory record for {name}")
    home = fields.get("NFSHomeDirectory", "")
    if not home.startswith("/") or home == "/":
        raise RuntimeError(f"Missing home path for {name}")
    # Check the path inside the guest and with the new user's credentials.
    # The host upper alone cannot tell us about mapped ownership.
    user = ("exec-darwin", "--user", f"{uid}:{gid}")
    if command(*user, "/usr/bin/stat", "-f", "%u %HT", home).strip() != f"{uid} Directory":
        raise RuntimeError(f"{home} is not a directory owned by UID {uid}")
    command(*user, "/bin/test", "-w", home)
    command(*user, "/bin/test", "-x", home)
    # DirectoryTools can fail after creating the directory but before
    # installing the user's template. An empty home is not sufficient.
    for child in ("Desktop", "Library"):
        command(*user, "/bin/test", "-d", str(Path(home) / child))
    # An empty search may return success even if mds died serving the request.
    # The surrounding observation also checks its PID and launchd exit history.
    command(*user, "/usr/bin/mdfind", "-onlyin", home, 'kMDItemFSName == "vmia-test-absent"')
    print(f"Verified directory record for {name} ({uid}:{gid}) and guest home {home}", flush=True)


def check(args):
    def command(action, *argv):
        result = subprocess.run([args.vm, action, args.control, *argv], timeout=args.timeout,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        if result.returncode:
            raise RuntimeError(f"{action} {' '.join(map(str, argv))} exited {result.returncode}\n"
                               + result.stdout[-500:])
        return result.stdout

    def inspect(label):
        try:
            return service_pid(command("exec-darwin", "/bin/launchctl", "print", label), label)
        except RuntimeError as error:
            if not label.startswith("gui/"):
                raise
            # A background user domain can exist before the first graphical login.
            # Query the domains separately because launchctl may return 125 for both
            # a missing domain and a failed service lookup.
            for domain in (f"gui/{args.uid}", f"user/{args.uid}"):
                try:
                    command("exec-darwin", "/bin/launchctl", "print", domain)
                except RuntimeError:
                    continue
                if domain.startswith("gui/"):
                    raise RuntimeError(f"{domain} is available but {label} failed inspection\n{error}") from error
                raise RuntimeError(f"Only {domain} is available. Could not inspect gui/{args.uid}\n{error}") from error
            raise

    if not args.control.is_socket():
        raise RuntimeError("Expected a live guest control socket")
    log = args.upper / "private/var/log/com.apple.xpc.launchd/launchd.log"
    history = log.read_text(errors="replace")
    check_service_exits(history, args.uid)
    labels = ["system/com.apple.WindowServer", "system/com.apple.opendirectoryd",
              spawned_service(history, "com.apple.loginwindow", "loginwindow")]
    if args.stage == "login":
        labels.append(spawned_service(history, "com.apple.security.agent.login", "SecurityAgent"))
    else:
        labels.extend([f"gui/{args.uid}/com.apple.Finder", f"gui/{args.uid}/com.apple.Dock.agent"])

    if args.account:
        labels.append("system/com.apple.metadata.mds")
    initial = {label: inspect(label) for label in labels}
    print("Initial services", initial, flush=True)
    if args.account:
        check_account(command, args.account, args.uid, args.gid)
    if args.stage == "desktop":
        command("exec-darwin", "--user", f"{args.uid}:{args.gid}", "/usr/bin/open", "-a",
                "/System/Library/CoreServices/Finder.app", args.folder)
    time.sleep(args.observe)
    check_service_exits(log.read_text(errors="replace"), args.uid)
    for label, pid in initial.items():
        if inspect(label) != pid:
            raise RuntimeError(f"{label} restarted during observation")

    result = subprocess.run([args.vm, "trace-darwin", "screen", args.control, args.frame],
                            timeout=args.timeout, check=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    print(result.stdout.strip())
    check_frame(result.stdout)
    print(f"Stable {args.stage} processes. Inspect {args.frame} to confirm the UI visually.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vm", type=Path)
    parser.add_argument("upper", type=Path, help="fresh guest upper directory for this boot")
    parser.add_argument("control", type=Path)
    parser.add_argument("stage", choices=["login", "desktop"])
    parser.add_argument("frame", type=Path, help="output PNG for manual inspection")
    parser.add_argument("--account", help="check this local account and its guest home before observing the UI")
    parser.add_argument("--uid", type=int, default=501)
    parser.add_argument("--gid", type=int, default=20)
    parser.add_argument("--folder", default="/Users/vmia")
    parser.add_argument("--observe", type=int, default=30)
    parser.add_argument("--timeout", type=int, default=45)
    args = parser.parse_args()
    if args.observe < 1 or args.timeout < 1:
        parser.error("observe and timeout must be positive")
    try:
        check(args)
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
