"""Build a pack from real vMIA sources in a private Git checkout on all three legs."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import time


def git(*args):
    return subprocess.check_output(["git", *args], cwd=repo).strip()


src = Path(sys.argv[1]).resolve()
os.umask(0o022)
repo = Path("project")
repo.mkdir()
# Keep the native reference independent of the runner's Git identity and config.
os.environ.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                  GIT_AUTHOR_NAME="Fixture", GIT_COMMITTER_NAME="Fixture",
                  GIT_AUTHOR_EMAIL="fixture@example.invalid", GIT_COMMITTER_EMAIL="fixture@example.invalid",
                  GIT_AUTHOR_DATE="2026-01-01T00:00:00Z", GIT_COMMITTER_DATE="2026-01-01T00:00:00Z")
git("init", "-q", "-b", "main")
tree = repo / "web"
tree.mkdir()
for item in sorted(src.glob("*.mjs")):
    (tree / item.name).write_bytes(item.read_bytes())
artifact = repo / "web.pack"
tick = 0
# A completed child has no worker to migrate. Its wait status must still
# belong to the same parent after both transfers, even if Git reaps its own.
child = os.fork()
if child == 0:
    os._exit(37)
with open("history", "xb+") as history:
    commits = []
    for phase in range(3):
        if phase:
            while not Path(f"stage-{phase}").exists():
                tick += 1
                if tick > 3600:
                    raise TimeoutError("missing stage")
                print("tick", tick, flush=True)
                time.sleep(.05)
            assert git("rev-parse", "HEAD") == commits[-1]
            assert not git("status", "--porcelain")
            assert hashlib.sha256(artifact.read_bytes()).hexdigest() == digest
        (tree / "revision.mjs").write_text(f"export const revision = {phase};\n")
        subprocess.run([sys.executable, "-B", src / "pack_rootfs.py", tree, artifact], check=True)
        digest = hashlib.sha256(artifact.read_bytes()).hexdigest()
        git("add", "web", "web.pack")
        git("commit", "-qm", f"build {phase}")
        commits.append(git("rev-parse", "HEAD"))
        history.write(commits[-1] + b"\n")
        history.flush()
        os.fsync(history.fileno())
        assert git("rev-list", "--reverse", "HEAD").splitlines() == commits
        assert not git("status", "--porcelain")
        status = os.waitid(os.P_PID, child, os.WEXITED | os.WNOWAIT)
        assert status.si_pid == child and status.si_code == os.CLD_EXITED and status.si_status == 37
        if phase == 2:
            assert os.waitpid(child, 0) == (child, 37 << 8)
            try:
                os.waitpid(child, os.WNOHANG)
            except ChildProcessError:
                pass
            else:
                raise AssertionError("reaped the same child twice")
            git("fsck", "--full")
            history.seek(0)
            assert history.read().splitlines() == commits
        print("phase", phase, commits[-1].decode(), digest, flush=True)
