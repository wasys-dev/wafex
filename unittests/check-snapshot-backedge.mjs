// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { dirname, resolve } from "node:path";
import { pathToFileURL } from "node:url";

const compilerPath = process.argv[2];
if (!compilerPath) throw new Error("usage: node check-snapshot-backedge.mjs <compiler.wasm>");
const compilerRoot = dirname(resolve(compilerPath));
const { createSnapshotCompiler } = await import(pathToFileURL(`${compilerRoot}/snapshot-compiler.mjs`));
const compiler = createSnapshotCompiler(
  new WebAssembly.Module(await readFile(compilerPath)),
  { dispatch: true, memoryProvider: "none" },
);

const pc = 0x401000n;
const { block, telemetry } = compiler.compile(pc, Uint8Array.of(0xeb, 0xfe), 1, 1);
assert.equal(telemetry.decoded, 1);
const memory = new WebAssembly.Memory({ address: "i64", initial: 1n, maximum: 1n });
const instance = new WebAssembly.Instance(new WebAssembly.Module(block), { env: { memory } });
const view = new DataView(memory.buffer);
view.setBigUint64(24, pc, true);
view.setUint32(4112, 1, true);

const reason = instance.exports.f(0n);
assert.equal(reason, 0n);
assert.equal(view.getUint32(4112, true), 0);
assert.equal(view.getBigUint64(24, true), pc);
compiler.close();
console.log("Wafex generated jmp . block returned at budget=1 with RIP materialized");
