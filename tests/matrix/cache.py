#!/usr/bin/env python3
"""Content-addressed cache helper for tests/matrix/run.sh.

Stores per-cell (isa, host, feature) PASS records keyed by a SHA-256 of relevant
input files, together with passed_at (ISO-8601), git branch, and git commit.
"""
import datetime
import hashlib
import json
import os
import subprocess
import sys


def git_info(root: str):
    def run(args):
        try:
            return subprocess.check_output(["git", "-C", root] + args, stderr=subprocess.DEVNULL).decode().strip()
        except Exception:
            return "unknown"
    branch = run(["rev-parse", "--abbrev-ref", "HEAD"])
    commit = run(["rev-parse", "--short", "HEAD"])
    dirty = run(["status", "--porcelain"])
    if dirty and commit != "unknown":
        commit += "-dirty"
    return branch, commit


def hash_paths(root: str, rel_paths):
    h = hashlib.sha256()
    files = []
    for rel in rel_paths:
        p = os.path.join(root, rel)
        if os.path.isfile(p):
            files.append((rel, p))
        elif os.path.isdir(p):
            for dirpath, dirnames, filenames in os.walk(p):
                dirnames.sort()
                for fn in sorted(filenames):
                    if fn.endswith((".c", ".h", ".m", ".S", ".sh", ".py", ".mjs", ".js", ".html", ".txt", ".plist")):
                        full = os.path.join(dirpath, fn)
                        files.append((os.path.relpath(full, root), full))
    files.sort()
    for rel, full in files:
        h.update(rel.encode() + b"\0")
        try:
            with open(full, "rb") as f:
                while True:
                    chunk = f.read(65536)
                    if not chunk:
                        break
                    h.update(chunk)
        except OSError:
            pass
    return h.hexdigest()[:16]


def load_cache(path: str):
    if not os.path.isfile(path):
        return {}
    try:
        with open(path, "r") as f:
            return json.load(f)
    except Exception:
        return {}


def save_cache(path: str, data: dict):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(data, f, indent=2, sort_keys=True)
    os.replace(tmp, path)


def main():
    cmd = sys.argv[1]
    if cmd == "meta":
        root = sys.argv[2]
        branch, commit = git_info(root)
        now = datetime.datetime.now().astimezone().strftime("%Y-%m-%d %H:%M:%S %z")
        print(f"{now}\t{branch}\t{commit}")
        return

    cache_path = sys.argv[2]
    root = sys.argv[3]
    key = sys.argv[4]

    if cmd == "check":
        artifact = sys.argv[5]
        paths = sys.argv[6:]
        ih = hash_paths(root, paths)
        cache = load_cache(cache_path)
        entry = cache.get(key)
        artifact_ok = (artifact == "-") or os.path.exists(artifact)
        if entry and entry.get("input_hash") == ih and artifact_ok:
            print(f"HIT\t{ih}\t{entry['detail']}\t{entry['passed_at']}\t{entry['branch']}@{entry['commit']}")
        else:
            prev = f"{entry['passed_at']} ({entry['branch']}@{entry['commit']})" if entry else "-"
            print(f"MISS\t{ih}\t{prev}")
        return

    if cmd == "put":
        ih = sys.argv[5]
        detail = sys.argv[6]
        branch, commit = git_info(root)
        now = datetime.datetime.now().astimezone().strftime("%Y-%m-%d %H:%M:%S %z")
        cache = load_cache(cache_path)
        cache[key] = {
            "input_hash": ih,
            "detail": detail,
            "passed_at": now,
            "branch": branch,
            "commit": commit,
        }
        save_cache(cache_path, cache)
        print(f"{now}\t{branch}@{commit}")
        return


if __name__ == "__main__":
    main()
