// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';
import {runMTrackHotPageChecks} from './snapshot-mtrack-hot-page.mjs';

const compilerModule = new WebAssembly.Module(readFileSync(process.argv[2]));
const pc = 0x401000n;
const compile = (bytes, enabled, options = {}, limit = 1, address = pc,
  tailChaining = false) => {
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    externalProfile: 'general',
    externalMMMTrackCodegen: enabled,
    externalMMMTrackStage2: options.externalMMMTrackStage2 ?? false,
    ...options,
  });
  try {
    return compiler.compile(address, Buffer.from(bytes, 'hex'), limit, 128,
      {tailChaining}).block;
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
// FastMem helper instantiation binds the complete fallback ABI even when this
// particular block only exercises a store miss.
for (const name of ['WafexMemoryLoad', 'WafexMemoryStore',
  'WafexMemoryLoadVector', 'WafexMemoryStoreVector']) {
  runtime[name] ??= () => 0n;
}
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

// Stage 2 compiles the store and its following instruction into one guarded
// block. A committed self-modifying store must return at the next RIP before
// the stale already-compiled instruction can execute.
const selfModCode = Buffer.from('408837ffc090', 'hex');
const selfModOutput = compile(selfModCode.toString('hex'), true, {
  externalMMMTrackStage2: true,
  multiblock: true,
  sharedMemory: true,
  hoistFastMem: true,
  inlineTlb: true,
}, 2);
assert(WebAssembly.validate(selfModOutput), 'Stage 2 self-modifying block must validate');
const selfModModule = new WebAssembly.Module(selfModOutput);
assert([...WebAssembly.Module.imports(selfModModule).map(({name}) => name)]
  .includes('WafexMemoryStore'), 'Stage 2 store must keep its pre-write helper');
const selfModMemory = new WebAssembly.Memory({
  address: 'i64', shared: true, initial: 128n, maximum: 128n,
});
const selfModView = new DataView(selfModMemory.buffer);
const selfModFrame = 0x40000n;
let selfModWrites = 0;
const selfModRuntime = Object.fromEntries(WebAssembly.Module.imports(selfModModule)
  .filter(({module, kind}) => module === 'env' && kind === 'function')
  .map(({name}) => [name, () => 0n]));
for (const name of ['WafexMemoryLoad', 'WafexMemoryStore',
  'WafexMemoryLoadVector', 'WafexMemoryStoreVector']) {
  selfModRuntime[name] ??= () => 0n;
}
selfModRuntime.WafexMemoryStore = (address, value, state, width) => {
  ++selfModWrites;
  assert.equal(Number(address), Number(pc + 4n),
    'self-modifying store must target the following instruction byte');
  assert.equal(Number(width), 1, 'self-modifying store must be a one-byte write');
  selfModCode[4] = Number(BigInt(value) & 0xffn);
  selfModView.setUint8(Number(state) + 1808, 1);
  selfModView.setUint8(Number(state) + 1809, 0);
  selfModView.setUint8(Number(state) + 1810, 0);
  selfModView.setUint8(Number(state) + 1811, 0x53);
  selfModView.setUint16(Number(state) + 1812, 0x5802, true);
};
const selfModInstance = instantiateMemoryBlock(selfModModule, selfModMemory,
  selfModRuntime, {general: true, hoistFastMem: true});
selfModView.setBigUint64(Number(selfModFrame) + 24, pc, true);
selfModView.setBigUint64(Number(selfModFrame) + 32 + 7 * 8, pc + 4n, true);
selfModView.setBigUint64(Number(selfModFrame) + 32 + 6 * 8, 0xc1n, true);
selfModView.setUint32(Number(selfModFrame) + 4112, 2, true);
const selfModFlags = new Uint8Array(
  selfModMemory.buffer, Number(selfModFrame) + 1008, 48);
const flagsBeforeSelfModExit = selfModFlags.slice();
selfModInstance.exports.run(selfModFrame);
assert.equal(selfModWrites, 1, 'Stage 2 self-modifying store must reach begin/commit helper');
assert.equal(selfModView.getBigUint64(Number(selfModFrame) + 24, true), pc + 3n,
  'committed self-modifying store must return at the next guest RIP');
assert.deepEqual(Array.from(selfModFlags), Array.from(flagsBeforeSelfModExit),
  'self-modifying exit must preserve the exact guest flag state');
assert.equal(selfModView.getUint32(Number(selfModFrame) + 32, true), 0,
  'stale following instruction must not update EAX');
assert.equal(selfModView.getUint32(Number(selfModFrame) + 32 + 1 * 8, true), 0,
  'following instruction must not execute before re-dispatch');
for (let offset = 1808; offset < 1814; ++offset) {
  selfModView.setUint8(Number(selfModFrame) + offset, 0);
}
const refreshedOutput = compile(selfModCode.subarray(3, 5).toString('hex'), true, {
  externalMMMTrackStage2: true,
  multiblock: true,
  sharedMemory: true,
}, 1, pc + 3n);
const refreshedModule = new WebAssembly.Module(refreshedOutput);
const refreshedRuntime = Object.fromEntries(WebAssembly.Module.imports(refreshedModule)
  .filter(({module, kind}) => module === 'env' && kind === 'function')
  .map(({name}) => [name, () => 0n]));
const refreshedInstance = instantiateMemoryBlock(refreshedModule, selfModMemory,
  refreshedRuntime, {general: true});
refreshedInstance.exports.run(selfModFrame);
assert.equal(selfModView.getUint32(Number(selfModFrame) + 32 + 1 * 8, true), 1,
  're-dispatch must execute the newly written INC ECX bytes');
console.log('MTRACK_STAGE2_SELF_MODIFYING_EXIT=PASS compiled=2 writes=1 stale-next-insn=0 flags-preserved=1 redispatched-new-bytes=1');

const tailOutput = compile('eb009090', true, {
  externalMMMTrackStage2: true,
  multiblock: true,
}, 2, pc, true);
const tailModule = new WebAssembly.Module(tailOutput);
assert([...WebAssembly.Module.imports(tailModule).map(({name}) => name)]
  .includes('WafexResolveTailTarget'),
'Stage 2 tail-chained block must retain the guarded target resolver');
console.log('MTRACK_STAGE2_TAIL_RESOLVER=PASS guarded-codegen=on direct-target-import=present');

await runMTrackHotPageChecks(compilerModule);

console.log(JSON.stringify({schema: 'wafex-externalmm-mtrack-codegen-v1',
  defaultOffByteIdentical: true, scalarPreWriteHelperCalls: preWriteCalls,
  checked: ['scalar', ...cases.map(([label]) => label)]}));
