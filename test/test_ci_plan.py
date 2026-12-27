# SPDX-License-Identifier: MIT
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'scripts' / 'ci-plan.py'


def git(repo, *args):
    return subprocess.run(['git', *args], cwd=repo, check=True, text=True,
                          stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE).stdout.strip()


class CiPlanTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='ci-plan-')
        self.repo = Path(self.temp.name) / 'repo'
        self.repo.mkdir()
        git(self.repo, 'init', '-q', '-b', 'main')
        git(self.repo, 'config', 'user.name', 'CI plan test')
        git(self.repo, 'config', 'user.email', 'ci-plan@example.invalid')

        (self.repo / 'README.md').write_text('base\n')
        git(self.repo, 'add', 'README.md')
        git(self.repo, 'commit', '-qm', 'base')
        self.base = git(self.repo, 'rev-parse', 'HEAD')

        git(self.repo, 'switch', '-qc', 'pr-head')
        changed = self.repo / 'test' / 'remote-units' / 'plan-change.c'
        changed.parent.mkdir(parents=True)
        changed.write_text('int plan_change;\n')
        git(self.repo, 'add', 'test/remote-units/plan-change.c')
        git(self.repo, 'commit', '-qm', 'PR change')
        self.pr_head = git(self.repo, 'rev-parse', 'HEAD')

        git(self.repo, 'switch', '-q', 'main')
        git(self.repo, 'merge', '-q', '--no-ff', '-m', 'synthetic PR merge',
            'pr-head')
        self.merge = git(self.repo, 'rev-parse', 'HEAD')

        git(self.repo, 'switch', '-q', '--detach', self.base)
        (self.repo / 'advanced-base.txt').write_text('main advanced\n')
        git(self.repo, 'add', 'advanced-base.txt')
        git(self.repo, 'commit', '-qm', 'base advanced after merge checkout')
        self.advanced_base = git(self.repo, 'rev-parse', 'HEAD')
        git(self.repo, 'switch', '-q', '--detach', self.merge)

    def tearDown(self):
        self.temp.cleanup()

    def run_plan(self, repo, event_base, expected_head=None,
                 event_name='pull_request'):
        with tempfile.TemporaryDirectory(prefix='ci-plan-output-') as output_dir:
            output = Path(output_dir) / 'github-output'
            env = os.environ.copy()
            env.update({
                'EVENT_NAME': event_name,
                'BASE': event_base,
                'EXPECTED_HEAD': expected_head or self.pr_head,
                'LANE': '',
                'GITHUB_OUTPUT': str(output),
            })
            result = subprocess.run(['python3', str(SCRIPT)], cwd=repo, env=env,
                                    check=True, text=True,
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE)
            values = {}
            for line in output.read_text().splitlines():
                key, value = line.split('=', 1)
                values[key] = value
            return result.stdout, values

    def test_normal_merge_uses_first_parent_and_pr_head(self):
        stdout, values = self.run_plan(self.repo, self.base)
        self.assertEqual(json.loads(values['required']), ['units'])
        self.assertEqual(values['snapshot'], 'false')
        self.assertEqual(values['base'], self.base)
        self.assertEqual(values['fallback'], '')
        self.assertIn(f'base: {self.base}', stdout)

    def test_advanced_event_base_does_not_replace_checked_out_merge_parent(self):
        stdout, values = self.run_plan(self.repo, self.advanced_base)
        self.assertEqual(json.loads(values['required']), ['units'])
        self.assertEqual(values['snapshot'], 'false')
        self.assertEqual(values['base'], self.base)
        self.assertNotEqual(values['base'], self.advanced_base)
        self.assertIn(f'base: {self.base}', stdout)

    def test_missing_shallow_merge_parent_falls_back_to_all_jobs(self):
        shallow = Path(self.temp.name) / 'shallow'
        subprocess.run(['git', 'clone', '-q', '--depth=1', '--branch', 'main',
                        self.repo.as_uri(), str(shallow)], check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        _stdout, values = self.run_plan(shallow, self.advanced_base)
        self.assertEqual(json.loads(values['required']), [
            'units', 'memory', 'host-and-v8', 'build-wasm64', 'build-wasm64-gui'])
        self.assertEqual(values['snapshot'], 'true')
        self.assertEqual(values['base'], 'unknown')
        self.assertEqual(values['fallback'], 'pr-merge-diff-unavailable')

    def test_unexpected_second_parent_falls_back_to_all_jobs(self):
        _stdout, values = self.run_plan(
            self.repo, self.base, expected_head=self.advanced_base)
        self.assertEqual(json.loads(values['required']), [
            'units', 'memory', 'host-and-v8', 'build-wasm64', 'build-wasm64-gui'])
        self.assertEqual(values['snapshot'], 'true')
        self.assertEqual(values['base'], 'unknown')
        self.assertEqual(values['fallback'], 'pr-merge-diff-unavailable')

    def test_explicit_lane_behavior_is_unchanged(self):
        with tempfile.TemporaryDirectory(prefix='ci-plan-output-') as output_dir:
            output = Path(output_dir) / 'github-output'
            env = os.environ.copy()
            env.update({
                'EVENT_NAME': 'pull_request',
                'BASE': self.advanced_base,
                'EXPECTED_HEAD': self.pr_head,
                'LANE': 'snapshot',
                'GITHUB_OUTPUT': str(output),
            })
            subprocess.run(['python3', str(SCRIPT)], cwd=self.repo, env=env,
                           check=True, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
            values = dict(line.split('=', 1) for line in output.read_text().splitlines())
        self.assertEqual(json.loads(values['required']), ['build-wasm64'])
        self.assertEqual(values['snapshot'], 'true')
        self.assertEqual(values['base'], '')

    def test_non_pr_change_base_diff_behavior_is_unchanged(self):
        _stdout, values = self.run_plan(
            self.repo, self.base, expected_head='', event_name='push')
        self.assertEqual(json.loads(values['required']), ['units'])
        self.assertEqual(values['snapshot'], 'false')
        self.assertEqual(values['base'], self.base)
        self.assertEqual(values['fallback'], '')


if __name__ == '__main__':
    unittest.main()
