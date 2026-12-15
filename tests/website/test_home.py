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
VOID = {'meta', 'link', 'br', 'img', 'input', 'hr', 'source', 'wbr', 'path', 'rect', 'circle'}


class Page(html.parser.HTMLParser):
    """The links, ids, resources and code of a page; fails on a tag closed out of order."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.stack, self.errors, self.hrefs, self.ids, self.resources, self.code = [], [], [], [], [], []
        self.lang = None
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

    def handle_startendtag(self, tag, attrs):
        self.handle_starttag(tag, attrs)
        if tag not in VOID:
            self.stack.pop()

    def handle_endtag(self, tag):
        if tag in VOID:
            return
        if not self.stack or self.stack[-1] != tag:
            self.errors.append(f'</{tag}> closes <{self.stack[-1] if self.stack else "nothing"}>')
            return
        self.stack.pop()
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
                elif not href.startswith('/'):
                    self.assertRegex(href, r'^https://((play\.)?wisp\.me|github\.com)/')
            for resource in page.resources:
                self.assertTrue(resource.startswith('/site/'), resource)
                self.assertTrue((self.out / resource.lstrip('/')).is_file(), resource)
        css = (self.out / 'site' / 'home.css').read_text(encoding='utf-8')
        self.assertNotRegex(css, r'url\(|@import|https?:')
        self.assertIn('prefers-reduced-motion', css)

    def test_routes(self):
        home = jsonc(REPO / 'website' / 'wrangler.jsonc')
        mirror = jsonc(REPO / 'runtime' / 'embed' / 'web' / 'cloudflare' / 'downloads' / 'wrangler.jsonc')
        ours = {route['pattern'] for route in home['routes']}
        theirs = {route['pattern'] for route in mirror['routes']}
        self.assertIn('wisp.me/', ours)
        self.assertEqual(ours & theirs, set())
        self.assertTrue(all(p.startswith('wisp.me/downloads') for p in theirs), theirs)
        # Every top-level path of the build is routed here: /site/*, /zh/*, /index.html at /.
        for child in self.out.iterdir():
            if child.is_dir():
                self.assertIn(f'wisp.me/{child.name}/*', ours)
        self.assertEqual(home['assets']['directory'], './dist')


if __name__ == '__main__':
    unittest.main(verbosity=1)
