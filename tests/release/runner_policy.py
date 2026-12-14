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
              repo_id=1494010421, private=False, created=False, deleted=False, **overrides):
        payload = {"repository": {"id": repo_id, "private": private},
                   "created": created, "deleted": deleted}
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
