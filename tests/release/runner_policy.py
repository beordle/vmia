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
              repo_id=1494010421, private=False, created=False, deleted=False, payload=None, head_repo=None,
              base="main", **overrides):
        if payload is None:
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
        # The site's redeploy of a release tag is dispatched on main (site.yml; Linux only).
        self.check(os.name != "nt", kind="workflow_dispatch", workflow="site")
        self.check(False, workflow="site")

    def test_schedule(self):
        # The nightly prerelease: release.yml's schedule on main, and perf.yml (test_perf); nothing else on a schedule.
        self.check(True, kind="schedule", workflow="release", payload={"schedule": "17 3 * * *"},
                   GITHUB_REPOSITORY_ID="1494010421")
        self.check(True, kind="schedule", workflow="release")
        for workflow in ("runtime", "release-preflight", "site", "wasm-sdk", "npm-publish"):
            self.check(False, kind="schedule", workflow=workflow)
        self.check(False, ref="refs/heads/topic", kind="schedule", workflow="release")
        self.check(False, ref=TAG, kind="schedule", workflow="release", created=True)
        # A payload without a repository is taken only on a schedule, with the runner's repository.
        self.check(False, kind="schedule", workflow="release", payload={"schedule": "17 3 * * *"},
                   GITHUB_REPOSITORY_ID="1")
        self.check(False, kind="schedule", workflow="release", repo_id=1, GITHUB_REPOSITORY_ID="1494010421")
        self.check(False, payload={"created": False, "deleted": False}, GITHUB_REPOSITORY_ID="1494010421")
        self.check(False, kind="schedule", workflow="release", GITHUB_TRIGGERING_ACTOR="someone")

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
        self.check(False, kind="schedule", workflow="site")  # release.yml has its own: test_schedule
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
        # site.yml on a tag runs only as release.yml's own job (a called workflow is the caller's).
        self.check(False, ref=TAG, workflow="site", created=True)
        self.check(False, ref=NPM, workflow="release", created=True)
        self.check(False, ref="refs/tags/vtest", workflow="release", created=True)


@unittest.skipIf(os.name == "nt", "the Linux runners' clean-up")
class RunnerClean(unittest.TestCase):
    def test_cache(self):
        # Under the limit nothing goes; over it what zig made goes, and nothing else that is there;
        # what was measured just now is not measured again.
        script = Path(__file__).with_name("runner_clean.sh")
        with tempfile.TemporaryDirectory() as root:
            def clean(limit):
                subprocess.run(["sh", script, "cache", str(limit)], check=True, stdout=subprocess.DEVNULL,
                               env={**os.environ, "ZIG_GLOBAL_CACHE_DIR": root})
            made, other, measured = Path(root, "o", "object"), Path(root, "mine"), Path(root, "vmia-measured")
            made.parent.mkdir()
            made.write_bytes(b"x" * 100000)
            other.touch()
            clean(1 << 20)
            self.assertTrue(made.exists())
            clean(1)
            self.assertTrue(made.exists())
            measured.unlink()
            clean(1)
            self.assertFalse(made.parent.exists())
            self.assertTrue(other.exists())


if __name__ == "__main__":
    unittest.main()
