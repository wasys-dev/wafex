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


if __name__ == '__main__':
    lane = os.environ['LANE']
    base = os.environ['BASE']
    paths = []
    if not lane:
        paths = os.fsdecode(subprocess.check_output(
            ['git', 'diff', '--no-renames', '--name-only', '-z', base, 'HEAD', '--'])).strip('\0').split('\0')
    required, snapshot = select(lane, paths)
    with open(os.environ['GITHUB_OUTPUT'], 'a') as output:
        print('required=' + json.dumps(required), file=output)
        print('snapshot=' + json.dumps(snapshot), file=output)
        print('suites=' + json.dumps([lane] if lane in SUITES else SUITES), file=output)
    print('Required:', required, 'snapshot:', snapshot)
