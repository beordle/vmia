#!/usr/bin/env python3
"""The wisp.me homepage's sources (website/), without a browser (check A).

    python3 tests/website/test_home.py

website/build.py fills every field of both languages, from website/perf.json and from a synthetic
summary, and refuses what it should (a tag that is not one, a summary without the series the page
names); both pages are well formed, carry the install commands README.md gives, the same links
(but the language switch) and the same sections, and load nothing from another site; every file
they name exists; the homepage's routes and the download mirror's do not overlap. Check H
(tests/website/home.mjs) loads the pages in a browser.
"""
import html.parser
import json
import pathlib
import re
import sys
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'website'))
import build  # noqa: E402

COMMANDS = ['curl -fsSL https://play.wisp.me/install.sh | sh', 'irm https://play.wisp.me/install.ps1 | iex',
            'npm install @vmia/runtime']
VOID = {'meta', 'link', 'br', 'img', 'input', 'hr', 'source', 'wbr', 'path', 'rect', 'circle', 'line'}
# The comparison's sources (section "compare"): each project's own documentation. A link off the
# project's sites goes to one of these, and only from the comparison's notes.
SOURCES = r'^https://(docs\.docker\.com|learn\.microsoft\.com|www\.virtualbox\.org|cheerpx\.io|emscripten\.org|docs\.wasmtime\.dev|man\.archlinux\.org|github\.com)/'
OURS = r'^https://((play\.)?wisp\.me|github\.com)/'


class Page(html.parser.HTMLParser):
    """The links, ids, resources and code of a page; fails on a tag closed out of order."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.stack, self.errors, self.hrefs, self.ids, self.resources, self.code = [], [], [], [], [], []
        self.lang = None
        self.sourced = []  # links made inside a comparison note (an element with an id cmp-N)
        self._ids = []
        self._in_code = 0
        self._text = []

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if tag == 'html':
            self.lang = attrs.get('lang')
        if 'id' in attrs:
            self.ids.append(attrs['id'])
        if tag == 'a' and 'href' in attrs:
            self.hrefs.append(attrs['href'])
            if any(i and re.match(r'^cmp-\d+$', i) for i in self._ids):
                self.sourced.append(attrs['href'])
        if tag in ('script', 'img') and 'src' in attrs:
            self.resources.append(attrs['src'])
        if tag == 'link' and attrs.get('rel') in ('stylesheet', 'icon'):
            self.resources.append(attrs['href'])
        if 'style' in attrs:
            self.errors.append(f'an inline style on <{tag}>: the content security policy refuses it')
        if tag == 'code':
            self._in_code += 1
            self._text = []
        if tag not in VOID:
            self.stack.append(tag)
            self._ids.append(attrs.get('id'))

    def handle_startendtag(self, tag, attrs):
        self.handle_starttag(tag, attrs)
        if tag not in VOID:
            self.stack.pop()
            self._ids.pop()

    def handle_endtag(self, tag):
        if tag in VOID:
            return
        if not self.stack or self.stack[-1] != tag:
            self.errors.append(f'</{tag}> closes <{self.stack[-1] if self.stack else "nothing"}>')
            return
        self.stack.pop()
        self._ids.pop()
        if tag == 'code':
            self._in_code -= 1
            self.code.append(''.join(self._text))

    def handle_data(self, data):
        if self._in_code:
            self._text.append(data)


def parse(path):
    page = Page()
    page.feed(path.read_text(encoding='utf-8'))
    page.close()
    return page


def jsonc(path):
    text = re.sub(r'^\s*//.*$', '', path.read_text(encoding='utf-8'), flags=re.M)
    return json.loads(text)


class Home(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.out = pathlib.Path(cls.tmp.name) / 'site'
        cls.fields = build.build(cls.out, 'v0.1.0-alpha.5')
        cls.en = parse(cls.out / 'index.html')
        cls.zh = parse(cls.out / 'zh' / 'index.html')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_well_formed(self):
        for page in (self.en, self.zh):
            self.assertEqual(page.errors, [])
            self.assertEqual(page.stack, [])
        self.assertEqual((self.en.lang, self.zh.lang), ('en', 'zh-Hans'))

    def test_fields_filled(self):
        for page in self.out.rglob('*.html'):
            self.assertNotIn('@@', page.read_text(encoding='utf-8'), page)
        self.assertIn('https://github.com/beordle/vmia/releases/tag/v0.1.0-alpha.5', self.en.hrefs)
        self.assertIn('https://github.com/beordle/vmia/releases/tag/v0.1.0-alpha.5', self.zh.hrefs)
        # website/perf.json: the round of 2026-12-14.
        self.assertEqual(self.fields['CPU_X86'], '1.05–1.59')
        self.assertEqual(self.fields['FORK_EXEC'], '11.6–19.2')
        self.assertEqual(self.fields['WASM_CPU'], '7.4–16.8')
        self.assertEqual(self.fields['X86_CPUS'], 'AMD EPYC 7763 · AMD EPYC 9754')

    def test_no_release_yet(self):
        with tempfile.TemporaryDirectory() as tmp:
            fields = build.build(pathlib.Path(tmp) / 'site', '')
        self.assertEqual(fields['BADGE_LABEL'], 'alpha')
        self.assertTrue(fields['BADGE_HREF'].endswith('/CHANGELOG.md'))

    def test_refusals(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(ValueError):
                build.build(pathlib.Path(tmp) / 'a', 'main; rm -rf /')
            summary = pathlib.Path(tmp) / 'summary.json'
            summary.write_text(json.dumps({'series': {}}))
            with self.assertRaises(ValueError):
                build.build(pathlib.Path(tmp) / 'b', '', summary)

    def test_synthetic_summary(self):
        def series(platform, arch, cpu, cases, rounds=3):
            return {'meta': {'platform': platform, 'arch': arch, 'cpu': cpu, 'date': '2027-01-02T03:04:05Z'},
                    'rounds': rounds, 'cases': {name: {'n': rounds, 'median': value} for name, value in cases.items()}}
        cases = {'cpu.fib': 1.2, 'cpu.jcc': 1.2, 'mem.page-fault': 1.0, 'proc.fork-exec': 15.0}
        summary = {'series': {'a': series('linux', 'x86_64', 'Some CPU 8-Core Processor', cases),
                              'b': series('linux', 'aarch64', 'Other', {**cases, 'cpu.fib': 9.0}),
                              'w': series('wasm-node', 'x86_64', 'Some CPU', {'cpu.fib': 8.0, 'cpu.jcc': 12.0}, 2)}}
        fields = build.perf_fields(summary)
        self.assertEqual(fields['CPU_X86'], '1.20')
        self.assertEqual(fields['WASM_CPU'], '8.0–12.0')
        self.assertEqual(fields['X86_CPUS'], 'Some CPU')
        self.assertEqual(fields['ROUNDS'], '2–3')
        self.assertEqual(fields['PERF_DATE'], '2027-01-02')

    def test_sections(self):
        for page in (self.en, self.zh):
            for section in ('inside', 'how', 'migrate', 'install', 'speed', 'compare', 'what'):
                self.assertIn(section, page.ids)
        for name in ('index.html', 'zh/index.html'):
            text = (self.out / name).read_text(encoding='utf-8')
            # Every diagram says what it shows to a screen reader.
            for svg in re.findall(r'<svg class="(?:arch|chart|graph)"[^>]*>.*?</svg>', text, re.S):
                self.assertRegex(svg, r'<title id="[^"]+">[^<]+</title><desc id="[^"]+">[^<]+</desc>|<title id="[^"]+">[^<]+</title>\s*<desc id="[^"]+">')
            self.assertEqual(len(re.findall(r'<svg class="(arch|chart|graph)"', text)), 3, name)

    def test_five_ways_stand_in(self):
        # website/five-ways.json holds no numbers: every way but the native reference is "measuring".
        stand_in = json.loads((REPO / 'website' / 'five-ways.json').read_text(encoding='utf-8'))
        self.assertEqual(stand_in['ways']['native'], 1.0)
        self.assertTrue(all(v is None for k, v in stand_in['ways'].items() if k != 'native'))
        en = (self.out / 'index.html').read_text(encoding='utf-8')
        zh = (self.out / 'zh' / 'index.html').read_text(encoding='utf-8')
        self.assertEqual(en.count('>measuring</text>'), 4)
        self.assertEqual(zh.count('>测量中</text>'), 4)

    def test_five_ways_from_summary(self):
        summary = json.loads((REPO / 'website' / 'perf.json').read_text(encoding='utf-8'))
        summary['five_ways'] = {'workload': 'zstd -d', 'machine': 'AMD EPYC 9754', 'date': '2027-01-02T00:00:00Z',
                                'ways': {'native': 1.0, 'vmia-elf': 1.3, 'vmia-wasm32': 1.6, 'wasmtime': 1.5,
                                         'vmia-x86-wasm': 14.0}}
        fields = build.five_ways_fields(summary)
        self.assertNotIn('measuring', fields['en']['FIVE_WAYS'])
        for text in ('1.3×', '1.6×', '1.5×', '14×', '100×'):
            self.assertIn(text, fields['en']['FIVE_WAYS'])
        self.assertIn('zstd -d on AMD EPYC 9754, 2027-01-02', fields['en']['FIVE_WAYS_ABOUT'])
        summary['five_ways']['ways']['wasmtime'] = None
        self.assertEqual(build.five_ways_fields(summary)['en']['FIVE_WAYS'].count('>measuring<'), 1)
        for bad in ({'native': 1.0}, {**summary['five_ways']['ways'], 'wasmtime': -2}):
            summary['five_ways']['ways'] = bad
            with self.assertRaises(ValueError):
                build.five_ways_fields(summary)

    def test_migration_from_matrix(self):
        matrix = json.loads(build.MATRIX.read_text(encoding='utf-8'))
        drawn = [c for c in matrix['cells'] if c['status'] != 'none']
        between = [c for c in drawn if c['from'] != c['to']]
        en = (self.out / 'index.html').read_text(encoding='utf-8')
        # One arrow per cell between two hosts, one ring per cell of a host with itself, one note each.
        self.assertEqual(len(re.findall(r'<line class="e e-\w+" [^>]*marker-end=', en)), len(between))
        self.assertEqual(len(re.findall(r'<circle class="ring e-\w+"', en)), len(drawn) - len(between))
        self.assertEqual(len(re.findall(r'<li id="mig-\d+">', en)), len(drawn))
        for status in ('ci', 'hand', 'issue'):
            self.assertEqual(en.count(f'<td class="st-{status}">'), sum(c['status'] == status for c in drawn))
        cells = sum(len(g['hosts']) ** 2 for g in matrix['groups'])
        self.assertEqual(len(re.findall(r'<td class="st-', en)), cells)
        # A matrix whose cell names a status the page does not draw fails the build.
        with tempfile.TemporaryDirectory() as tmp:
            broken = dict(matrix, groups=matrix['groups'] + [{'id': 'riscv', 'en': 'x', 'zh': 'x', 'hosts': ['wasm32']}])
            path = pathlib.Path(tmp) / 'm.json'
            path.write_text(json.dumps(broken))
            with self.assertRaises((ValueError, KeyError)):
                build.build(pathlib.Path(tmp) / 'site', '', matrix_path=path)

    def test_commands_match_readme(self):
        readmes = [(REPO / name).read_text(encoding='utf-8') for name in ('README.md', 'README.zh-CN.md')]
        for command in COMMANDS:
            for readme in readmes:
                self.assertTrue(command in readme or command.replace('|', '\\|') in readme, command)
            self.assertIn(command, self.en.code)
            self.assertIn(command, self.zh.code)
            self.assertIn(f'data-copy="{command}"', (self.out / 'index.html').read_text(encoding='utf-8'))

    def test_languages_agree(self):
        switch = {'/', '/zh/'}
        self.assertEqual([h for h in self.en.hrefs if h not in switch], [h for h in self.zh.hrefs if h not in switch])
        self.assertEqual(self.en.ids, self.zh.ids)
        self.assertIn('/zh/', self.en.hrefs)
        self.assertIn('/', self.zh.hrefs)
        for page in (self.en, self.zh):
            for href in ('https://play.wisp.me/', '#install', 'https://wisp.me/downloads/',
                         'https://github.com/beordle/vmia', 'https://github.com/beordle/vmia/releases'):
                self.assertIn(href, page.hrefs)

    def test_links_and_resources(self):
        for page in (self.en, self.zh):
            for href in page.hrefs:
                if href.startswith('#'):
                    self.assertIn(href[1:], page.ids)
                elif not href.startswith('/') and not re.match(OURS, href):
                    self.assertRegex(href, SOURCES)
                    self.assertIn(href, page.sourced, f'{href}: a source is linked from a comparison note only')
            for resource in page.resources:
                self.assertTrue(resource.startswith('/site/'), resource)
                self.assertTrue((self.out / resource.lstrip('/')).is_file(), resource)
        css = (self.out / 'site' / 'home.css').read_text(encoding='utf-8')
        self.assertNotRegex(css, r'url\(|@import|https?:')
        self.assertIn('prefers-reduced-motion', css)

    def test_routes(self):
        home = jsonc(REPO / 'website' / 'wrangler.jsonc')
        mirror = jsonc(REPO / 'runtime' / 'embed' / 'web' / 'cloudflare' / 'downloads' / 'wrangler.jsonc')
        # The homepage is wisp.me's custom domain: every path of the apex is its own, but the
        # mirror's routes (/downloads, /downloads/*), which are matched before a custom domain.
        self.assertEqual(home['routes'], [{'pattern': 'wisp.me', 'custom_domain': True}])
        theirs = {route['pattern'] for route in mirror['routes']}
        self.assertTrue(theirs, 'the mirror keeps its routes')
        self.assertTrue(all(p.startswith('wisp.me/downloads') for p in theirs), theirs)
        # No page of the build hides under the mirror's paths.
        self.assertFalse((self.out / 'downloads').exists())
        self.assertEqual(home['assets']['directory'], './dist')


if __name__ == '__main__':
    unittest.main(verbosity=1)
