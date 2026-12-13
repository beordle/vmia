#!/usr/bin/env python3
"""Runs the guest smoke test (tests/linux/smoke.c) with the Windows x64 worker on Windows itself,
and compares the checks that fail with the list of known failures.

    python tests/windows/native_smoke.py --worker STAGE/vmia-engine-test.exe --stage STAGE --out OUT

STAGE is what tests/windows/native_stage.sh writes on a Linux host (the worker cross-built with
zig and the guest programs); this script needs only Python's standard library, so that a Windows
machine needs no compiler. It is runtime/tools/wine_smoke.sh's first part without wine: the run
fails when a check fails that tests/windows/smoke_expected_failures_native.txt does not list, or
when the guest does not finish, and it names the listed checks that pass now so that they can be
taken off the list.

The worker is the engine-test build (tools/build_windows.sh --engine-test): it runs the guest
without an AppContainer, which a service's session (Session 0, where a CI runner runs) cannot
create, and answers the test-only ioctls the smoke test's broker checks need (SMOKE_TEST_HOOKS).
Only programs this repository builds run so, never an image or a program from elsewhere.

Unlike under wine, the guest's standard streams are not a terminal: a service has no console to
give it. The checks that need one are on the list until the run gives it one (ConPTY).
"""
import argparse
import os
import re
import subprocess
import sys

CHECK = re.compile(r"^[a-z0-9-]+")


def read_list(path):
    names = set()
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if line:
                names.add(line)
    return names


def name_of(text, known):
    # A check prints "ok NAME" or "FAIL NAME: DETAIL" (tests/linux/smoke.c, report). Other output
    # can land inside such a line after the name (a child process's, which the worker does not
    # keep in one piece yet): where the name is not followed by the colon or the line's end, the
    # longest listed check that the run of name characters starts with.
    match = CHECK.match(text)
    run = match.group(0) if match else ""
    rest = text[len(run):]
    if rest == "" or rest.startswith(":"):
        return run
    best = ""
    for name in known:
        if run.startswith(name) and len(name) > len(best):
            best = name
    return best or run


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--worker", required=True, help="vmia-engine-test.exe")
    parser.add_argument("--stage", required=True, help="the directory native_stage.sh wrote")
    parser.add_argument("--out", required=True, help="a directory for the run's output")
    parser.add_argument("--expected", default=os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                           "smoke_expected_failures_native.txt"))
    parser.add_argument("--timeout", type=int, default=600, help="seconds the guest may run")
    args = parser.parse_args()

    stage = os.path.abspath(args.stage)
    out = os.path.abspath(args.out)
    shared = os.path.join(out, "shared")
    os.makedirs(shared, exist_ok=True)
    expected = read_list(args.expected)

    # The guest's environment holds only what the run passes on: -e NAME passes the caller's
    # variable, and the smoke test checks that SMOKE_ENV arrives. The checks of files that several
    # processes open (file locks) use a host directory mounted at /shared (SMOKE_SHARED_DIR). The
    # programs are files of STAGE, which the run has at /t; the root is empty (the image scratch).
    def smoke(options, stderr):
        command = [os.path.abspath(args.worker), "run"] + options + [
            "-e", "SMOKE_ENV", "-e", "SMOKE_TEST_HOOKS=1", "-e", "SMOKE_SHARED_DIR=/shared",
            "-v", shared + ":/shared", "-v", stage + ":/t", "scratch", "/t/smoke_pie"]
        environment = dict(os.environ, SMOKE_ENV="yes")
        try:
            run = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=stderr,
                                 env=environment, cwd=out, timeout=args.timeout)
            return run.stdout, run.stderr, run.returncode
        except subprocess.TimeoutExpired as expired:
            return expired.stdout or b"", expired.stderr or b"", "timeout after %d s" % args.timeout

    output, _, status = smoke([], subprocess.STDOUT)
    text = output.decode("utf-8", "replace").replace("\r", "")
    with open(os.path.join(out, "smoke.out"), "w", encoding="utf-8") as f:
        f.write(text)

    lines = text.split("\n")
    failed, passed = set(), set()
    for line in lines:
        if line.startswith("ok "):
            passed.add(name_of(line[3:], expected))
        elif line.startswith("FAIL "):
            failed.add(name_of(line[5:], expected))

    problems = 0
    if "PASSED" not in lines and "FAILED" not in lines:
        print("native smoke: the guest did not finish (status %s); last output:" % status)
        for line in lines[-20:]:
            print("    " + line)
        problems = 1
    for name in sorted(failed - expected):
        print("native smoke: %s fails and is not a known failure:" % name)
        for line in lines:
            if line.startswith("FAIL %s:" % name):
                print("    " + line)
        problems = 1
    for name in sorted(passed & expected):
        print("native smoke: %s passes now; remove it from %s" % (name, os.path.basename(args.expected)))
    for name in sorted(expected - failed - passed):
        print("native smoke: %s is a known failure but did not run" % name)
    # An unexpected failure on a machine nobody can log in to: the same run again with the guest's
    # system calls traced (--trace), its trace beside smoke.out for the job's artifact.
    if problems:
        output, trace, _ = smoke(["--trace=net,fs,sig"], subprocess.PIPE)
        with open(os.path.join(out, "smoke-trace.out"), "w", encoding="utf-8") as f:
            f.write(output.decode("utf-8", "replace").replace("\r", ""))
        with open(os.path.join(out, "smoke-trace.err"), "w", encoding="utf-8") as f:
            f.write(trace.decode("utf-8", "replace").replace("\r", ""))
        print("native smoke: ran again with --trace: smoke-trace.out, smoke-trace.err")
    print("native smoke: %d checks passed, %d failed (%d known)" %
          (len(passed), len(failed), len(failed & expected)))
    return problems


if __name__ == "__main__":
    sys.exit(main())
