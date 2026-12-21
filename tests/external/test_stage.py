"""The stage and the launch do not depend on the runner's umask (README.md, "Identities").

A runner's service may set UMask=0077 (.github/runner/service.conf). A case that drops to another
user must still reach its directory and read its build, and every launch starts with umask 022,
natively and under the worker. Run by check A: python3 tests/external/test_stage.py.
"""

import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import matrix  # noqa: E402
from matrix import backends  # noqa: E402


class Bridge:
    name = 'stage-test'
    staged = ['suite']


class Cell:
    id = 'x86_64-linux-native'
    backend = 'linux-native'
    identity = 'user'


class UnderUmask0077(unittest.TestCase):
    def setUp(self):
        self.previous = os.umask(0o077)
        self.addCleanup(os.umask, self.previous)
        temporary = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, temporary, True)
        self.base = Path(temporary)
        self.out = self.base / 'out'
        (self.out / 'suite/bin').mkdir(parents=True)
        (self.out / 'suite/bin/case').write_bytes(b'#!/bin/sh\n')
        (self.out / 'suite/bin/case').chmod(0o700)
        (self.out / 'suite/data').write_bytes(b'data')
        (self.base / 'tmp').mkdir()
        os.environ['VMIA_EXTERNAL_TMP'] = str(self.base / 'tmp')
        self.addCleanup(os.environ.pop, 'VMIA_EXTERNAL_TMP')

    def mode(self, path):
        return path.stat().st_mode & 0o7777

    def test_stage_is_open_to_all(self):
        stage = matrix.Stage(Bridge(), self.out, None)
        self.addCleanup(stage.remove)
        build = stage.root / 'build'
        self.assertEqual(self.mode(stage.root), 0o755)
        for directory in (build, build / 'suite', build / 'suite/bin', stage.root / 'cases'):
            self.assertEqual(self.mode(directory), 0o755, directory)
        self.assertEqual(self.mode(build / 'suite/bin/case'), 0o755)
        self.assertEqual(self.mode(build / 'suite/data'), 0o644)
        case = stage.scratch(Cell())
        self.assertEqual(self.mode(case.parent), 0o755)
        self.assertEqual(self.mode(case), 0o755)

    def test_open_mode_is_left_alone(self):
        path = self.base / 'open'
        path.write_bytes(b'')
        path.chmod(0o644)
        with mock.patch.object(Path, 'chmod') as chmod:
            matrix.open_to_all(path)
        chmod.assert_not_called()

    def test_a_file_it_may_not_change_becomes_its_own(self):
        path = self.base / 'shared'
        path.write_bytes(b'bytes')
        path.chmod(0o600)
        link = self.base / 'link'
        os.link(path, link)
        real = Path.chmod
        def chmod(self, mode):
            if os.path.samefile(self, path):
                raise PermissionError(1, 'Operation not permitted', str(self))
            real(self, mode)
        with mock.patch.object(Path, 'chmod', chmod):
            matrix.open_to_all(link)
        self.assertEqual(self.mode(link), 0o644)
        self.assertEqual(link.read_bytes(), b'bytes')
        self.assertEqual(self.mode(path), 0o600)
        self.assertFalse(os.path.samefile(path, link))

    def test_launch_umask_is_022(self):
        launch = backends.Launch(['sh', '-c', 'umask'], {'PATH': os.environ.get('PATH', '/usr/bin:/bin')})
        completed = backends.execute(launch, self.base, 30)
        self.assertEqual(completed['exit_status'], 0, completed['stderr'])
        self.assertEqual(completed['stdout'].strip(), b'0022')


if __name__ == '__main__':
    unittest.main()
