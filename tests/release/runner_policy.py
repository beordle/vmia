"""Exercise the pre-job hook with synthetic events, without contacting GitHub."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MAIN = "refs/heads/main"
TAG = "refs/tags/v1.2.3-alpha.1"
NPM = "refs/tags/npm/v1.2.3-alpha.1"


class RunnerPolicy(unittest.TestCase):
    def check(self, accept, *, ref=MAIN, kind="push", workflow="release-preflight",
              repo_id=1494010421, private=False, created=False, deleted=False, head_repo=None,
              base="main", **overrides):
        payload = {"repository": {"id": repo_id, "private": private},
                   "created": created, "deleted": deleted}
        if head_repo is not None:
            payload["pull_request"] = {"head": {"repo": {"id": head_repo}}, "base": {"ref": base}}
        with tempfile.TemporaryDirectory() as tmp:
            event = Path(tmp) / "event.json"
            event.write_text(json.dumps(payload), encoding="utf-8-sig")
            env = dict(GITHUB_REPOSITORY="beordle/vmia", GITHUB_REF=ref,
                       GITHUB_EVENT_PATH=str(event), GITHUB_EVENT_NAME=kind,
                       GITHUB_ACTOR_ID="2276098", GITHUB_TRIGGERING_ACTOR="beordle",
                       GITHUB_WORKFLOW_REF=f"beordle/vmia/.github/workflows/{workflow}.yml@{ref}")
            env.update(overrides)
            if os.name == "nt":
                command = ["powershell.exe", "-NoProfile", "-NonInteractive", "-File",
                           str(ROOT / ".github/runner/guard.ps1")]
            else:
                command = ["/bin/bash", str(ROOT / ".github/runner/guard.sh")]
            result = subprocess.run(command, env={**os.environ, **env}, capture_output=True)
            self.assertEqual(result.returncode == 0, accept, (env, result.stderr))

    def test_main(self):
        self.check(True)
        self.check(True, kind="workflow_dispatch", workflow="release")
        self.check(True, workflow="runtime")
        for kind in ("pull_request", "pull_request_target", "workflow_run", "issue_comment"):
            self.check(False, kind=kind)
        self.check(False, ref="refs/heads/topic", kind="workflow_dispatch")
        self.check(False, deleted=True)
        self.check(False, workflow="unreviewed")
        self.check(False, workflow="npm-publish")

    def test_pull_request(self):
        merge = "refs/pull/7/merge"
        self.check(True, ref=merge, kind="pull_request", workflow="runtime", head_repo=1494010421)
        self.check(False, ref=merge, kind="pull_request", workflow="runtime", head_repo=99)  # a fork
        self.check(False, ref=merge, kind="pull_request", workflow="runtime")  # no pull request
        self.check(False, ref=merge, kind="pull_request", workflow="runtime", head_repo=1494010421, base="dev")
        self.check(False, ref=merge, kind="pull_request", workflow="release", head_repo=1494010421)
        self.check(False, ref=merge, kind="pull_request_target", workflow="runtime", head_repo=1494010421)
        self.check(False, ref=merge, kind="pull_request", workflow="runtime", head_repo=1494010421,
                   GITHUB_TRIGGERING_ACTOR="someone")

    def test_perf(self):
        # The performance matrix on main: its schedule and a dispatch (guard.sh only: the Windows
        # runner does not run it, and guard.ps1 does not admit it).
        linux = os.name != "nt"
        self.check(linux, kind="schedule", workflow="perf")
        self.check(linux, kind="workflow_dispatch", workflow="perf")
        self.check(False, kind="push", workflow="perf")
        self.check(False, kind="schedule", workflow="runtime")
        self.check(False, kind="schedule", workflow="release")
        self.check(False, ref="refs/heads/topic", kind="schedule", workflow="perf")
        self.check(False, ref=TAG, kind="push", workflow="perf", created=True)
        self.check(False, kind="pull_request", workflow="perf")
        self.check(False, kind="schedule", workflow="perf", GITHUB_TRIGGERING_ACTOR="someone")

    def test_merge_group(self):
        queue = "refs/heads/gh-readonly-queue/main/pr-12-" + "0123456789abcdef" * 2 + "01234567"
        self.check(True, ref=queue, kind="merge_group", workflow="runtime")
        self.check(False, ref=queue, kind="merge_group", workflow="release")
        self.check(False, ref=queue, kind="merge_group", workflow="release-preflight")
        self.check(False, ref=queue, kind="push", workflow="runtime")
        self.check(False, ref="refs/heads/gh-readonly-queue/topic/pr-1-" + "0" * 40,
                   kind="merge_group", workflow="runtime")
        self.check(False, ref=queue, kind="merge_group", workflow="runtime", GITHUB_TRIGGERING_ACTOR="someone")

    def test_identity(self):
        # The repository is public: whether it is private decides nothing, who and what does.
        self.check(True, private=True)
        self.check(False, repo_id=1)
        self.check(False, GITHUB_REPOSITORY="someone/vmia")
        self.check(False, GITHUB_ACTOR_ID="1")
        self.check(False, GITHUB_TRIGGERING_ACTOR="someone")
        self.check(False, GITHUB_WORKFLOW_REF="")

    def test_tags(self):
        self.check(True, ref=TAG, workflow="release", created=True)
        self.check(os.name != "nt", ref=NPM, workflow="npm-publish", created=True)
        self.check(False, ref=TAG, workflow="release")
        self.check(False, ref=TAG, workflow="release", deleted=True, created=True)
        self.check(False, ref=TAG, workflow="release", created=True, kind="workflow_dispatch")
        self.check(False, ref=TAG, workflow="runtime", created=True)
        self.check(False, ref=NPM, workflow="release", created=True)
        self.check(False, ref="refs/tags/vtest", workflow="release", created=True)


if __name__ == "__main__":
    unittest.main()
