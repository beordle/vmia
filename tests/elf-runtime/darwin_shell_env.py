"""Exercise a login shell's profile, command substitution and exported environment."""

import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time


def check(label, command, env, expected):
    start = time.monotonic()
    with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=env, start_new_session=True) as proc:
        try:
            output, diagnostics = proc.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            raise SystemExit(f"{label} login shell timed out") from None
    entries = output.split(b"\0")
    if (proc.returncode or any(entries.count(item) != 1 for item in expected)
            or b"VMIA DARWIN CRASH" in diagnostics or b"translated ARM64 stopped" in diagnostics):
        raise SystemExit(f"{label} login shell failed, exit {proc.returncode}")
    print(f"{label} login shell returned the profile value in {time.monotonic() - start:.2f}s")


def main(vm):
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder).resolve()
        profile = root / "profile"
        profile.mkdir()
        # Check a one-reply listing and one larger than a rootfs reply. Compare
        # every name so a partial listing followed by a retry cannot pass.
        expected = [b"VMIA_LOGIN_RESULT=from profile", b"VMIA_LOGIN_DATA=first:second"]
        # Reopen a deep lower file from a merged directory. An accidental
        # reuse of the first open's file position would read the wrong line.
        data = profile / "config" / "login" / "values"
        data.parent.mkdir(parents=True)
        data.write_text("first\nsecond\n")
        # The intermediate link is below a lower-only directory. Following
        # it on the host would miss the replacement in the writable layer.
        lower = profile / "lower" / "deep"
        lower.mkdir(parents=True)
        (lower / "alias").symlink_to("../../config/login", target_is_directory=True)
        (profile / "entry").symlink_to(lower / "alias", target_is_directory=True)
        (profile / "loop").symlink_to("loop")
        (data.parent / "label").write_text("native\n")
        expected.append(b"VMIA_MULTILINE=first\nsecond")
        script = [
            "export VMIA_MULTILINE=$'first\\nsecond'",
            'export VMIA_LOGIN_RESULT="$(/bin/echo from profile)"',
            '[[ -L "$ZDOTDIR/entry" && -d "$ZDOTDIR/entry/" && -f "$ZDOTDIR/entry/label" ]] || exit 1',
            '[[ ! -e "$ZDOTDIR/entry/label/" && ! -e "$ZDOTDIR/loop" ]] || exit 1',
            'read -r label < "$ZDOTDIR/entry/label" || exit 1',
            'export VMIA_LABEL="$label"',
            'values="$ZDOTDIR/config/login/values"',
            'exec 7< "$values" || exit 1',
            'read -r first <&7 && read -r again < "$values" && read -r second <&7 || exit 1',
            'exec 7<&-',
            '[[ "$first" == "$again" ]] || exit 1',
            'export VMIA_LOGIN_DATA="$again:$second"',
        ]
        for key, count in (("SMALL", 3), ("LARGE", 200)):
            (profile / key).mkdir()
            names = [f"entry-{n:03d}" for n in range(count)]
            for name in names:
                (profile / key / name).touch()
            script.append(f'entries=("$ZDOTDIR"/{key}/*(:t))')
            script.append('export VMIA_' + key + '="${(j:,:)entries}"')
            expected.append(f"VMIA_{key}={','.join(names)}".encode())
        (profile / ".zprofile").write_text("\n".join(script) + "\n")
        # A command followed by an alternative must run as a child. A final
        # standalone env can replace zsh and never exercise the parent's wait.
        shell = ["/bin/zsh", "-l", "-i", "-c", "/usr/bin/env -0 || exit $?"]
        check("macOS", shell, {"PATH": "/usr/bin:/bin", "HOME": str(profile), "ZDOTDIR": str(profile)},
              [*expected, b"VMIA_LABEL=native"])
        upper = root / "upper"
        merged = upper / data.parent.relative_to("/")
        merged.mkdir(parents=True)
        (merged / "label").write_text("overlay\n")
        check("Shadow", [vm, "run", "--engine", "shadow", "--root", "/:ro", "--upper", str(upper),
                         "--egress", "deny", "--debug", "darwin-diag-stderr",
                         "-e", f"HOME={profile}", "-e", f"ZDOTDIR={profile}", *shell],
              {**os.environ, "VMIA_HOME": str(root / "state")}, [*expected, b"VMIA_LABEL=overlay"])


if __name__ == "__main__":
    main(sys.argv[1])
