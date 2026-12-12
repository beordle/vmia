"""Run a real controller and exit after the durable decision, before granting."""
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(sys.argv.pop(1)).resolve()))
import handoff  # noqa: E402

transition = handoff.Authority.transition


def injected(self, attempt, old, new):
    transition(self, attempt, old, new)
    if new == 'committed':
        os._exit(77)


handoff.Authority.transition = injected
handoff.main()
