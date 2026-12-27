// SPDX-License-Identifier: MIT
import fs from "node:fs/promises";

const wasmPath = process.argv[2];
if (!wasmPath) throw new Error("usage: node run-snapshot-dispatch-wasm.mjs <test.wasm>");

const bytes = await fs.readFile(wasmPath);
const { instance } = await WebAssembly.instantiate(bytes);
const result = instance.exports.run_wafex_snapshot_tests();
if (result !== 0) throw new Error(`Wafex snapshot dispatcher wasm test failed: ${result}`);
console.log("Wafex snapshot dispatcher wasm test passed: budgets, IRQ, state round-trip");
