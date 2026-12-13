"""Check password authentication in a live, disposable boot-darwin guest."""

import argparse
from pathlib import Path
import secrets
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vm", type=Path)
    parser.add_argument("control", type=Path)
    parser.add_argument("account", help="existing local account with a password")
    parser.add_argument("password_file", type=Path, help="file containing its password; never printed")
    parser.add_argument("--timeout", type=int, default=45)
    args = parser.parse_args()
    if args.timeout < 1:
        parser.error("timeout must be positive")
    try:
        if not args.control.is_socket():
            raise RuntimeError("expected a live guest control socket")
        password = args.password_file.read_text().rstrip("\r\n")
        if not password:
            raise RuntimeError("password file is empty")

        def auth(account, secret):
            result = subprocess.run(
                [args.vm, "exec-darwin", args.control, "/usr/bin/dscl", ".", "-authonly", account, secret],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=args.timeout)
            return result.returncode, result.stdout

        correct, _ = auth(args.account, password)
        wrong, wrong_text = auth(args.account, "wrong-" + secrets.token_urlsafe(24))
        missing, missing_text = auth("vmia-absent-" + secrets.token_hex(8), password)
        if correct != 0 or wrong != 10 or missing != 10 or \
                "eDSAuthFailed" not in wrong_text or "eDSAuthFailed" not in missing_text:
            raise RuntimeError(f"unexpected authentication results: correct={correct} wrong={wrong} absent={missing}")
        print(f"Password authentication passed for {args.account}: correct, wrong, and absent account")
        return 0
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        print(exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
