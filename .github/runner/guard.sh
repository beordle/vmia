#!/bin/bash
# Install outside the checkout. Reject unexpected assignments before checkout or project steps.
set -eu
exec /usr/bin/python3 -I - <<'PY'
import json
import os
import re
import sys

env = os.environ
with open(env["GITHUB_EVENT_PATH"], encoding="utf-8-sig") as source:
    event = json.load(source)
repo = event["repository"]
kind = env["GITHUB_EVENT_NAME"]
ref = env["GITHUB_REF"]
workflow = env["GITHUB_WORKFLOW_REF"]
prefix = "beordle/vmia/.github/workflows/"
if not (repo["id"] == 1494010421
        and env["GITHUB_REPOSITORY"] == "beordle/vmia"
        and env["GITHUB_ACTOR_ID"] == "2276098"
        and env["GITHUB_TRIGGERING_ACTOR"] == "beordle"):
    sys.exit("VMIA runner rejected repository or operator")

# Reusable workflow jobs inherit the calling workflow's GitHub context.
push = kind == "push" and event.get("deleted") is False
allowed = ()
if ref == "refs/heads/main":
    if push:
        allowed = ("release-preflight", "runtime")
    elif kind == "workflow_dispatch":
        allowed = ("release-preflight", "runtime", "release", "wasm-sdk", "perf")
    elif kind == "schedule":
        # The nightly performance matrix (runtime/refactor/55-perf-matrix.md): main's own perf.yml.
        allowed = ("perf",)
elif (kind == "pull_request" and re.fullmatch(r"refs/pull/[0-9]+/merge", ref)
      and event.get("pull_request", {}).get("head", {}).get("repo", {}).get("id") == 1494010421
      and event.get("pull_request", {}).get("base", {}).get("ref") == "main"):
    # A pull request into main from a branch of this repository, which only its maintainer can push.
    allowed = ("runtime",)
elif kind == "merge_group" and re.fullmatch(r"refs/heads/gh-readonly-queue/main/pr-[0-9]+-[0-9a-f]{40}", ref):
    # The merge queue's candidate for main: the maintainer put the pull request in the queue.
    allowed = ("runtime",)
elif push and event.get("created") is True:
    if re.fullmatch(r"refs/tags/v[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?", ref):
        allowed = ("release",)
    elif re.fullmatch(r"refs/tags/npm/v[0-9]+\.[0-9]+\.[0-9]+-alpha\.[0-9]+", ref):
        allowed = ("npm-publish",)
if workflow not in {f"{prefix}{name}.yml@{ref}" for name in allowed}:
    sys.exit("VMIA runner rejected event, ref or workflow")
print("VMIA runner accepted trusted job")
PY
