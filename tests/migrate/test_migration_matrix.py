#!/usr/bin/env python3
"""tests/migrate/MATRIX.json against the tests it names (check A).

    python3 tests/migrate/test_migration_matrix.py

MATRIX.json says, for each pair of hosts, whether a snapshot taken on the first has been resumed on
the second in CI, by hand, with a known issue, or not at all; the homepage draws its migration
table and graph from it (website/build.py). This keeps it from drifting from the tests: every
cell names hosts of one group, once; every "ci", "hand" and "issue" cell names evidence, files
that exist and hold each quoted line, and a workflow job that exists, with the lines inside that
job's own block; an "issue" cell links its defect. A test moved or renamed fails here until the
matrix says where it went.
"""
import json
import pathlib
import re
import unittest

REPO = pathlib.Path(__file__).resolve().parents[2]
MATRIX = REPO / 'tests' / 'migrate' / 'MATRIX.json'
STATUSES = {'ci', 'hand', 'issue', 'none'}


def job_block(text, job):
    """The lines of a workflow's job: from `  JOB:` to the next job at the same indent."""
    lines = text.splitlines()
    start = next((i for i, line in enumerate(lines) if line == f'  {job}:'), None)
    if start is None:
        return None
    end = next((i for i in range(start + 1, len(lines)) if re.match(r'^  [A-Za-z0-9_-]+:\s*$', lines[i])), len(lines))
    return '\n'.join(lines[start:end])


def load():
    return json.loads(MATRIX.read_text(encoding='utf-8'))


class Matrix(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.matrix = load()

    def test_groups_and_hosts(self):
        hosts = self.matrix['hosts']
        grouped = [h for group in self.matrix['groups'] for h in group['hosts']]
        self.assertEqual(sorted(grouped), sorted(hosts), 'every host is in exactly one group')
        self.assertEqual(len(grouped), len(set(grouped)))
        for name, host in hosts.items():
            for key in ('en', 'zh', 'short'):
                self.assertTrue(host.get(key), f'{name}: no {key}')
        self.assertEqual(set(self.matrix['statuses']), STATUSES)

    def test_cells(self):
        group_of = {h: g['id'] for g in self.matrix['groups'] for h in g['hosts']}
        seen = set()
        for cell in self.matrix['cells']:
            pair = (cell['from'], cell['to'])
            with self.subTest(pair=pair):
                self.assertNotIn(pair, seen, 'listed twice')
                seen.add(pair)
                self.assertIn(cell['status'], STATUSES)
                self.assertEqual(group_of[cell['from']], group_of[cell['to']],
                                 'a snapshot keeps its guest architecture: hosts of different groups')
                self.assertTrue(cell.get('en') and cell.get('zh'), 'say what shows it, in both languages')
                if cell['status'] != 'none':
                    self.assertTrue(cell.get('evidence'), 'a cell that is not "none" names its evidence')
                if cell['status'] == 'issue':
                    self.assertRegex(cell.get('issue', ''), r'^https://github\.com/beordle/vmia/')

    def test_evidence_exists(self):
        for cell in self.matrix['cells']:
            for evidence in cell.get('evidence', []):
                path = REPO / evidence['file']
                with self.subTest(cell=(cell['from'], cell['to']), file=evidence['file']):
                    self.assertTrue(path.is_file(), f'{evidence["file"]} does not exist')
                    text = path.read_text(encoding='utf-8')
                    if 'job' in evidence:
                        block = job_block(text, evidence['job'])
                        self.assertIsNotNone(block, f'no job {evidence["job"]} in {evidence["file"]}')
                        text = block
                    for line in evidence['contains']:
                        self.assertIn(line, text, f'{evidence["file"]}{" job " + evidence["job"] if "job" in evidence else ""}')

    def test_ci_cells_name_ci(self):
        # A "ci" cell's evidence includes a workflow, or check_build.sh, which CI runs.
        for cell in self.matrix['cells']:
            if cell['status'] != 'ci':
                continue
            files = {e['file'] for e in cell['evidence']}
            with self.subTest(cell=(cell['from'], cell['to'])):
                self.assertTrue(any(f.startswith('.github/workflows/') or f == 'runtime/tools/check_build.sh' for f in files),
                                'a cell verified in CI names the workflow (or check_build.sh) that runs it')

    def test_job_block(self):
        text = 'jobs:\n  a:\n    run: x\n  b:\n    run: y\n'
        self.assertEqual(job_block(text, 'a'), '  a:\n    run: x')
        self.assertIsNone(job_block(text, 'c'))


if __name__ == '__main__':
    unittest.main(verbosity=1)
