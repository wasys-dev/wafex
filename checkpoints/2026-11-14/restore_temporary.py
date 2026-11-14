#!/usr/bin/env python3
"""Restore verified temporary files below a new destination, retaining /tmp hierarchy."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('destination', type=Path)
parser.add_argument('--prefix', default='/tmp/fex-wasm-local-source/')
args = parser.parse_args()
base = Path(__file__).resolve().parent
index = json.loads((base/'temporary-index.json').read_text())
selected = {path: record for path, record in index['files'].items()
            if path.startswith(args.prefix)}
targets = {}
for original, record in selected.items():
    relative = Path(original).relative_to('/tmp')
    if '..' in relative.parts:
        raise ValueError(original)
    destination = args.destination/relative
    if destination.exists() or destination.is_symlink():
        raise FileExistsError(destination)
    targets.setdefault(record['sha256'], []).append((destination, record['mode']))
process = subprocess.Popen(['zstd', '-dc', str(base/'temporary-inputs.tar.zst')], stdout=subprocess.PIPE)
restored = 0
with tarfile.open(fileobj=process.stdout, mode='r|') as tar:
    for member in tar:
        digest = member.name.removeprefix('objects/')
        if digest not in targets:
            continue
        data = tar.extractfile(member).read()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f'Invalid object {digest}')
        for destination, mode in targets[digest]:
            destination.parent.mkdir(parents=True, exist_ok=True)
            with destination.open('xb') as output:
                output.write(data)
            destination.chmod(mode)
            restored += 1
if process.wait() or restored != len(selected):
    raise RuntimeError('Incomplete restore')
print(f'Restored {restored} files')
