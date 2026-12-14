#!/usr/bin/env python3
"""Unit tests of results.py on the synthetic reports in fixtures/ (check A runs them)."""

import contextlib
import io
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import results  # noqa: E402

A, B, C = 'a' * 40, 'b' * 40, 'c' * 40
FIXTURES = HERE / 'fixtures'


def quiet(*_):
    pass


class Collect(unittest.TestCase):
    def test_records(self):
        cells = results.collect(FIXTURES / 'before', A, warn=quiet)
        self.assertEqual(sorted(cells), ['linux-worker-x86_64', 'wasm-node-x86_64', 'windows-x64'])
        linux = cells['linux-worker-x86_64']
        self.assertEqual((linux.commit, linux.date), (A, '2026-12-01T10:00:00Z'))
        # The alias names the capability; the time is kept; a pass has no reason.
        self.assertEqual(linux.records['loader.static-pie'], results.Record('pass', '', 0.4))
        self.assertEqual(linux.records['clock.sleep'].verdict, 'skip')
        self.assertEqual(cells['wasm-node-x86_64'].records['devices.serial-pty'],
                         results.Record('n/a', 'the Node embedder has no host serial ports'))

    def test_other_commits_left_out(self):
        notes = []
        cells = results.collect(FIXTURES / 'after', B, warn=notes.append)
        self.assertNotIn('windows-x64', cells)
        self.assertTrue(any('stale-windows-x64.json' in note for note in notes))

    def test_worst_verdict_stands(self):
        records = {}
        for verdict in ('pass', 'fail', 'skip'):
            results.merge(records, 'x', results.Record(verdict))
        self.assertEqual(records['x'].verdict, 'fail')

    def test_reason_is_one_line_without_checkout_paths(self):
        reason = results.one_line("stderr=b'Assertion failed: x (/opt/r/_work/vmia/vmia/tests/elf-runtime/f.c: 4)\\n'\n  next")
        self.assertEqual(reason, "stderr=b'Assertion failed: x (tests/elf-runtime/f.c: 4) ' next")
        self.assertEqual(len(results.one_line('x' * 1000)), results.REASON_LIMIT)

    def test_round_trip(self):
        cells = results.collect(FIXTURES / 'before', A, warn=quiet)
        text = results.format_records(cells)
        self.assertEqual(results.format_records(results.parse(text)), text)
        self.assertIn('linux-worker-x86_64\tfd.pipe-wake\tfail\texit=1, stderr=b"lost wakeup"\t-', text)
        with self.assertRaises(ValueError):
            results.parse('# cell x y z\nx\tcap\tmaybe\t\t-\n')


class Compare(unittest.TestCase):
    def setUp(self):
        self.old = results.collect(FIXTURES / 'before', A, warn=quiet)
        self.new = results.collect(FIXTURES / 'after', B, warn=quiet)
        self.comparison = results.compare(self.old, self.new)

    def test_classes(self):
        c = self.comparison
        self.assertEqual([(r[0], r[1]) for r in c.regressions], [('linux-worker-x86_64', 'net.tcp-http')])
        self.assertEqual([r[1] for r in c.improvements], ['fd.pipe-wake'])
        self.assertEqual([(r[1], r[2].verdict, r[3].verdict) for r in c.changes], [('clock.sleep', 'skip', 'pass')])
        self.assertEqual([(r[1], r[2].verdict) for r in c.new], [('thread.pthread-tls-join', 'fail')])
        self.assertEqual([r[1] for r in c.dropped], ['process.fork-exec'])
        # Windows reported before and not now: missing, which is no regression.
        self.assertEqual([r[0] for r in c.missing], ['windows-x64'])

    def test_oracle_failure_is_not_a_regression(self):
        old = {'linux-native-x86_64': results.CellRun(A, 'd', {'proc.thread-times': results.Record('pass')})}
        new = {'linux-native-x86_64': results.CellRun(B, 'd', {'proc.thread-times': results.Record('fail', 'exit=6')})}
        c = results.compare(old, new)
        self.assertEqual((c.regressions, [r[1] for r in c.oracle]), ([], ['proc.thread-times']))
        self.assertIn("the machine's, not a regression of vmia (1)", results.summary(c, old, new))

    def test_unexpected_cell_is_absent_not_missing(self):
        c = results.compare(self.old, self.new, expect=['linux-worker-x86_64'])
        self.assertEqual(c.missing, [])
        self.assertEqual([r[0] for r in c.absent], ['windows-x64'])

    def test_summary(self):
        text = results.summary(self.comparison, self.old, self.new)
        self.assertIn('### Regressions: passed before, fail now (1)', text)
        self.assertIn('`net.tcp-http` (passed at `aaaaaaaaaaaa`)', text)
        self.assertIn('### Improvements: failed before, pass now (1)', text)
        self.assertIn('### Missing: a CI cell without results this time', text)
        self.assertIn('### New capabilities that fail (1)', text)

    def test_cli_exit_status(self):
        with tempfile.TemporaryDirectory() as temporary:
            old, new = Path(temporary, 'old.tsv'), Path(temporary, 'new.tsv')
            old.write_text(results.format_records(self.old))
            new.write_text(results.format_records(self.new))
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(results.main(['diff', str(old), str(new)]), 1)
                self.assertEqual(results.main(['diff', str(new), str(new)]), 0)
            self.assertIn('No verdict changed.', out.getvalue())


class Store(unittest.TestCase):
    def test_publish_history_and_tables(self):
        with tempfile.TemporaryDirectory() as temporary:
            store = Path(temporary, 'store')
            old = results.collect(FIXTURES / 'before', A, warn=quiet)
            new = results.collect(FIXTURES / 'after', B, warn=quiet)
            results.publish(store, old)
            results.publish(store, new)
            index = results.read_index(store)
            self.assertEqual([e[0] for e in index], [A, B])
            self.assertTrue((store / 'runs/aa' / f'{A}.tsv').is_file())
            latest = results.load(store)
            # Each cell's newest run: Windows still from A, Linux from B.
            self.assertEqual(latest['windows-x64'].commit, A)
            self.assertEqual(latest['linux-worker-x86_64'].commit, B)
            # A late rerun of A replaces A's cells in A's file, not B's newer ones in latest.tsv.
            rerun = results.collect(FIXTURES / 'before', A, warn=quiet)
            rerun['linux-worker-x86_64'].records['net.tcp-http'] = results.Record('fail', 'flaky')
            results.publish(store, {'linux-worker-x86_64': rerun['linux-worker-x86_64']})
            self.assertEqual(results.load(store)['linux-worker-x86_64'].commit, B)
            self.assertEqual(results.load(store / 'runs/aa' / f'{A}.tsv')['linux-worker-x86_64']
                             .records['net.tcp-http'].reason, 'flaky')
            self.assertEqual([e[0] for e in results.read_index(store)], [A, B])
            baseline = (store / 'BASELINE.md').read_text()
            self.assertIn(f'newest commit with results is `{B}`', baseline)
            self.assertIn('| macOS arm64 | no recent result | | | | | |', baseline)
            self.assertIn('| `net.tcp-http` TCP 回环 | - | ❌ | - | - | - | - |', baseline)
            self.assertIn("| Linux x86-64 | `net.tcp-http` | fail | exit=134, stderr=b'Assertion failed: x "
                          "(tests/elf-runtime/fixtures/tcp_http.c: 40)' |", baseline)
            # Historical cells have no column without a recent result.
            self.assertNotIn('CrossOver', baseline)

    def test_stale_cell_has_no_recent_result(self):
        with tempfile.TemporaryDirectory() as temporary:
            store = Path(temporary)
            results.publish(store, results.collect(FIXTURES / 'before', A, warn=quiet))
            for number in range(results.RECENT):
                commit = f'{number:040x}'
                results.publish(store, {'linux-worker-x86_64': results.CellRun(commit, '2026-12-03T00:00:00Z', {
                    'loader.static-pie': results.Record('pass')})})
            baseline = (store / 'BASELINE.md').read_text()
            self.assertIn('| Windows x64 (native) | no recent result (last: `aaaaaaaaaaaa`', baseline)

    def test_matrix_section(self):
        with tempfile.TemporaryDirectory() as temporary:
            store = Path(temporary, 'store')
            results.publish(store, results.collect(FIXTURES / 'after', B, warn=quiet))
            matrix = Path(temporary, 'MATRIX.md')
            matrix.write_text(f'# Matrix\n\n{results.GENERATED_BEGIN}\nold\n{results.GENERATED_END}\n\n## Notes\nkept\n')
            results.render_store(store, matrix=matrix)
            text = matrix.read_text()
            self.assertNotIn('\nold\n', text)
            self.assertTrue(text.endswith('## Notes\nkept\n'))
            row = next(line for line in text.splitlines() if line.startswith('| 2. Smoke'))
            # Linux amd64 passed loader.static-pie (vdso: no result); Windows: no recent result.
            self.assertEqual(row.split(' | ')[1:3], ['✅ 1/1', 'no recent result'])
            build = next(line for line in text.splitlines() if line.startswith('| 1. Build'))
            self.assertEqual(set(build.split(' | ')[1:-1]), {'unverified (no test)'})
            threads = next(line for line in text.splitlines() if line.startswith('| 4. Threads'))
            self.assertEqual(threads.split(' | ')[1], '❌ 1/1 fail')

    def test_cli_publish_from_collect(self):
        with tempfile.TemporaryDirectory() as temporary:
            run, store = Path(temporary, 'run.tsv'), Path(temporary, 'store')
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(results.main(['collect', '--reports', str(FIXTURES / 'after'), '--commit', B,
                                               '-o', str(run)]), 0)
                self.assertEqual(results.main(['publish', '--store', str(store), str(run)]), 0)
                # A run without a recorded commit is refused.
                shutil.copy(run, Path(temporary, 'bad.tsv'))
                bad = Path(temporary, 'bad.tsv')
                bad.write_text(bad.read_text().replace(B, '-'))
                self.assertEqual(results.main(['publish', '--store', str(store), str(bad)]), 2)
            self.assertEqual(results.load(store)['wasm-node-x86_64'].commit, B)


if __name__ == '__main__':
    unittest.main()
