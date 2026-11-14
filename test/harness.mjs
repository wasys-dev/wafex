// SPDX-License-Identifier: MIT
// Node smoke harness: executes the emitter-produced acceptance case #1 and
// times the tail chain against the numbers recorded in the analysis doc.
import fs from 'fs';
import { performance } from 'perf_hooks';

const read = (f) => new Uint8Array(fs.readFileSync(f));
const now = () => performance.now();

const moduleBytes = read(process.argv[2] ?? 'build/test_chain.wasm');
const mod = (await WebAssembly.instantiate(moduleBytes)).instance.exports;

// Correctness: run(N) must tail-chain N frames and return exit_reason=2.
if (mod.run(0n) !== 2n) throw new Error('run(0) broken');
if (mod.run(1n) !== 2n) throw new Error('run(1) broken');

const K = 200e6;
mod.run(10000n); // warm up
const t0 = now();
mod.run(BigInt(K));
const t1 = now();
const nsPerFrame = ((t1 - t0) * 1e6) / K;
console.log(`chain frames: ${K.toLocaleString('en')}  ${nsPerFrame.toFixed(2)} ns/frame`);

// Reference band from the analysis doc (§5.1): 0.15-0.19 ns/frame on this class
// of hardware. Fail loudly if the emitter produced a slow shape.
if (nsPerFrame > 1.0) {
  throw new Error(`chain too slow: ${nsPerFrame.toFixed(2)} ns/frame -- emitter discipline regressed`);
}
console.log('harness: all pass');
