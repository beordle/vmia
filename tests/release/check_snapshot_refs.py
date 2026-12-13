"""Read-only snapshot checks for the Git index or the full history of explicit refs."""
import argparse
import io
import os
import subprocess
import tempfile

from check_distribution import ROOT, check_header


# Inspect the actual objects even when a local replacement ref exists. Never
# contact a promisor remote to fill missing objects in a partial checkout.
ENV = dict(os.environ, GIT_NO_REPLACE_OBJECTS="1", GIT_NO_LAZY_FETCH="1")


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, env=ENV)


def object_ids(refs):
    if refs:
        if git("rev-parse", "--is-shallow-repository").strip() != b"false":
            raise ValueError("full history requires a non-shallow checkout")
        tips = [git("rev-parse", "--verify", "--end-of-options", ref + "^{commit}").strip()
                for ref in refs]
        return git("rev-list", "--objects", "--no-object-names", *tips).splitlines()

    ids = set()
    for entry in git("ls-files", "--stage", "-z").split(b"\0"):
        if not entry:
            continue
        mode, oid, stage = entry.split(b"\t", 1)[0].split()
        if stage != b"0" or mode == b"160000":
            raise ValueError("unmerged index or submodule, review separately")
        ids.add(oid)
    return sorted(ids)


def scan(stream, ids):
    checked = rejected = 0
    for expected in ids:
        header = stream.readline().split()
        if len(header) != 3 or header[0] != expected:
            raise ValueError("missing or unexpected Git object")
        _, kind, size = header
        data = stream.read(int(size))
        if len(data) != int(size) or stream.read(1) != b"\n":
            raise ValueError("incomplete Git object")
        if kind != b"blob":
            continue
        checked += 1
        try:
            check_header(io.BytesIO(data), expected.decode("ascii")[:12])
        except ValueError as exc:
            print(exc)
            rejected += 1
    return checked, rejected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--index", action="store_true", help="check everything staged for the next commit")
    group.add_argument("--history", nargs="+", metavar="REF", help="check all blobs reachable from these refs")
    args = parser.parse_args()
    if not (ROOT / ".git").exists():
        raise ValueError("run the repository copy of this check in a Git checkout")
    ids = object_ids(args.history)
    # Feed only object IDs through the temporary file. Blob data stays in memory.
    with tempfile.TemporaryFile() as requests:
        requests.writelines(oid + b"\n" for oid in ids)
        requests.seek(0)
        with subprocess.Popen(["git", "cat-file", "--batch"], cwd=ROOT, env=ENV,
                              stdin=requests, stdout=subprocess.PIPE) as proc:
            checked, rejected = scan(proc.stdout, ids)
            if proc.wait():
                raise ValueError("git cat-file failed")
    print(f"Checked {checked} distinct blobs, rejected {rejected}")
    return int(bool(rejected))


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Snapshot scan failed: {error}") from None
