# SPDX-License-Identifier: MIT
"""Compute CI jobs from the actual test merge, or from an explicit manual lane."""
import json
import os
import subprocess

JOBS = ['units', 'memory', 'host-and-v8', 'build-wasm64', 'build-wasm64-gui']
SUITES = ['spans', 'scalar', 'cir']


def select(lane, paths):
    if lane:
        lanes = {'host': ['host-and-v8'], 'memory': ['memory'], 'gui': ['build-wasm64-gui'],
                 'wasm64': ['build-wasm64'], 'snapshot': ['build-wasm64'],
                 'all': JOBS, 'units': ['units'], **{s: ['units'] for s in SUITES}}
        return lanes[lane], lane in ('all', 'snapshot')
    code = [p for p in paths if not (p.startswith(('docs/', '.github/ISSUE_TEMPLATE/'))
            or p.endswith('.md') or p == '.github/CODEOWNERS')]
    if not code:
        return [], False
    jobs = set()
    for p in code:
        if p.startswith('test/libc-memory/'):
            jobs.add('memory')
        elif p.startswith('test/remote-units/'):
            jobs.add('units')
        elif p.startswith(('Source/Interface/Core/', 'Source/Interface/IR/', 'CodeEmitter/',
                           'Source/Tools/SnapshotCompiler/', 'test/snapshot-', 'scripts/snapshot-ci/')):
            jobs.update(JOBS[:-1])
        else:
            jobs.update(JOBS)
    return [j for j in JOBS if j in jobs], 'build-wasm64' in jobs


def changed_paths(base, head='HEAD'):
    raw = subprocess.check_output(
        ['git', 'diff', '--no-renames', '--name-only', '-z', base, head, '--'])
    return [os.fsdecode(path) for path in raw.split(b'\0') if path]


def pull_request_merge_base(expected_head):
    fields = subprocess.check_output(
        ['git', 'rev-list', '--parents', '-n', '1', 'HEAD'], text=True).split()
    if len(fields) != 3:
        raise ValueError('checkout is not a two-parent merge commit')
    merge_commit, base, pr_head = fields

    checked_out = subprocess.check_output(
        ['git', 'rev-parse', '--verify', 'HEAD^{commit}'], text=True).strip()
    first_parent = subprocess.check_output(
        ['git', 'rev-parse', '--verify', 'HEAD^1^{commit}'], text=True).strip()
    second_parent = subprocess.check_output(
        ['git', 'rev-parse', '--verify', 'HEAD^2^{commit}'], text=True).strip()
    if (checked_out != merge_commit or first_parent != base or
            second_parent != pr_head or
            (expected_head and pr_head != expected_head.lower())):
        raise ValueError('checkout merge parents do not match the expected PR head')

    for parent in (base, pr_head):
        subprocess.check_call(
            ['git', 'cat-file', '-e', f'{parent}^{{commit}}'],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return merge_commit, base


def make_plan(lane, event_name, event_base, expected_head):
    if lane:
        required, snapshot = select(lane, [])
        return required, snapshot, '', ''

    if event_name == 'pull_request':
        try:
            merge_commit, actual_base = pull_request_merge_base(expected_head)
            paths = changed_paths(actual_base, merge_commit)
        except (OSError, subprocess.SubprocessError, ValueError):
            return JOBS[:], True, 'unknown', 'pr-merge-diff-unavailable'
        required, snapshot = select('', paths)
        return required, snapshot, actual_base, ''

    if not event_base:
        return JOBS[:], True, 'unknown', 'diff-base-unavailable'
    try:
        paths = changed_paths(event_base)
    except (OSError, subprocess.SubprocessError, ValueError):
        return JOBS[:], True, event_base, 'diff-base-unavailable'
    required, snapshot = select('', paths)
    return required, snapshot, event_base, ''


if __name__ == '__main__':
    lane = os.environ['LANE']
    required, snapshot, actual_base, fallback = make_plan(
        lane, os.environ.get('EVENT_NAME', ''), os.environ.get('BASE', ''),
        os.environ.get('EXPECTED_HEAD', ''))
    with open(os.environ['GITHUB_OUTPUT'], 'a') as output:
        print('required=' + json.dumps(required), file=output)
        print('snapshot=' + json.dumps(snapshot), file=output)
        print('suites=' + json.dumps([lane] if lane in SUITES else SUITES), file=output)
        print('base=' + actual_base, file=output)
        print('fallback=' + fallback, file=output)
    print('Required:', required, 'snapshot:', snapshot,
          'base:', actual_base or '(explicit lane)',
          'fallback:', fallback or 'none')
