"""Regression coverage for the statistics history and provenance rules."""

from pathlib import Path
import tempfile
import unittest

from baseline import read_lane, record_report, render


class BaselineHistory(unittest.TestCase):
    platform = 'linux-native-x86_64'
    clean = '1234567890abcdef1234567890abcdef12345678'

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)

    def record(self, timestamp, commit, *statuses):
        report = {'finished_at': timestamp, 'commit': commit,
                  'results': [{'case': 'loader.static-pie-x86-64', 'result': status} for status in statuses]}
        record_report(self.directory, self.platform, report)

    def test_latest_failure_keeps_previous_passing_time_and_sha(self):
        self.record('2026-01-01T09:00:00+00:00', self.clean, 'PASS')
        self.record('2026-01-02T09:00:00+00:00', '-', 'PASS', 'FAIL')
        self.record('2025-12-31T09:00:00+00:00', '-', 'PASS')
        lane = read_lane(self.directory, self.platform)
        self.assertEqual(lane['checks']['loader.static-pie']['result'], 'FAIL')
        self.assertEqual(lane['last_pass']['commit'], self.clean)
        self.assertIn(f'| 2026-01-01T09:00:00+00:00 | `{self.clean}` | Linux x86-64 对照 | 0 | 1 |',
                      render(self.directory))

    def test_dirty_pass_has_time_and_dash(self):
        self.record('2026-01-01T09:00:00+00:00', self.clean, 'PASS')
        self.record('2026-01-02T09:00:00+00:00', '-', 'PASS')
        self.assertIn('| 2026-01-02T09:00:00+00:00 | - | Linux x86-64 对照 | 1 | 0 |', render(self.directory))

    def test_legacy_pass_does_not_supply_provenance(self):
        record_report(self.directory, self.platform, {'results': [{'case': 'loader.static-pie', 'result': 'PASS'}]})
        self.assertIn('| - | - | Linux x86-64 对照 | 1 | 0 |', render(self.directory))

    def test_macos_host_boundary_combines_both_checks_in_the_batch(self):
        platform = 'macos-arm64'
        results = [{'case': 'isolation.raw-open', 'result': 'PASS'},
                   {'case': 'isolation.inherited-fd', 'result': 'FAIL'}]
        report = {'finished_at': '2026-01-01T09:00:00+00:00', 'results': results}
        record_report(self.directory, platform, report)
        lane = read_lane(self.directory, platform)
        self.assertEqual(lane['checks']['isolation.host-boundary']['result'], 'FAIL')
        self.assertIsNone(lane['last_pass'])

        results[1]['result'] = 'PASS'
        record_report(self.directory, platform, report)
        lane = read_lane(self.directory, platform)
        self.assertEqual(lane['checks']['isolation.host-boundary']['result'], 'PASS')
        self.assertEqual(lane['last_pass']['checks'], 1)

    def test_desktop_dns_results_keep_worker_and_crossover_lanes_separate(self):
        for platform in ('linux-worker-aarch64', 'macos-arm64', 'windows-crossover'):
            record_report(self.directory, platform, {'platform': platform, 'results': [
                {'case': 'net.dns-cache', 'result': 'PASS'},
            ]})
        self.assertIn('| 实例 DNS 缓存 | - | - | - | 通过 | 通过 | - | 通过 | - | - |', render(self.directory))


if __name__ == '__main__':
    unittest.main()
