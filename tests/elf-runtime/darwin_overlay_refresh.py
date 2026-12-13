"""Mutate the host tree between guest lookups and directory scans."""

from pathlib import Path
import select
import subprocess
import sys
import tempfile


def check(vm, fixture, *, mounted=False):
    # VMIA guest mount names are limited to 63 bytes, including the temp prefix.
    with tempfile.TemporaryDirectory(dir="/private/tmp") as tmp:
        work = Path(tmp).resolve()
        parent = work / "parent"
        mount = parent / "mounted"
        mount.mkdir(parents=True)
        leaf = mount / "leaf"
        leaf.write_bytes(b"a")
        command = []
        if vm:
            upper = work / "upper"
            upper.mkdir()
            command = [vm, "run", "--engine", "shadow", "--egress", "deny", "--root", "/:ro",
                       "--upper", str(upper)]
            if mounted:
                command.extend(["-v", f"{mount}:{mount}:ro"])
        with subprocess.Popen([*command, fixture, "--refresh", str(leaf)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
            try:
                for step in range(6):
                    if not select.select([child.stdout], [], [], 30)[0] or child.stdout.read(1) != b"+":
                        raise RuntimeError(f"stat step {step} failed in {vm or 'native'}")
                    if step == 0:
                        leaf.write_bytes(b"longer")
                    elif step == 1:
                        leaf.unlink()
                    elif step == 2:
                        leaf.mkdir()
                    elif step == 3:
                        parent.rename(work / "saved")
                        parent.touch()
                    elif step == 4:
                        parent.unlink()
                        (work / "saved").rename(parent)
                    else:
                        leaf.rmdir()
                        (mount / "target").write_bytes(b"ok")
                        leaf.symlink_to("target")
                    child.stdin.write(b"+")
                    child.stdin.flush()
                if child.wait(timeout=30):
                    raise RuntimeError(f"final lookup failed in {vm or 'native'}")
            finally:
                if child.poll() is None:
                    child.kill()


def check_listings(vm, fixture):
    with tempfile.TemporaryDirectory(dir="/private/tmp") as tmp:
        root = Path(tmp).resolve()
        folder = root / "entries"
        folder.mkdir()
        upper = root / "upper"
        upper.mkdir()
        command = []
        if vm:
            command = [vm, "run", "--engine", "shadow", "--egress", "deny", "--root", "/:ro",
                       "--upper", str(upper)]
            # Keep the same visible set while adding one whiteout and an upper
            # duplicate. The extra lower entry stays hidden across all scans.
            overlay = upper / folder.relative_to("/")
            overlay.mkdir(parents=True)
            (folder / "hidden").touch()
            (overlay / ".wh.hidden").touch()
            (overlay / "n00000").touch()
        for i in range(12):
            (folder / f"n{i:05d}").touch()
        with subprocess.Popen([*command, fixture, "--listing-refresh", str(folder)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
            try:
                previous = 12
                for count in (125, 126, 127, 274, 509, 510, 511, 640, 11):
                    if not select.select([child.stdout], [], [], 30)[0] or child.stdout.read(1) != b"+":
                        raise RuntimeError(f"directory scan failed at {previous} entries in {vm or 'native'}")
                    for i in range(previous, count):
                        (folder / f"n{i:05d}").touch()
                    for i in range(count, previous):
                        (folder / f"n{i:05d}").unlink()
                    previous = count
                    child.stdin.write(b"+")
                    child.stdin.flush()
                if child.wait(timeout=30):
                    raise RuntimeError(f"final directory scan failed in {vm or 'native'}")
            finally:
                if child.poll() is None:
                    child.kill()


if __name__ == "__main__":
    vm, fixture = sys.argv[1:]
    check(None, fixture)
    check(vm, fixture)
    check(vm, fixture, mounted=True)
    check_listings(None, fixture)
    check_listings(vm, fixture)
