// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';

const [probeArgument, outputArgument] = process.argv.slice(2);
if (!probeArgument || !outputArgument) {
  console.error('usage: node test/vector-shift-vpmulhrsw.mjs <native WasmIRProbe> <output-directory>');
  process.exit(2);
}

const testDirectory = path.dirname(fileURLToPath(import.meta.url));
const probe = path.resolve(probeArgument);
const outputDirectory = path.resolve(outputArgument);
const elf = path.join(outputDirectory, 'elf-vpmulhrsw');
fs.mkdirSync(outputDirectory, { recursive: true });

const assembled = spawnSync(process.env.CC || 'cc', [
  '-nostdlib', '-static', '-no-pie', '-Wl,--build-id=none', '-o', elf,
  path.join(testDirectory, 'fixtures', 'elf-vpmulhrsw.S'),
], { encoding: 'utf8' });
if (assembled.error) throw assembled.error;
assert.equal(assembled.status, 0, `could not build the x86 fixture\n${assembled.stdout}${assembled.stderr}`);

const executed = spawnSync(process.execPath, [path.join(testDirectory, 'run-elf.mjs'), probe, elf], { encoding: 'utf8' });
if (executed.error) throw executed.error;
assert.equal(executed.status, 0, `FEX x86 → Wasm regression failed\n${executed.stdout}${executed.stderr}`);
assert.equal(executed.stdout, 'X86_VPMULHRSW_OK\n', 'fixture must pass XMM, YMM, and tied-destination checks');
process.stdout.write('VECTOR_SHIFT_VPMULHRSW_PASS\n');
