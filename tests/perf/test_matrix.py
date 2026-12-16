"""The performance matrix's records, retention and tables (tests/perf/matrix.py), on synthetic
results files, offline. Run by check A of runtime/tools/check_build.sh."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ElementTree

sys.path.insert(0, str(Path(__file__).resolve().parent))

import matrix  # noqa: E402


def results(day, cpu='AMD EPYC 7763 64-Core Processor', arch='x86_64', factor=1.0, commit='a' * 40, wasm=True,
            dirty=False):
    """A results.json as bench.py run --matrix ci writes it: native, vmia-shadow and vmia-wasm."""
    records = []
    for case, native, shadow, web in (('cpu.fib', 100.0, 170.0, 2500.0), ('sys.getpid', 60.0, 130.0, 900.0),
                                      ('proc.fork-exec', 300000.0, 6e6, 4e7)):
        records.append({'case': case, 'label': 'native', 'result': 'PASS', 'config': {'comparator': 'native'},
                        'unit': 'ms', 'median': native, 'ratio_to_native': 1.0, 'noisy': False})
        records.append({'case': case, 'label': 'vmia-shadow', 'result': 'PASS', 'unit': 'ms',
                        'config': {'comparator': 'vmia', 'backend': 'linux', 'engine': 'shadow', 'cpu': 'host'},
                        'median': shadow * factor, 'ratio_to_native': shadow * factor / native,
                        'noisy': case == 'sys.getpid'})
        if wasm:
            records.append({'case': case, 'label': 'vmia-wasm', 'result': 'PASS', 'unit': 'ms',
                            'config': {'comparator': 'vmia', 'backend': 'wasm-node', 'engine': 'wasm'},
                            'median': web, 'ratio_to_native': web / native, 'noisy': False})
    records.append({'case': 'net.tcp-latency', 'label': 'vmia-shadow', 'result': 'FAIL', 'detail': 'exit status 1',
                    'config': {'comparator': 'vmia', 'backend': 'linux'}, 'unit': 'ns/op'})
    # Another build of the worker (bench.py --worker) is an A/B comparison, not a series.
    records.append({'case': 'cpu.fib', 'label': 'vmia-old', 'result': 'PASS', 'unit': 'ms', 'ratio_to_native': 9.0,
                    'config': {'comparator': 'vmia', 'backend': 'linux', 'build': 'old'}})
    return {'schema': 'vmia-perf/1', 'backend': 'linux',
            'host': {'cpu': cpu, 'arch': arch, 'kernel': '6.11.0-1018-azure', 'os': 'Ubuntu 24.04.1 LTS'},
            'build': {'commit': commit, 'dirty': dirty}, 'started': f'2026-12-{day:02d}T03:00:00Z',
            'finished': f'2026-12-{day:02d}T03:09:00Z', 'results': records,
            'configurations': {'native': {}, 'vmia-shadow': {}, 'vmia-wasm': {}, 'vmia-old': {}}}


def five_results(day, factor=1.0, commit='b' * 40):
    """A results.json as bench.py run --matrix five writes it: native and the five ways' others."""
    records = []
    ways = {'vmia-shadow': ('vmia', 1.2), 'vmia-wasm32': ('vmia', 1.6), 'wasi-node': ('wasi', 1.5),
            'wasmtime': ('wasi', 1.4), 'vmia-wasm': ('vmia', 14.0)}
    for case in ('five.fib', 'five.zstd', 'five.zstd-fork'):
        records.append({'case': case, 'label': 'native', 'result': 'PASS', 'config': {'comparator': 'native'},
                        'unit': 'ms', 'median': 200.0, 'ratio_to_native': 1.0, 'noisy': False,
                        'extra': {'exit_ms': 210.0}, 'exit_ratio_to_native': 1.0})
        for label, (comparator, ratio) in ways.items():
            if comparator == 'wasi' and case == 'five.zstd-fork':
                records.append({'case': case, 'label': label, 'result': 'SKIP', 'config': {'comparator': comparator},
                                'unit': 'ms', 'detail': 'not possible: WASI has no fork'})
                continue
            records.append({'case': case, 'label': label, 'result': 'PASS', 'config': {'comparator': comparator},
                            'unit': 'ms', 'median': 200.0 * ratio * factor, 'ratio_to_native': ratio * factor,
                            'exit_ratio_to_native': ratio * factor + 1, 'noisy': False})
    return {'schema': 'vmia-perf/1', 'backend': 'linux', 'options': {'matrix': 'five'},
            'host': {'cpu': 'AMD EPYC 7763 64-Core Processor', 'arch': 'x86_64'},
            'build': {'commit': commit, 'dirty': False}, 'started': f'2026-12-{day:02d}T04:00:00Z',
            'finished': f'2026-12-{day:02d}T04:09:00Z', 'results': records,
            'configurations': {label: {} for label in ('native', *ways)}}


class Matrix(unittest.TestCase):
    def test_cpu_slug(self):
        self.assertEqual(matrix.cpu_slug('AMD EPYC 7763 64-Core Processor'), 'amd-epyc-7763')
        self.assertEqual(matrix.cpu_slug('AMD EPYC 9754 128-Core Processor'), 'amd-epyc-9754')
        self.assertEqual(matrix.cpu_slug('Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz'),
                         'intel-xeon-platinum-8370c-2-80ghz')
        self.assertEqual(matrix.cpu_slug('Intel(R) Xeon(R) Processor @ 2.30GHz'), 'intel-xeon-2-30ghz')
        self.assertEqual(matrix.cpu_slug('Neoverse-N2'), 'neoverse-n2')
        self.assertEqual(matrix.cpu_slug(''), 'unknown-cpu')

    def test_record_splits_series(self):
        rounds = matrix.record(results(1), 'hosted', runner='ubuntu-24.04', run_url='https://example.invalid/1')
        self.assertEqual(sorted(rounds), ['linux-x86_64-amd-epyc-7763-hosted', 'wasm-node-x86_64-amd-epyc-7763-hosted'])
        shadow = rounds['linux-x86_64-amd-epyc-7763-hosted']
        self.assertEqual({r['label'] for r in shadow['results']}, {'native', 'vmia-shadow'})
        self.assertEqual(shadow['matrix']['label'], 'vmia-shadow')
        self.assertEqual(shadow['matrix']['runner'], 'ubuntu-24.04')
        self.assertEqual(matrix.round_name(shadow), '20261201T030900Z-aaaaaaaaaaaa.json')
        with self.assertRaises(SystemExit):
            matrix.record(results(1), 'cloud')

    def test_update_prunes_and_renders(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            store = tmp / 'store'
            # Twelve nights on one hosted CPU (the newest ten kept), one on another, one self-hosted.
            for day in range(1, 13):
                matrix.write_rounds(matrix.record(results(day, factor=1 + day / 100, commit=f'{day:040x}'), 'hosted'),
                                    tmp / f'in{day}')
            matrix.write_rounds(matrix.record(results(12, cpu='Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz',
                                                      wasm=False), 'hosted'), tmp / 'intel')
            matrix.write_rounds(matrix.record(results(12, cpu='AMD EPYC 9754 128-Core Processor', wasm=False),
                                              'self-hosted', runner='vmia'), tmp / 'epyc')
            # A round of a checkout with changes, and a stray file, are left out.
            matrix.write_rounds(matrix.record(results(13, dirty=True), 'hosted'), tmp / 'dirty')
            (tmp / 'stray.json').write_text('{"schema": "vmia-perf/1"}')
            self.assertEqual(matrix.main(['update', '--store', str(store), *(str(tmp / f'in{d}') for d in range(1, 13)),
                                          str(tmp / 'intel'), str(tmp / 'epyc'), str(tmp / 'dirty'),
                                          str(tmp / 'stray.json')]), 0)
            kept = sorted(p.name for p in (store / 'runs/linux-x86_64-amd-epyc-7763-hosted').iterdir())
            self.assertEqual(len(kept), 10)
            self.assertTrue(kept[0].startswith('20261203T'), kept)
            self.assertTrue(kept[-1].startswith('20261212T'), kept)
            self.assertEqual(len(list((store / 'runs').iterdir())), 4)

            # A second update with nothing new changes nothing; the store stays at ten.
            before = (store / 'BENCHMARKS.md').read_text()
            matrix.main(['update', '--store', str(store)])
            self.assertEqual((store / 'BENCHMARKS.md').read_text(), before)

            summary = json.loads((store / 'summary.json').read_text())
            fib = summary['series']['linux-x86_64-amd-epyc-7763-hosted']['cases']['cpu.fib']
            ratios = [1.7 * (1 + day / 100) for day in range(3, 13)]
            self.assertEqual(fib['n'], 10)
            self.assertAlmostEqual(fib['median'], sorted(ratios)[4] / 2 + sorted(ratios)[5] / 2, places=3)
            self.assertAlmostEqual(fib['min'], min(ratios), places=3)
            self.assertAlmostEqual(fib['max'], max(ratios), places=3)
            getpid = summary['series']['linux-x86_64-amd-epyc-7763-hosted']['cases']['sys.getpid']
            self.assertEqual(getpid['noisy'], 10)
            tcp = summary['series']['linux-x86_64-amd-epyc-7763-hosted']['cases']['net.tcp-latency']
            self.assertEqual((tcp['n'], tcp['failed']), (0, 10))

            table = (store / 'BENCHMARKS.md').read_text()
            self.assertIn('| Series | Platform | CPU | Runner | Rounds | Last round | Commit |', table)
            self.assertIn('Intel(R) Xeon(R) Platinum 8370C', table)
            self.assertIn('AMD EPYC 9754 128-Core Processor | self-hosted | 1 |', table)
            self.assertIn(f'**{fib["median"]:.2f}×** {fib["min"]:.2f}–{fib["max"]:.2f} · n=10', table)
            self.assertIn('fail (10)', table)
            self.assertIn(' †', table)  # sys.getpid: every round noisy
            self.assertNotIn('vmia-old', table)
            row = next(line for line in table.splitlines() if line.startswith('| fork and exec |'))
            self.assertEqual(row.count('|'), 2 + 4 + 1)  # workload, case, four series
            # The rows follow CASES' order.
            self.assertLess(table.index('`sys.getpid`'), table.index('`proc.fork-exec`'))
            self.assertLess(table.index('`proc.fork-exec`'), table.index('`cpu.fib`'))

            root = ElementTree.fromstring((store / 'summary.svg').read_text())
            self.assertTrue(root.tag.endswith('svg'))
            texts = [element.text for element in root.iter() if element.tag.endswith('text')]
            self.assertIn(f'{fib["median"]:.2f}×', texts)
            self.assertIn('WebAssembly (Node) x86_64', texts)

    def test_five_ways(self):
        rounds = matrix.record(five_results(1), 'hosted', runner='ubuntu-24.04')
        self.assertEqual(sorted(rounds), ['five-ways-x86_64-amd-epyc-7763-hosted'])
        self.assertEqual(len(rounds['five-ways-x86_64-amd-epyc-7763-hosted']['results']), 3 * 6)
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            for day in range(1, 13):
                matrix.write_rounds(matrix.record(five_results(day, 1 + day / 100, f'{day:040x}'), 'hosted'),
                                    tmp / f'five{day}')
            matrix.write_rounds(matrix.record(results(12), 'hosted'), tmp / 'ci')
            matrix.main(['update', '--store', str(tmp / 'store'), *(str(tmp / f'five{d}') for d in range(1, 13)),
                         str(tmp / 'ci')])
            self.assertEqual(len(list((tmp / 'store/runs/five-ways-x86_64-amd-epyc-7763-hosted').iterdir())), 10)
            table = (tmp / 'store/BENCHMARKS.md').read_text()
            # The matrix keeps its two series; the five ways have a table of their own.
            matrix_part, five_part = table.split('## Same source, five ways')
            self.assertNotIn('five-ways', matrix_part)
            row = next(line for line in matrix_part.splitlines() if line.startswith('| fork and exec |'))
            self.assertEqual(row.count('|'), 2 + 2 + 1)
            fib = [line for line in five_part.splitlines() if line.startswith('| calls.c fib')]
            self.assertEqual(len(fib), 2)  # the timed pass and spawn to exit
            ratios = sorted(1.6 * (1 + day / 100) for day in range(3, 13))
            self.assertIn(f'**{(ratios[4] + ratios[5]) / 2:.2f}×** {ratios[0]:.2f}–{ratios[-1]:.2f}', fib[0])
            self.assertIn('1.00× (200 ms)', fib[0])
            fork = next(line for line in five_part.splitlines() if line.startswith('| the same in 4 children'))
            self.assertEqual(fork.count('not possible (no fork)'), 2)
            summary = json.loads((tmp / 'store/summary.json').read_text())
            five = summary['series']['five-ways-x86_64-amd-epyc-7763-hosted']
            self.assertEqual(five['ways']['five.fib']['wasmtime']['n'], 10)
            self.assertNotIn('vmia-wasm32', five['ways']['five.fib']['vmia-shadow'])
            headline = summary['five_ways']
            self.assertEqual(set(headline), {'workload', 'machine', 'date', 'ways'})
            self.assertEqual(set(headline['ways']), {'native', 'vmia-elf', 'vmia-wasm32', 'wasmtime', 'vmia-x86-wasm'})
            self.assertEqual(headline['ways']['native'], 1.0)
            wasmtime = sorted(1.4 * (1 + day / 100) for day in range(3, 13))
            self.assertAlmostEqual(headline['ways']['wasmtime'], (wasmtime[4] + wasmtime[5]) / 2, places=3)
            self.assertEqual(headline['workload'], 'zstd decode')
            self.assertEqual(headline['date'], '2026-12-12T04:09:00Z')
            ElementTree.fromstring((tmp / 'store/summary.svg').read_text())
            texts = ''.join(t for t in (tmp / 'store/summary.svg').read_text().splitlines())
            self.assertNotIn('five-ways', texts)

    def test_empty_store(self):
        with tempfile.TemporaryDirectory() as tmp:
            matrix.main(['render', '--store', tmp])
            self.assertIn('No rounds yet.', Path(tmp, 'BENCHMARKS.md').read_text())
            ElementTree.fromstring(Path(tmp, 'summary.svg').read_text())

    def test_escaping(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            matrix.write_rounds(matrix.record(results(1, cpu='Odd <CPU> & "Co"'), 'hosted'), out / 'in')
            matrix.main(['update', '--store', str(out / 'store'), str(out / 'in')])
            ElementTree.fromstring((out / 'store/summary.svg').read_text())


if __name__ == '__main__':
    unittest.main()
