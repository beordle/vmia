#!/usr/bin/env python3
"""Builds the wisp.me homepage (website/README.md) into OUT_DIR.

    python3 website/build.py OUT_DIR [--version TAG] [--summary FILE]

Copies website/src/ and fills its @@NAME@@ fields: the version badge from TAG (the newest published
release, which .github/workflows/website.yml reads from GitHub; none: "alpha" and a link to
CHANGELOG.md), and the performance section from FILE, the nightly matrix's summary.json (the
perf-data branch; default: website/perf.json, a copy kept in the repository so that a build needs
no network). Every number on the page comes out of that file; a field left unfilled, or a file
without the series the page names, fails the build.
"""
import argparse
import json
import pathlib
import re
import shutil
import sys

REPO = 'https://github.com/beordle/vmia'
HERE = pathlib.Path(__file__).resolve().parent
TAG = re.compile(r'^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$')


def span(values, digits):
    """'LOW–HIGH' of the values, or one number when they round to the same."""
    low, high = f'{min(values):.{digits}f}', f'{max(values):.{digits}f}'
    return low if low == high else f'{low}–{high}'


def perf_fields(summary):
    series = summary.get('series') or {}
    native = [s for s in series.values() if s['meta'].get('platform') == 'linux' and s['meta'].get('arch') == 'x86_64']
    wasm = [s for s in series.values() if s['meta'].get('platform', '').startswith('wasm')]
    if not native or not wasm:
        raise ValueError('the summary has no Linux x86-64 or no WebAssembly series')

    def medians(group, pick):
        found = [case['median'] for s in group for name, case in s['cases'].items()
                 if pick(name) and case.get('n', 0) > 0 and not case.get('failed')]
        if not found:
            raise ValueError('the summary has no result for a case the page shows')
        return found

    cpu = lambda name: name.startswith('cpu.')  # noqa: E731
    cpus = sorted({re.sub(r'\s+\d+-Core Processor$', '', s['meta']['cpu']) for s in native})
    rounds = [s['rounds'] for s in series.values()]
    return {
        'CPU_X86': span(medians(native, cpu), 2),
        'X86_CPUS': ' · '.join(cpus),
        'PAGE_FAULT': span(medians(native, lambda n: n == 'mem.page-fault'), 2),
        'FORK_EXEC': span(medians(native, lambda n: n == 'proc.fork-exec'), 1),
        'WASM_CPU': span(medians(wasm, cpu), 1),
        'ROUNDS': str(min(rounds)) if min(rounds) == max(rounds) else f'{min(rounds)}–{max(rounds)}',
        'PERF_DATE': max(s['meta']['date'] for s in series.values())[:10],
    }


def badge_fields(version):
    if not version:
        return {'BADGE_LABEL': 'alpha', 'BADGE_HREF': f'{REPO}/blob/main/CHANGELOG.md'}
    if not TAG.match(version):
        raise ValueError(f'not a release tag: {version}')
    return {'BADGE_LABEL': version, 'BADGE_HREF': f'{REPO}/releases/tag/{version}'}


def build(out, version='', summary_path=HERE / 'perf.json'):
    summary = json.loads(pathlib.Path(summary_path).read_text(encoding='utf-8'))
    fields = {**badge_fields(version), **perf_fields(summary)}
    out = pathlib.Path(out)
    if out.exists():
        shutil.rmtree(out)
    shutil.copytree(HERE / 'src', out)
    for page in sorted(out.rglob('*.html')):
        text = page.read_text(encoding='utf-8')
        for name, value in fields.items():
            text = text.replace(f'@@{name}@@', value)
        left = sorted(set(re.findall(r'@@[A-Z0-9_]+@@', text)))
        if left:
            raise ValueError(f'{page.relative_to(out)}: unfilled {", ".join(left)}')
        page.write_text(text, encoding='utf-8')
    return fields


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('out')
    parser.add_argument('--version', default='')
    parser.add_argument('--summary', default=str(HERE / 'perf.json'))
    args = parser.parse_args()
    try:
        fields = build(args.out, args.version, args.summary)
    except (OSError, ValueError, KeyError) as error:
        print(f'website: {error}', file=sys.stderr)
        return 1
    print(f"website: {args.out} ({fields['BADGE_LABEL']}; CPU x86-64 {fields['CPU_X86']}x, "
          f"fork+exec {fields['FORK_EXEC']}x, matrix of {fields['PERF_DATE']})")
    return 0


if __name__ == '__main__':
    sys.exit(main())
