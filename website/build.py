#!/usr/bin/env python3
"""Builds the wisp.me homepage (website/README.md) into OUT_DIR.

    python3 website/build.py OUT_DIR [--version TAG] [--summary FILE]

Copies website/src/ and fills its @@NAME@@ fields: the version badge from TAG (the newest published
release, which .github/workflows/website.yml reads from GitHub; none: "alpha" and a link to
CHANGELOG.md), and the performance section from FILE, the nightly matrix's summary.json (the
perf-data branch; default: website/perf.json, a copy kept in the repository so that a build needs
no network). Every number on the page comes out of that file; a field left unfilled, or a file
without the series the page names, fails the build.

Three fields are drawn here, per language: the five-way performance bars (FIVE_WAYS: the summary's
"five_ways" object, else website/five-ways.json, whose ratios are null and show as "measuring"),
and the migration table and graph (MIGRATION, MIGRATION_GRAPH: tests/migrate/MATRIX.json, the file
the tests own, so the page cannot say more than they show).
"""
import argparse
import html
import json
import math
import pathlib
import re
import shutil
import sys

REPO = 'https://github.com/beordle/vmia'
HERE = pathlib.Path(__file__).resolve().parent
MATRIX = HERE.parent / 'tests' / 'migrate' / 'MATRIX.json'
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


# The five ways, in the order the page shows them (website/five-ways.json says where the numbers
# come from). Words per language; the numbers are the summary's.
WAYS = [
    ('native', 'Native build', '原生构建', 'the reference', '基准'),
    ('vmia-elf', 'vmia: the unmodified Linux binary, desktop host', 'vmia：未改动的 Linux 程序，桌面宿主', '', ''),
    ('vmia-wasm32', 'vmia: a wasm32 build, in a browser', 'vmia：wasm32 构建，在浏览器里', '', ''),
    ('wasmtime', 'Plain WebAssembly: a WASI build in Wasmtime', '普通 WebAssembly：WASI 构建，Wasmtime', '', ''),
    ('vmia-x86-wasm', 'vmia: x86-64 emulated, in a browser', 'vmia：在浏览器里模拟 x86-64', '', ''),
]
WORDS = {
    'en': {'measuring': 'measuring', 'perf_title': 'Time relative to native, five ways',
           'perf_desc': 'Horizontal bars on a logarithmic scale; 1× is the native build.',
           'saved': 'saved on ↓ · resumed on →', 'graph_title': 'Where a snapshot has been resumed',
           'graph_desc': 'Hosts as boxes; an arrow from the host that saved a snapshot to the one that resumed it. '
                         'Solid green: verified in CI; solid gray: by hand; dashed amber: known issue; no arrow: not done. '
                         'A ring on a box: resumed on the same kind of host.',
           'same': 'same host', 'same_kind': 'resumed on the same kind of host', 'notes': 'What shows each cell',
           'ci': 'CI', 'hand': 'by hand', 'issue': 'issue', 'none': '—'},
    'zh': {'measuring': '测量中', 'perf_title': '相对原生的耗时：五种方式',
           'perf_desc': '对数刻度的横条；1× 为原生构建。',
           'saved': '在 ↓ 保存 · 在 → 恢复', 'graph_title': '快照在哪里恢复过',
           'graph_desc': '方框是宿主；箭头从保存快照的宿主指向恢复它的宿主。绿色实线：CI 验证；灰色实线：手动验证；'
                         '琥珀色虚线：已知问题；没有箭头：未做。方框上的环：在同类宿主上恢复。',
           'same': '同一宿主', 'same_kind': '在同类宿主上恢复', 'notes': '每一格的依据',
           'ci': 'CI', 'hand': '手动', 'issue': '问题', 'none': '—'},
}


def esc(text):
    return html.escape(str(text), quote=True)


def five_ways(summary, stand_in_path=HERE / 'five-ways.json'):
    """The summary's five_ways, else the stand-in; checked either way."""
    data = summary.get('five_ways') or json.loads(pathlib.Path(stand_in_path).read_text(encoding='utf-8'))
    ways = data.get('ways') or {}
    for key, *_ in WAYS:
        if key not in ways:
            raise ValueError(f'five_ways has no {key}')
        value = ways[key]
        if value is not None and (not isinstance(value, (int, float)) or value <= 0):
            raise ValueError(f'five_ways: {key} is not a ratio: {value!r}')
    return data


def five_ways_svg(data, lang):
    words = WORDS[lang]
    ways = data['ways']
    known = [v for v in ways.values() if v is not None]
    top = 10 ** max(1, math.ceil(math.log10(max(known + [1.0])) + 1e-9))
    width, bar_w, row = 360, 270, 46
    height = row * len(WAYS) + 26
    out = [f'<svg class="chart" viewBox="0 0 {width} {height}" role="img" aria-labelledby="perf5-t perf5-d">',
           f'<title id="perf5-t">{esc(words["perf_title"])}</title><desc id="perf5-d">{esc(words["perf_desc"])}</desc>']
    # Grid lines at each power of ten.
    decade = 1
    while decade <= top:
        x = bar_w * math.log10(decade) / math.log10(top)
        out.append(f'<line class="grid" x1="{x + 0.5:.1f}" y1="10" x2="{x + 0.5:.1f}" y2="{height - 18}"/>')
        anchor = 'start' if decade == 1 else 'middle'
        out.append(f'<text class="tick" x="{x + 0.5:.1f}" y="{height - 4}" text-anchor="{anchor}">{decade}×</text>')
        decade *= 10
    for i, (key, en, zh, note_en, note_zh) in enumerate(WAYS):
        y = i * row + 4
        label = en if lang == 'en' else zh
        out.append(f'<text class="label" x="0" y="{y + 12}">{esc(label)}</text>')
        value = ways[key]
        if value is None:
            out.append(f'<rect class="bar measuring" x="0.5" y="{y + 19}" width="{bar_w}" height="14" rx="3"/>')
            out.append(f'<text class="value dim" x="8" y="{y + 30}">{esc(words["measuring"])}</text>')
        else:
            w = max(3.0, bar_w * math.log10(value) / math.log10(top)) if value > 1 else 3.0
            out.append(f'<rect class="bar{" ref" if key == "native" else ""}" x="0.5" y="{y + 19}" width="{w:.1f}" height="14" rx="3"/>')
            note = note_en if lang == 'en' else note_zh
            text = f'{value:.2g}×' if value < 10 else f'{value:.0f}×'
            out.append(f'<text class="value" x="{w + 6:.1f}" y="{y + 30}">{esc(text)}{(" · " + esc(note)) if note else ""}</text>')
    out.append('</svg>')
    return ''.join(out)


def five_ways_fields(summary):
    data = five_ways(summary)
    measuring = [key for key, *_ in WAYS if data['ways'][key] is None]
    about = {
        'en': (f'{esc(data["workload"])} on {esc(data["machine"])}, {esc(str(data["date"])[:10])}' if not measuring
               else 'The bars fill in as the nightly matrix measures each way; until then they say “measuring”.'),
        'zh': (f'{esc(data["workload"])}，{esc(data["machine"])}，{esc(str(data["date"])[:10])}' if not measuring
               else '每种方式由夜间矩阵测出后，横条才会填上；之前标“测量中”。'),
    }
    return {lang: {'FIVE_WAYS': five_ways_svg(data, lang), 'FIVE_WAYS_ABOUT': about[lang]} for lang in ('en', 'zh')}


def matrix_cells(matrix):
    return {(cell['from'], cell['to']): cell for cell in matrix['cells']}


def migration_tables(matrix, lang):
    words = WORDS[lang]
    cells = matrix_cells(matrix)
    hosts = matrix['hosts']
    out, notes = [], []
    for group in matrix['groups']:
        out.append(f'<div class="scroll" role="region" tabindex="0" aria-label="{esc(group[lang])}">'
                   f'<table class="matrix"><caption>{esc(group[lang])}</caption>')
        out.append(f'<thead><tr><th scope="col" class="corner">{esc(words["saved"])}</th>')
        for to in group['hosts']:
            out.append(f'<th scope="col"><abbr title="{esc(hosts[to][lang])}">{esc(hosts[to]["short"])}</abbr></th>')
        out.append('</tr></thead><tbody>')
        for source in group['hosts']:
            out.append(f'<tr><th scope="row">{esc(hosts[source][lang])}</th>')
            for to in group['hosts']:
                cell = cells.get((source, to))
                status = cell['status'] if cell else 'none'
                label = matrix['statuses'][status][lang]
                if status == 'none':
                    out.append(f'<td class="st-none"><span class="sr">{esc(label)}</span><span aria-hidden="true">—</span></td>')
                    continue
                notes.append((source, to, cell))
                n = len(notes)
                mark = {'ci': '✓', 'hand': '✓', 'issue': '!'}[status]
                out.append(f'<td class="st-{status}"><a href="#mig-{n}" aria-label="{esc(label)}, note {n}">'
                           f'<span aria-hidden="true">{mark} {esc(words[status])}</span><sup>{n}</sup></a></td>')
            out.append('</tr>')
        out.append('</tbody></table></div>')
    out.append(f'<details class="mig-more"><summary>{esc(words["notes"])} ({len(notes)})</summary><ol class="mig-notes">')
    for n, (source, to, cell) in enumerate(notes, 1):
        arrow = f'{hosts[source][lang]} → {hosts[to][lang]}' if source != to else f'{hosts[source][lang]} ({words["same"]})'
        status = matrix['statuses'][cell['status']][lang]
        link = f' <a href="{esc(cell["issue"])}">{"defect" if lang == "en" else "缺陷记录"}</a>' if cell.get('issue') else ''
        out.append(f'<li id="mig-{n}"><b>{esc(arrow)}</b> <span class="st-{cell["status"]}">{esc(status)}</span>: '
                   f'{esc(cell[lang])}.{link}</li>')
    out.append('</ol></details>')
    return ''.join(out)


# Where each host's box sits in the graph, per group (x, y of its centre), in a 360-wide drawing.
LAYOUT = {
    'x86-64': (300, {'linux-x86_64': (180, 54), 'windows-x64': (66, 136), 'wasm': (294, 136),
                     'macos-rosetta': (100, 250), 'macos-intel': (260, 250)}),
    'aarch64': (190, {'linux-aarch64': (70, 70), 'macos-arm64': (290, 70), 'wasm-aarch64': (180, 150)}),
    'wasm32': (100, {'wasm32': (180, 56)}),
}
BOX_W, BOX_H = 100, 30


def edge_end(x1, y1, x2, y2, pad=3):
    """Where the line from (x1, y1) to (x2, y2) leaves the box around (x2, y2), less PAD."""
    dx, dy = x2 - x1, y2 - y1
    t = min((BOX_W / 2 + pad) / abs(dx) if dx else math.inf, (BOX_H / 2 + pad) / abs(dy) if dy else math.inf)
    return x2 - dx * t, y2 - dy * t


def migration_graph(matrix, lang):
    words = WORDS[lang]
    cells = matrix_cells(matrix)
    hosts = matrix['hosts']
    height = sum(LAYOUT[g['id']][0] for g in matrix['groups']) + 40
    out = [f'<svg class="graph" viewBox="0 0 360 {height}" role="img" aria-labelledby="mig-t mig-d">',
           f'<title id="mig-t">{esc(words["graph_title"])}</title><desc id="mig-d">{esc(words["graph_desc"])}</desc><defs>']
    colors = {'ci': '#22c55e', 'hand': '#a1a1a1', 'issue': '#fbbf24'}
    for status, color in colors.items():
        out.append(f'<marker id="arrow-{status}" viewBox="0 0 8 8" refX="7" refY="4" markerWidth="7" markerHeight="7" '
                   f'orient="auto-start-reverse"><path d="M0 0L8 4L0 8z" fill="{color}"/></marker>')
    out.append('</defs>')
    top = 0
    for group in matrix['groups']:
        size, places = LAYOUT[group['id']]
        if set(places) != set(group['hosts']):
            raise ValueError(f'the graph has no place for every host of {group["id"]}')
        out.append(f'<text class="group" x="0" y="{top + 14}">{esc(group[lang])}</text>')
        at = {h: (x, y + top) for h, (x, y) in places.items()}
        for (source, to), cell in sorted(cells.items()):
            if source not in at or source == to or cell['status'] == 'none':
                continue
            (x1, y1), (x2, y2) = at[source], at[to]
            length = math.hypot(x2 - x1, y2 - y1)
            # Two directions of a pair side by side: each shifted to its own left.
            ox, oy = -(y2 - y1) / length * 4, (x2 - x1) / length * 4
            sx, sy = edge_end(x2 + ox, y2 + oy, x1 + ox, y1 + oy)
            ex, ey = edge_end(x1 + ox, y1 + oy, x2 + ox, y2 + oy)
            out.append(f'<line class="e e-{cell["status"]}" x1="{sx:.1f}" y1="{sy:.1f}" x2="{ex:.1f}" y2="{ey:.1f}" '
                       f'marker-end="url(#arrow-{cell["status"]})"/>')
        for host, (x, y) in at.items():
            cell = cells.get((host, host))
            out.append(f'<rect class="node" x="{x - BOX_W / 2}" y="{y - BOX_H / 2}" width="{BOX_W}" height="{BOX_H}" rx="7"/>')
            out.append(f'<text class="node-t" x="{x}" y="{y + 4}" text-anchor="middle">{esc(hosts[host]["short"])}</text>')
            if cell and cell['status'] != 'none':
                out.append(f'<circle class="ring e-{cell["status"]}" cx="{x + BOX_W / 2}" cy="{y - BOX_H / 2}" r="6"/>')
        top += size
    # The legend: two columns of two.
    for i, status in enumerate(('ci', 'hand', 'issue', 'ring')):
        x, y = (i % 2) * 180, top + 14 + (i // 2) * 20
        if status == 'ring':
            out.append(f'<circle class="ring key e-ci" cx="{x + 11}" cy="{y}" r="6"/>'
                       f'<text class="legend" x="{x + 27}" y="{y + 4}">{esc(words["same_kind"])}</text>')
            continue
        out.append(f'<line class="e e-{status}" x1="{x}" y1="{y}" x2="{x + 22}" y2="{y}"/>'
                   f'<text class="legend" x="{x + 27}" y="{y + 4}">{esc(matrix["statuses"][status][lang])}</text>')
    out.append('</svg>')
    return ''.join(out)


def migration_fields(matrix_path=MATRIX):
    matrix = json.loads(pathlib.Path(matrix_path).read_text(encoding='utf-8'))
    return {lang: {'MIGRATION': migration_tables(matrix, lang), 'MIGRATION_GRAPH': migration_graph(matrix, lang)}
            for lang in ('en', 'zh')}


def badge_fields(version):
    if not version:
        return {'BADGE_LABEL': 'alpha', 'BADGE_HREF': f'{REPO}/blob/main/CHANGELOG.md'}
    if not TAG.match(version):
        raise ValueError(f'not a release tag: {version}')
    return {'BADGE_LABEL': version, 'BADGE_HREF': f'{REPO}/releases/tag/{version}'}


def build(out, version='', summary_path=HERE / 'perf.json', matrix_path=MATRIX):
    summary = json.loads(pathlib.Path(summary_path).read_text(encoding='utf-8'))
    fields = {**badge_fields(version), **perf_fields(summary)}
    per_lang = five_ways_fields(summary)
    for lang, more in migration_fields(matrix_path).items():
        per_lang[lang].update(more)
    out = pathlib.Path(out)
    if out.exists():
        shutil.rmtree(out)
    shutil.copytree(HERE / 'src', out)
    for page in sorted(out.rglob('*.html')):
        text = page.read_text(encoding='utf-8')
        lang = 'zh' if page.relative_to(out).parts[0] == 'zh' else 'en'
        for name, value in {**fields, **per_lang[lang]}.items():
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
