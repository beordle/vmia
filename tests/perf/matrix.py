#!/usr/bin/env python3
"""The performance matrix (tests/perf/README.md, "The performance matrix"; runtime/refactor/55-perf-matrix.md).

    matrix.py record RESULTS.json --kind hosted|self-hosted --out DIR [--runner LABEL] [--run-url URL]
    matrix.py update --store CHECKOUT [--keep 10] DIR...
    matrix.py render --store CHECKOUT

`record` runs where bench.py ran (`bench.py run --matrix ci`): it splits one results file into one
round per series, a series being one vmia configuration on one kind of machine (platform,
architecture, CPU model, hosted or self-hosted), and writes each as DIR/SERIES/STAMP-COMMIT.json:
bench.py's own document with that configuration's results and native's, and a `matrix` block
that says which series it is. `update` adds such rounds to a checkout of the `perf-data` branch
(runs/SERIES/), keeps the newest KEEP of each series and regenerates the branch's BENCHMARKS.md,
summary.svg and summary.json. `render` only regenerates them.

The ratio of a round is bench.py's ratio_to_native: vmia over native on the same machine in the
same run, interleaved (higher is slower; throughput cases inverted so that higher is still slower).
A cell of the matrix is the median of the kept rounds' ratios, with their range and their number.

A results file of `bench.py run --matrix five` ("same source, five ways") is one round of one series
of its own (five-ways-ARCH-CPU-KIND) that keeps every configuration: BENCHMARKS.md shows it in a
table of its own, a column per way, both the timed pass and the time from start to exit.
"""

import argparse
import json
from pathlib import Path
import re
import shutil
import statistics
import sys
from xml.sax.saxutils import escape

SCHEMA = 'vmia-perf-matrix/1'
KEEP = 10
KINDS = ('hosted', 'self-hosted')

# The rows, in this order, with what each measures; a case a round has that is not here comes after
# them, by name.
CASES = {
    'start.static': 'Start a static program (time to first output)',
    'sys.getpid': 'System call round trip (getpid)',
    'sys.pipe-rw': 'Pipe write and read, one process',
    'proc.fork-exit-wait': 'fork, exit, wait',
    'proc.fork-exec': 'fork and exec',
    'mem.page-fault': 'First touch of a page',
    'cpu.fib': 'CPU: recursive calls',
    'cpu.dispatch': 'CPU: indirect calls',
    'cpu.interp': 'CPU: interpreter loop',
    'cpu.jcc': 'CPU: conditional branches',
    'io.small-files': 'Create, stat, open, unlink small files',
    'net.tcp-latency': 'TCP round trip on loopback',
}
# What summary.svg shows: a few headline cases.
HEADLINE = ('cpu.interp', 'cpu.fib', 'sys.getpid', 'proc.fork-exec', 'start.static')
PLATFORMS = {'linux': 'Linux', 'wasm-node': 'WebAssembly (Node)', 'windows': 'Windows', 'darwin': 'macOS'}
# "Same source, five ways" (bench.py run --matrix five): its series, its rows and its columns.
FIVE = 'five-ways'
FIVE_CASES = {
    'five.fib': 'calls.c fib: recursive calls',
    'five.dispatch': 'calls.c dispatch: indirect calls',
    'five.interp': 'calls.c interp: bytecode interpreter',
    'five.jcc': 'calls.c jcc: conditional branches',
    'five.zstd': 'Zstandard decoder, 0.9 MB × 160',
    'five.zstd-fork': 'the same in 4 children of fork(), piped back',
}
FIVE_WAYS = {
    'vmia-shadow': '2. vmia, native host<br>(the static ELF)',
    'vmia-wasm32': '3. vmia wasm32 channel<br>(vmia.wasm in Node)',
    'wasi-node': '4. plain WASI<br>(Node)',
    'wasmtime': '4. plain WASI<br>(Wasmtime)',
    'vmia-wasm': '5. vmia, x86-64 ELF<br>in WebAssembly (Node)',
}


def cpu_slug(model):
    """A CPU model as it goes into a series key: 'AMD EPYC 7763 64-Core Processor' -> 'amd-epyc-7763',
    'Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz' -> 'intel-xeon-platinum-8370c-2-80ghz'."""
    text = (model or '').lower()
    text = re.sub(r'\((r|tm|c)\)', ' ', text)
    # The nominal frequency stays: a virtual machine's masked name ('Intel(R) Xeon(R) Processor
    # @ 2.30GHz') has nothing else.
    text = re.sub(r'@\s*([0-9.]+)\s*ghz.*$', r' \1ghz', text)
    text = re.sub(r'@.*$', ' ', text)
    text = re.sub(r'\b(cpu|processor|\d+-core)\b', ' ', text)
    text = re.sub(r'[^a-z0-9]+', '-', text).strip('-')
    return text or 'unknown-cpu'


def stamp(date):
    """2026-12-14T03:17:00Z -> 20261214T031700Z: file names sort as the rounds were taken."""
    return re.sub(r'[^0-9TZ]', '', date)


# ---------------------------------------------------------------------------------------------
# record


def record(document, kind, runner='', run_url=''):
    """{series: round document} for every vmia configuration of DOCUMENT (bench.py's results.json)."""
    if kind not in KINDS:
        raise SystemExit(f'matrix: --kind is one of {", ".join(KINDS)}, not {kind!r}')
    host = document.get('host', {})
    build = document.get('build', {})
    arch = host.get('arch') or 'unknown'
    date = document.get('finished') or document.get('started') or ''
    rounds = {}
    if document.get('options', {}).get('matrix') == 'five':
        # One series with every way: each is compared with native of the same run.
        series = f'{FIVE}-{arch}-{cpu_slug(host.get("cpu"))}-{kind}'
        kept = dict(document)
        kept['matrix'] = {'schema': SCHEMA, 'series': series, 'platform': FIVE, 'arch': arch,
                          'cpu': host.get('cpu') or '', 'kind': kind, 'runner': runner, 'label': FIVE,
                          'commit': build.get('commit', ''), 'dirty': bool(build.get('dirty')),
                          'date': date, 'run_url': run_url}
        return {series: kept}
    labels = sorted({r['label'] for r in document.get('results', [])
                     if r.get('config', {}).get('comparator') == 'vmia'})
    for label in labels:
        config = next(r['config'] for r in document['results'] if r['label'] == label)
        platform = config.get('backend', 'linux')
        if config.get('build'):
            continue  # another build of the worker (bench.py --worker): an A/B run, not a series
        series = f'{platform}-{arch}-{cpu_slug(host.get("cpu"))}-{kind}'
        kept = dict(document)
        kept['results'] = [r for r in document['results'] if r['label'] in (label, 'native')]
        kept['configurations'] = {k: v for k, v in document.get('configurations', {}).items()
                                  if k in (label, 'native')}
        kept['matrix'] = {'schema': SCHEMA, 'series': series, 'platform': platform, 'arch': arch,
                          'cpu': host.get('cpu') or '', 'kind': kind, 'runner': runner, 'label': label,
                          'commit': build.get('commit', ''), 'dirty': bool(build.get('dirty')),
                          'date': date, 'run_url': run_url}
        rounds[series] = kept
    return rounds


def round_name(document):
    meta = document['matrix']
    return f'{stamp(meta["date"])}-{(meta["commit"] or "unknown")[:12]}.json'


def write_rounds(rounds, out):
    written = []
    for series, document in rounds.items():
        directory = Path(out) / series
        directory.mkdir(parents=True, exist_ok=True)
        path = directory / round_name(document)
        path.write_text(json.dumps(document, indent=1) + '\n')
        written.append(path)
    return written


# ---------------------------------------------------------------------------------------------
# update: the store is a checkout of the perf-data branch


def load_round(path):
    try:
        document = json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return None
    meta = document.get('matrix')
    if not isinstance(meta, dict) or meta.get('schema') != SCHEMA or not meta.get('series'):
        return None
    if not re.fullmatch(r'[a-z0-9_.-]+', meta['series']):
        return None
    return document


def add(store, inputs):
    """Copies the rounds under INPUTS (directories as `record` writes them, or files) into
    STORE/runs/SERIES/; returns how many. Files that are not rounds are left out, and said so."""
    added = 0
    files = []
    for item in inputs:
        item = Path(item)
        files += sorted(item.rglob('*.json')) if item.is_dir() else [item]
    for path in files:
        document = load_round(path)
        if document is None:
            print(f'matrix: {path}: not a round of the matrix; left out', file=sys.stderr)
            continue
        if document['matrix'].get('dirty'):
            print(f'matrix: {path}: measured a checkout with changes; left out', file=sys.stderr)
            continue
        target = Path(store) / 'runs' / document['matrix']['series'] / round_name(document)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)
        added += 1
    return added


def prune(store, keep=KEEP):
    """Keeps the newest KEEP rounds of each series (names sort by time); returns the removed paths."""
    removed = []
    runs = Path(store) / 'runs'
    if not runs.is_dir():
        return removed
    for series in sorted(p for p in runs.iterdir() if p.is_dir()):
        rounds = sorted(series.glob('*.json'))
        for old in rounds[:max(0, len(rounds) - keep)]:
            old.unlink()
            removed.append(old)
        if not any(series.iterdir()):
            series.rmdir()
    return removed


# ---------------------------------------------------------------------------------------------
# render


def collect(store):
    """{series: {'meta': newest round's matrix block, 'rounds': n, 'cases': {case: summary}}}."""
    found = {}
    runs = Path(store) / 'runs'
    for directory in sorted(p for p in runs.iterdir() if p.is_dir()) if runs.is_dir() else ():
        documents = [d for d in (load_round(p) for p in sorted(directory.glob('*.json'))) if d]
        if not documents:
            continue
        if documents[-1]['matrix']['platform'] == FIVE:
            found[directory.name] = collect_five(documents)
            continue
        ratios, noisy, failed, units = {}, {}, {}, {}
        for document in documents:
            label = document['matrix']['label']
            for result in document.get('results', []):
                if result.get('label') != label:
                    continue
                case = result['case']
                units[case] = result.get('unit', '')
                if result.get('result') == 'PASS' and result.get('ratio_to_native'):
                    ratios.setdefault(case, []).append(float(result['ratio_to_native']))
                    noisy[case] = noisy.get(case, 0) + bool(result.get('noisy'))
                elif result.get('result') == 'FAIL':
                    failed[case] = failed.get(case, 0) + 1
        cases = {}
        for case in sorted(set(ratios) | set(failed)):
            values = ratios.get(case, [])
            summary = {'n': len(values), 'noisy': noisy.get(case, 0), 'failed': failed.get(case, 0),
                       'unit': units.get(case, '')}
            if values:
                summary.update(median=round(statistics.median(values), 4), mean=round(statistics.fmean(values), 4),
                               min=round(min(values), 4), max=round(max(values), 4))
            cases[case] = summary
        newest = documents[-1]['matrix']
        found[directory.name] = {'meta': newest, 'rounds': len(documents),
                                 'first': documents[0]['matrix']['date'], 'cases': cases}
    return found


def summarize(values, noisy=0, failed=0):
    summary = {'n': len(values), 'noisy': noisy, 'failed': failed}
    if values:
        summary.update(median=round(statistics.median(values), 4), mean=round(statistics.fmean(values), 4),
                       min=round(min(values), 4), max=round(max(values), 4))
    return summary


def collect_five(documents):
    """A five-ways series: {'ways': {case: {label: summary}}, 'exit': the same of the time from start
    to exit, 'native_ms': {case: median of native's medians}, 'skipped': {case: {label: why}}}."""
    ratios, exits, noisy, failed, native, skipped = {}, {}, {}, {}, {}, {}
    for document in documents:
        for result in document.get('results', []):
            case, label = result['case'], result.get('label')
            if label == 'native':
                if result.get('result') == 'PASS' and result.get('median'):
                    native.setdefault(case, []).append(float(result['median']))
                continue
            key = (case, label)
            if result.get('result') == 'PASS' and result.get('ratio_to_native'):
                ratios.setdefault(key, []).append(float(result['ratio_to_native']))
                noisy[key] = noisy.get(key, 0) + bool(result.get('noisy'))
                if result.get('exit_ratio_to_native'):
                    exits.setdefault(key, []).append(float(result['exit_ratio_to_native']))
            elif result.get('result') == 'FAIL':
                failed[key] = failed.get(key, 0) + 1
            elif result.get('result') == 'SKIP':
                skipped.setdefault(case, {})[label] = result.get('detail', '')
    ways, exit_ways = {}, {}
    for case, label in sorted(set(ratios) | set(failed)):
        key = (case, label)
        ways.setdefault(case, {})[label] = summarize(ratios.get(key, []), noisy.get(key, 0), failed.get(key, 0))
        exit_ways.setdefault(case, {})[label] = summarize(exits.get(key, []), 0, failed.get(key, 0))
    return {'meta': documents[-1]['matrix'], 'rounds': len(documents), 'first': documents[0]['matrix']['date'],
            'cases': {}, 'ways': ways, 'exit': exit_ways, 'skipped': skipped,
            'native_ms': {case: round(statistics.median(values), 2) for case, values in native.items()}}


def order(cases):
    listed = [c for c in CASES if c in cases]
    return listed + sorted(c for c in cases if c not in CASES)


def series_order(found, five=False):
    """The series of the matrix (FIVE: of "same source, five ways" instead). Linux before
    WebAssembly; hosted before self-hosted; then by key."""
    rank = {name: i for i, name in enumerate(PLATFORMS)}
    chosen = [s for s in found if (found[s]['meta']['platform'] == FIVE) == five]
    return sorted(chosen, key=lambda s: (rank.get(found[s]['meta']['platform'], 99), found[s]['meta']['arch'],
                                         found[s]['meta']['kind'], s))


def column_title(meta, separator):
    platform = PLATFORMS.get(meta['platform'], meta['platform'])
    return separator.join([f'{platform} {meta["arch"]}', meta['cpu'] or 'unknown CPU', meta['kind']])


def cell_text(summary):
    if not summary:
        return '—'
    if not summary['n']:
        return f'fail ({summary["failed"]})'
    text = f'**{summary["median"]:.2f}×** {summary["min"]:.2f}–{summary["max"]:.2f} · n={summary["n"]}'
    if summary['noisy'] * 2 > summary['n']:
        text += ' †'
    if summary['failed']:
        text += f' · {summary["failed"]} failed'
    return text


def markdown(found, keep):
    lines = [
        '# vmia performance matrix',
        '',
        'Generated by `tests/perf/matrix.py` on the `perf-data` branch from the rounds in `runs/`; written by',
        'CI (`.github/workflows/perf.yml`), never by hand. Design: `runtime/refactor/55-perf-matrix.md`;',
        'the harness: `tests/perf/README.md`; curated numbers with their full reports: `docs/benchmarks.md`',
        'on `main`.',
        '',
        'Each round runs `bench.py run --matrix ci` on one machine: native and vmia interleaved, five',
        'repetitions each. A round\'s ratio is vmia\'s median over native\'s on that machine in that run',
        '(higher is slower; for throughput the inverse, so higher is still slower). A cell is the median',
        f'of the last {keep} rounds\' ratios of its series (kept: the newest {keep}), their range, and how',
        'many there are. † marks a cell most of whose rounds the harness marked noisy (coefficient of',
        'variation over its limit, or the calibration probe drifted).',
        '',
    ]
    if not found:
        lines += ['No rounds yet.', '']
        return '\n'.join(lines)
    names = series_order(found)
    if not names:
        return '\n'.join(lines + ['No rounds of the matrix yet.', ''] + five_markdown(found, keep))
    newest = max(found[s]['meta']['date'] for s in names)
    lines += ['## Series', '',
              '| Series | Platform | CPU | Runner | Rounds | Last round | Commit |',
              '| --- | --- | --- | --- | ---: | --- | --- |']
    for index, name in enumerate(names, 1):
        entry = found[name]
        meta = entry['meta']
        commit = meta['commit'][:10] or '?'
        if meta.get('run_url'):
            commit = f'[`{commit}`]({meta["run_url"]})'
        else:
            commit = f'`{commit}`'
        stale = ' (stale)' if meta['date'][:10] < newest[:10] and days_between(meta['date'], newest) > 14 else ''
        platform = PLATFORMS.get(meta['platform'], meta['platform'])
        lines.append(f'| S{index} `{name}` | {platform} {meta["arch"]} | {meta["cpu"] or "unknown"} | '
                     f'{meta["kind"]} | {entry["rounds"]} | {meta["date"]}{stale} | {commit} |')
    lines += ['', '## Ratio to native (median of the kept rounds)', '',
              '| Workload | Case | ' + ' | '.join(f'S{i}: {column_title(found[s]["meta"], "<br>")}'
                                                  for i, s in enumerate(names, 1)) + ' |',
              '| --- | --- |' + ' ---: |' * len(names)]
    cases = order({case for s in names for case in found[s]['cases']})
    for case in cases:
        cells = [cell_text(found[s]['cases'].get(case)) for s in names]
        lines.append(f'| {CASES.get(case, case)} | `{case}` | ' + ' | '.join(cells) + ' |')
    lines += ['', 'Not covered yet: macOS, Windows, Linux AArch64 beyond GitHub\'s runner, and the real',
              'workloads (`app.*`, which need the benchmark rootfs and root); see the design.', '']
    return '\n'.join(lines + five_markdown(found, keep))


def five_cell(summary):
    if not summary:
        return '—'
    if not summary['n']:
        return f'fail ({summary["failed"]})' if summary['failed'] else '—'
    text = f'**{summary["median"]:.2f}×** {summary["min"]:.2f}–{summary["max"]:.2f}'
    if summary['noisy'] * 2 > summary['n']:
        text += ' †'
    if summary['failed']:
        text += f' · {summary["failed"]} failed'
    return text


def five_markdown(found, keep):
    """The "same source, five ways" tables: one pair (timed pass, start to exit) per series."""
    names = series_order(found, five=True)
    if not names:
        return []
    lines = [
        '## Same source, five ways', '',
        'The same C source (`tests/perf/five.c`: calls.c\'s kernels and Zstandard\'s decoder) run five ways:',
        '1. built for the host and run natively (the 1.00× baseline); 2. the same static ELF under vmia;',
        '3. built for vmia\'s native wasm32 channel (`vmia-cc`) and run by vmia.wasm in Node; 4. built for',
        'plain WASI and run by Node\'s own WASI and by Wasmtime (no vmia: the plain-WebAssembly reference;',
        'WASI has no fork, so the fork workload cannot run there); 5. the x86-64 ELF of 2 run by vmia.wasm',
        'in Node (the compatibility path). Each round: `bench.py run --matrix five`, all ways interleaved on one',
        'CPU, five repetitions. A cell is the median over the kept rounds of the ratio to native, and',
        'their range; the first table times the workload inside the program after a warm-up pass (no',
        'process start, no module compilation), the second the same runs from spawn to exit (Node\'s',
        'start, compiling vmia.wasm and the guest, Python\'s start for Wasmtime: all in). Design:',
        '`runtime/refactor/55-perf-matrix.md`, section 8.', '']
    for name in names:
        entry = found[name]
        meta = entry['meta']
        commit = meta['commit'][:10] or '?'
        commit = f'[`{commit}`]({meta["run_url"]})' if meta.get('run_url') else f'`{commit}`'
        lines += [f'### {meta["arch"]}, {meta["cpu"] or "unknown CPU"}, {meta["kind"]}', '',
                  f'`{name}`: {entry["rounds"]} rounds (kept: the newest {keep}), the last {meta["date"]} at {commit}.',
                  '']
        cases = [c for c in FIVE_CASES if c in entry['ways'] or c in entry['native_ms']]
        cases += sorted(c for c in set(entry['ways']) | set(entry['native_ms']) if c not in FIVE_CASES)
        for title, table in (('Timed pass, ratio to native', entry['ways']),
                             ('From spawn to exit, ratio to native', entry['exit'])):
            lines += [f'{title}:', '',
                      '| Workload | 1. native | ' + ' | '.join(FIVE_WAYS.values()) + ' |',
                      '| --- | ---: |' + ' ---: |' * len(FIVE_WAYS)]
            for case in cases:
                native = entry['native_ms'].get(case)
                cells = []
                for label in FIVE_WAYS:
                    summary = table.get(case, {}).get(label)
                    why = entry['skipped'].get(case, {}).get(label, '')
                    cells.append('not possible (no fork)' if not summary and why.startswith('not possible')
                                 else five_cell(summary))
                native_text = '1.00×' + (f' ({native:.0f} ms)' if native and title.startswith('Timed') else '')
                lines.append(f'| {FIVE_CASES.get(case, case)} | {native_text} | ' + ' | '.join(cells) + ' |')
            lines.append('')
    return lines


def days_between(a, b):
    from datetime import datetime
    try:
        first = datetime.strptime(a[:10], '%Y-%m-%d')
        second = datetime.strptime(b[:10], '%Y-%m-%d')
    except ValueError:
        return 0
    return abs((second - first).days)


def svg(found):
    """A small table of the headline ratios: rows HEADLINE, columns the series."""
    names = series_order(found)
    rows = [c for c in HEADLINE if any(c in found[s]['cases'] for s in names)]
    label_width, column_width, row_height, top = 230, 150, 24, 74
    width = label_width + column_width * max(1, len(names)) + 10
    height = top + row_height * max(1, len(rows)) + 30
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
           f'viewBox="0 0 {width} {height}" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif" '
           f'font-size="13" role="img" aria-label="vmia performance: ratio to native">',
           f'<rect width="{width}" height="{height}" fill="#ffffff" stroke="#d0d7de"/>',
           '<text x="10" y="22" font-size="15" font-weight="600" fill="#1f2328">'
           'vmia / native time (median of the last rounds; lower is better)</text>']
    if not names:
        out.append('<text x="10" y="50" fill="#57606a">No rounds yet.</text>')
    for index, name in enumerate(names):
        meta = found[name]['meta']
        x = label_width + column_width * index + column_width // 2
        platform = PLATFORMS.get(meta['platform'], meta['platform'])
        out.append(f'<text x="{x}" y="44" text-anchor="middle" font-weight="600" fill="#1f2328">'
                   f'{escape(platform)} {escape(meta["arch"])}</text>')
        cpu = meta['cpu'] or 'unknown CPU'
        cpu = cpu if len(cpu) <= 24 else cpu[:23] + '…'
        out.append(f'<text x="{x}" y="60" text-anchor="middle" font-size="11" fill="#57606a">'
                   f'{escape(cpu)}, {escape(meta["kind"])}</text>')
    for row, case in enumerate(rows):
        y = top + row_height * row + 16
        if row % 2 == 0:
            out.append(f'<rect x="1" y="{y - 16}" width="{width - 2}" height="{row_height}" fill="#f6f8fa"/>')
        out.append(f'<text x="10" y="{y}" fill="#1f2328">{escape(CASES.get(case, case))}</text>')
        for index, name in enumerate(names):
            summary = found[name]['cases'].get(case)
            x = label_width + column_width * index + column_width // 2
            text = f'{summary["median"]:.2f}×' if summary and summary['n'] else '—'
            out.append(f'<text x="{x}" y="{y}" text-anchor="middle" font-weight="600" fill="#1f2328">'
                       f'{escape(text)}</text>')
    if names:
        newest = max(found[s]['meta']['date'] for s in names)
        out.append(f'<text x="10" y="{height - 10}" font-size="11" fill="#57606a">'
                   f'Updated {escape(newest)} · BENCHMARKS.md on the perf-data branch has every case</text>')
    out.append('</svg>')
    return '\n'.join(out) + '\n'


def summary_json(found, keep):
    series = {name: {'meta': {k: found[name]['meta'][k] for k in ('platform', 'arch', 'cpu', 'kind', 'commit', 'date')},
                     'rounds': found[name]['rounds'], 'cases': found[name]['cases']}
              for name in series_order(found)}
    for name in series_order(found, five=True):
        entry = found[name]
        series[name] = {'meta': {k: entry['meta'][k] for k in ('platform', 'arch', 'cpu', 'kind', 'commit', 'date')},
                        'rounds': entry['rounds'], 'cases': {}, 'ways': entry['ways'], 'exit': entry['exit'],
                        'native_ms': entry['native_ms']}
    document = {'schema': SCHEMA, 'keep': keep, 'series': series}
    headline = five_headline(found)
    if headline:
        document['five_ways'] = headline
    return document


# The one five-ways row the project's homepage quotes (website/build.py reads summary.json's
# `five_ways`): the zstd workload on the first x86-64 five-ways series (else the first series).
FIVE_HEADLINE = ('five.zstd', 'zstd decode')
FIVE_HEADLINE_WAYS = {'vmia-elf': 'vmia-shadow', 'vmia-wasm32': 'vmia-wasm32', 'wasmtime': 'wasmtime',
                      'vmia-x86-wasm': 'vmia-wasm'}


def five_headline(found):
    names = series_order(found, five=True)
    if not names:
        return None
    name = next((n for n in names if found[n]['meta']['arch'] == 'x86_64'), names[0])
    entry = found[name]
    meta = entry['meta']
    case, workload = FIVE_HEADLINE
    row = entry['ways'].get(case, {})
    ways = {'native': 1.0}
    for key, label in FIVE_HEADLINE_WAYS.items():
        summary = row.get(label)
        ways[key] = summary['median'] if summary and summary.get('n') else None
    machine = f'{meta["cpu"] or "unknown CPU"}, {meta.get("runner") or meta["kind"]}'
    return {'workload': workload, 'machine': machine, 'date': meta['date'], 'ways': ways}


def render(store, keep=KEEP):
    store = Path(store)
    found = collect(store)
    (store / 'BENCHMARKS.md').write_text(markdown(found, keep))
    (store / 'summary.svg').write_text(svg(found))
    (store / 'summary.json').write_text(json.dumps(summary_json(found, keep), indent=1, ensure_ascii=False) + '\n')
    return found


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    rec = commands.add_parser('record')
    rec.add_argument('results')
    rec.add_argument('--kind', required=True, choices=KINDS)
    rec.add_argument('--runner', default='', help="the runner's label, recorded with the round")
    rec.add_argument('--run-url', default='', help='the CI run that measured it')
    rec.add_argument('--out', required=True)
    upd = commands.add_parser('update')
    upd.add_argument('--store', required=True)
    upd.add_argument('--keep', type=int, default=KEEP)
    upd.add_argument('inputs', nargs='*')
    ren = commands.add_parser('render')
    ren.add_argument('--store', required=True)
    ren.add_argument('--keep', type=int, default=KEEP)
    args = parser.parse_args(argv)
    if args.command == 'record':
        rounds = record(json.loads(Path(args.results).read_text()), args.kind, args.runner, args.run_url)
        for path in write_rounds(rounds, args.out):
            print(f'matrix: wrote {path}')
        if not rounds:
            print('matrix: no vmia results in that file', file=sys.stderr)
            return 1
        return 0
    if args.command == 'update':
        Path(args.store).mkdir(parents=True, exist_ok=True)
        added = add(args.store, args.inputs)
        removed = prune(args.store, args.keep)
        found = render(args.store, args.keep)
        print(f'matrix: added {added} rounds, removed {len(removed)}; {len(found)} series')
        return 0
    render(args.store, args.keep)
    return 0


if __name__ == '__main__':
    sys.exit(main())
