"""Check VP driver startup, service publication or a batch of guest client inspections."""

import argparse
import re
import sys

# A kext can register several classes. A similarly named user client is
# insufficient evidence for registration of the service class itself.
PROVIDERS = {
    "AppleVirtualPlatformARMPE": ("AppleVirtualPlatform", "IOPlatformExpertDevice"),
    "AppleCredentialManager": ("AppleVPCredentialManager", "IOResources"),
    "AppleKeyStore": ("AppleVPKeyStore", "IOResources"),
}


def boot(lines):
    """Report positive evidence from a single boot. A quiet log is inconclusive."""
    loaded, started, registered = set(), set(), set()
    drivers = {driver for driver, _ in PROVIDERS.values()}
    for line in lines:
        match = re.search(r"\bKext com\.apple\.driver\.(\w+) (.+)", line)
        if not match:
            continue
        driver, event = match.groups()
        if driver not in drivers:
            continue
        if event.startswith(("loaded.", "is already loaded.")):
            loaded.add(driver)
        elif event.startswith("is now started."):
            started.add(driver)
        elif event.startswith("registered class "):
            registered.add((driver, event[len("registered class "):].strip().rstrip(".")))

    report = []
    complete = True
    for service, (driver, _) in PROVIDERS.items():
        state = "started" if driver in started else "loaded" if driver in loaded else "unobserved"
        if driver == "AppleVirtualPlatform":
            report.append(f"{driver} {state}")
            complete &= state != "unobserved"
        else:
            seen = (driver, service) in registered
            report.append(f"{driver} {state}  {service} registration={'seen' if seen else 'unobserved'}")
            complete &= driver in started and seen
    return (0 if complete else 2), report


def services(lines):
    """Check the VP profile, independently of the generic account probe's exit status."""
    expected = {
        "IOPlatformExpertDevice": {"AppleVirtualPlatformARM": "1"},
        "IOResources": {"IOKit": "1"},
    }
    for service, (driver, parent) in PROVIDERS.items():
        expected[service] = {"present": "1", "driver": "com.apple.driver." + driver,
                             "parent_" + parent: "1", "provider_match": "1"}

    captured = {}
    for line in lines:
        fields = line.split()
        if not fields or fields[0] not in expected:
            continue
        name = fields[0]
        if name in captured:
            return 2, [f"Repeated {name} row. Supply a single registry capture."]
        values = {}
        for item in fields[1:]:
            key, sep, value = item.partition("=")
            if not sep or not value or key in values:
                return 2, [f"Malformed {name} row"]
            values[key] = value
        captured[name] = values

    report = []
    status = 0
    for name, required in expected.items():
        row = captured.get(name, {})
        if not required.keys() <= row.keys() or any(
                row[key] not in ("0", "1") for key in required if key != "driver"):
            detail, code = "incomplete observation", 2
        elif row.get("present") == "0":
            detail, code = "absent", 1
        elif row.get("driver") == "-":
            detail, code = "driver unknown", 2
        else:
            differences = [key for key, value in required.items() if row[key] != value]
            detail = "mismatch " + ", ".join(differences) if differences else "matched"
            code = int(bool(differences))
        report.append(f"{name} {detail}")
        status = max(status, code)
    return status, report


# Process names and classes are an allowlist. Never echo arbitrary guest fields.
CLIENTS = {
    "applekeystored": "AppleKeyStore",
    "keybagd": "AppleKeyStore",
    "AppleCredentialManagerDaemon": "AppleCredentialManager",
}


def clients(lines):
    """Read one batch of VMIA inspect reports. No miss is not proof of a match."""
    current = None
    observed, misses = set(), set()
    for line in lines:
        if line.startswith("==="):
            current = None
            match = re.fullmatch(r"=== VMIA DARWIN INSPECT host_pid=\d+ guest_pid=\d+ comm=(\w+) cache=(?:0x)?[0-9a-fA-F]+ ===",
                                 line.strip())
            if match and match[1] in CLIENTS:
                current = match[1]
                if current in observed:
                    return 2, ["Repeated client report. Supply one inspection per process."]
                observed.add(current)
        elif current:
            row = re.fullmatch(r"IOKIT_NO_MATCH class=(\w+) count=[1-9]\d*", line.strip())
            if row and row[1] == CLIENTS[current]:
                misses.add(current)
    report = []
    for client, service in CLIENTS.items():
        state = "lookup missed" if client in misses else "no miss recorded" if client in observed else "not sampled"
        report.append(f"{client} -> {service}  {state}")
    return (1 if misses else 2), report


def main():
    parser = argparse.ArgumentParser(description=__doc__, epilog=(
        "Exit 0 means this stage matches the VP profile, 1 means a different or missing provider, "
        "2 means insufficient evidence. Check credential setup and login separately."))
    parser.add_argument("stage", choices=["boot", "services", "clients"])
    parser.add_argument("capture", nargs="?", default="-", help="text from one run, default stdin")
    args = parser.parse_args()
    check = {"boot": boot, "services": services, "clients": clients}[args.stage]
    try:
        if args.capture == "-":
            status, report = check(sys.stdin)
        else:
            with open(args.capture, encoding="utf-8", errors="replace") as source:
                status, report = check(source)
    except OSError as error:
        print(error, file=sys.stderr)
        return 2
    print(*report, sep="\n")
    print("This stage does not verify credential setup or graphical login.")
    return status


if __name__ == "__main__":
    sys.exit(main())
