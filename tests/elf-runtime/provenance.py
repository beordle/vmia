"""Record the tested checkout alongside ELF runtime results."""

from datetime import datetime, timezone
from pathlib import Path
import subprocess


REPOSITORY = Path(__file__).resolve().parents[2]


def clean_revision():
    try:
        status = subprocess.check_output(['git', 'status', '--porcelain', '--untracked-files=normal'],
                                         cwd=REPOSITORY, stderr=subprocess.DEVNULL)
        if not status:
            return subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=REPOSITORY,
                                           stderr=subprocess.DEVNULL, text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        pass
    return '-'


def finished_run(starting_revision):
    ending_revision = clean_revision()
    return {
        'finished_at': datetime.now(timezone.utc).isoformat(timespec='microseconds'),
        'commit': ending_revision if starting_revision == ending_revision else '-',
    }
