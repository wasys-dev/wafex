// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';
import {runMTrackHotPageChecks} from './snapshot-mtrack-hot-page.mjs';

const compilerModule = new WebAssembly.Module(readFileSync(process.argv[2]));
const pc = 0x401000n;
const compile = (bytes, enabled, options = {}) => {
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    externalProfile: 'general',
    externalMMMTrackCodegen: enabled,
    ...options,
  });
  try {
    return compiler.compile(pc, Buffer.from(bytes, 'hex'), 1, 128).block;
  } finally {
    compiler.close();
  }
};

const fastOptions = {sharedMemory: true, hoistFastMem: true, inlineTlb: true};
const scalarOffDefault = compile('488937', undefined, fastOptions);
const scalarOffExplicit = compile('488937', false, fastOptions);
const scalarOnFast = compile('488937', true, fastOptions);
assert.deepEqual(scalarOffDefault, scalarOffExplicit,
  'default-off MTrack codegen must preserve the original snapshot bytes');
assert(WebAssembly.validate(scalarOnFast), 'MTrack scalar output must validate');

const namesFor = (bytes) => new Set(
  WebAssembly.Module.imports(new WebAssembly.Module(bytes)).map((entry) => entry.name));
const scalarImports = namesFor(scalarOnFast);
assert([...scalarImports].some((name) => name === 'WafexMemoryStore' ||
  /^WafexFastMemStore/.test(name)), 'scalar MTrack output must route stores through a memory helper');

const scalarOn = compile('488937', true);
assert(namesFor(scalarOn).has('WafexMemoryStore'),
  'MTrack scalar output must import the pre-write capable Wafex store helper');

// Execute the actual compiler.wasm output with an empty page cache. The helper
// miss must reach the Wafex store callback, where ExternalGuestMemory invokes
// kwfex_code_write_begin_v1 before mutating guest bytes.
const memory = new WebAssembly.Memory({address: 'i64', initial: 128n, maximum: 128n});
const frame = 0x40000n;
let preWriteCalls = 0;
const scalarModule = new WebAssembly.Module(scalarOn);
const runtime = Object.fromEntries(WebAssembly.Module.imports(scalarModule)
  .filter(({module, kind}) => module === 'env' && kind === 'function')
  .map(({name}) => [name, () => 0n]));
runtime.WafexMemoryStore = (_address, _value, state, _width) => {
  ++preWriteCalls;
  new DataView(memory.buffer).setUint8(Number(state) + 1808, 0);
};
const instance = instantiateMemoryBlock(new WebAssembly.Module(scalarOn), memory, {
  ...runtime,
}, {general: true});
const view = new DataView(memory.buffer);
view.setBigUint64(Number(frame) + 24, pc, true);
view.setBigUint64(Number(frame) + 32 + 6 * 8, 0x12345678n, true);
view.setBigUint64(Number(frame) + 32 + 7 * 8, 0x7fff00010000n, true);
view.setUint32(Number(frame) + 4112, 1, true);
instance.exports.run(frame);
assert.equal(preWriteCalls, 1, 'MTrack scalar execution must reach the pre-write helper');

const cases = [
  ['vector', '0f1107', (names) => [...names].some((name) =>
    name === 'WafexMemoryStoreVector' || /Store(128|Vector)/.test(name))],
  ['atomic', 'f0480fb10f', (names) => names.has('WafexMemoryAtomic')],
  ['memop', 'f3a4', (names) => [...names].some((name) =>
    /WafexMemory(BulkCopy|Store)|WafexFastMemStore/.test(name))],
];
for (const [label, bytes, hasStoreHelper] of cases) {
  const output = compile(bytes, true, fastOptions);
  assert(WebAssembly.validate(output), `${label} MTrack output must validate`);
  assert(hasStoreHelper(namesFor(output)), `${label} MTrack output must use a store helper`);
}

await runMTrackHotPageChecks(compilerModule);

console.log(JSON.stringify({schema: 'wafex-externalmm-mtrack-codegen-v1',
  defaultOffByteIdentical: true, scalarPreWriteHelperCalls: preWriteCalls,
  checked: ['scalar', ...cases.map(([label]) => label)]}));
