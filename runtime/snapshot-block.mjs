// SPDX-License-Identifier: MIT
import {
  createFastMemHelpers,
  createTailProbeHelper,
  createColdRetHelper,
  canonicalImportName,
  COMPACT_IMPORT_TO_CANONICAL,
  COLD_RET_EXPORT,
  FASTMEM_HELPER_EXPORTS,
  TAIL_HELPER_EXPORTS,
} from './fastmem-helpers-wasm.mjs';
// GuestIRCompiler emits a single run(i64)->i64, using a shared
// memory64 import. This experiment targets unkernel's single-CPU memory64.
// Match the complete ABI prefix and leave every byte of the code section alone.
function uleb(value) {
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new RangeError("expected a non-negative safe integer ULEB128 value");
  }
  const bytes = [];
  do {
    const rest = Math.floor(value / 128);
    bytes.push((value % 128) + (rest ? 128 : 0));
    value = rest;
  } while (value);
  return bytes;
}

function prefix(pages, flags, name) {
  const limit = uleb(pages);
  return Uint8Array.of(
    0, 97, 115, 109, 1, 0, 0, 0,
    1, 6, 1, 96, 1, 126, 1, 126,
    2, 14 + 2 * limit.length, 1, 3, 101, 110, 118, 6, 109, 101, 109, 111, 114, 121,
    2, flags, ...limit, ...limit,
    3, 2, 1, 0,
    7, 4 + name.length, 1, name.length, ...new TextEncoder().encode(name), 0, 0,
    10,
  );
}

const STRICT_MEMORY_IMPORTS = new Set([
  'WafexMemoryLoad', 'WafexMemoryStore', 'WafexMemoryAtomic',
  'WafexMemoryLoadVector', 'WafexMemoryStoreVector',
]);

// General ExternalMM profile admits strictly ExternalMM memory helpers plus
// pure/stateless CPU & IEEE-754 helpers from AddWasmRuntimeImports (zero HLE,
// SoftwareMM, syscall, or thunk host imports).
const GENERAL_EXTERNAL_IMPORTS = new Set([
  ...STRICT_MEMORY_IMPORTS,
  'WafexMemoryCAS128', 'WafexMemoryBulkSet', 'WafexMemoryBulkCopy',
  'WafexSSEFloat32', 'WafexSSEFloat64', 'WafexSSEHalfConvert',
  'WafexSSEFMA32', 'WafexSSEFMA64',
  'WafexSoftFloatBinary', 'WafexSoftFloatConvert',
  'WafexSoftFloatFromInteger', 'WafexSoftFloatToInteger',
  'WafexSoftFloatUnary', 'WafexSoftFloatCompare',
  'WafexCPUID', 'WafexXGetBV', 'WafexCycleCounter', 'WafexProcessorID',
  'WafexRandom',
]);

const FASTMEM_HELPER_SET = new Set(FASTMEM_HELPER_EXPORTS);
const TAIL_HELPER_SET = new Set(TAIL_HELPER_EXPORTS);
const fastMemHelperCache = new WeakMap();
const tailProbeHelperCache = new WeakMap();
const coldRetHelperCache = new WeakMap();

function getCachedColdRetHelper(memory, mem32Table32, runtime, hoisted, tailProbe) {
  let byRuntime = coldRetHelperCache.get(memory);
  if (!byRuntime) {
    byRuntime = new WeakMap();
    coldRetHelperCache.set(memory, byRuntime);
  }
  let byTable = byRuntime.get(runtime);
  if (!byTable) {
    byTable = new WeakMap();
    byRuntime.set(runtime, byTable);
  }
  const table = runtime.__indirect_function_table;
  let byMode = byTable.get(table);
  if (!byMode) {
    byMode = new Map();
    byTable.set(table, byMode);
  }
  const key = mem32Table32 ? 'mem32' : 'mem64';
  let helper = byMode.get(key);
  if (!helper) {
    const pages = Math.max(1, Math.floor(memory.buffer.byteLength / 65536));
    const maxPages = mem32Table32 ? 65536 : Math.max(pages, 4096);
    helper = createColdRetHelper({
      memory,
      table,
      fastMemLoad64: hoisted.WafexFastMemLoad64,
      tailProbe: tailProbe.WafexTailProbe,
      mem32Table32,
      minPages: pages,
      maxPages,
    });
    byMode.set(key, helper);
  }
  return helper;
}

function getCachedTailProbeHelper(memory, mem32Table32, runtime) {
  let byRuntime = tailProbeHelperCache.get(memory);
  if (!byRuntime) {
    byRuntime = new WeakMap();
    tailProbeHelperCache.set(memory, byRuntime);
  }
  let byMode = byRuntime.get(runtime);
  if (!byMode) {
    byMode = new Map();
    byRuntime.set(runtime, byMode);
  }
  const key = mem32Table32 ? 'mem32' : 'mem64';
  let helper = byMode.get(key);
  if (!helper) {
    const pages = Math.max(1, Math.floor(memory.buffer.byteLength / 65536));
    const maxPages = mem32Table32 ? 65536 : Math.max(pages, 4096);
    helper = createTailProbeHelper({
      memory,
      mem32Table32,
      minPages: pages,
      maxPages,
      resolveTailTarget: runtime.WafexResolveTailTarget,
    });
    byMode.set(key, helper);
  }
  return helper;
}

function getCachedFastMemHelpers(memory, mem32Table32, fallbackImports) {
  let byRuntime = fastMemHelperCache.get(memory);
  if (!byRuntime) {
    byRuntime = new WeakMap();
    fastMemHelperCache.set(memory, byRuntime);
  }
  let byMode = byRuntime.get(fallbackImports);
  if (!byMode) {
    byMode = new Map();
    byRuntime.set(fallbackImports, byMode);
  }
  const key = mem32Table32 ? 'mem32' : 'mem64';
  let helpers = byMode.get(key);
  if (!helpers) {
    const pages = Math.max(1, Math.floor(memory.buffer.byteLength / 65536));
    const maxPages = mem32Table32 ? 65536 : Math.max(pages, 4096);
    helpers = createFastMemHelpers({
      memory,
      mem32Table32,
      minPages: pages,
      maxPages,
      fallbackImports,
    });
    byMode.set(key, helpers);
  }
  return helpers;
}

function memoryImports(compiled, {general = false, tailChaining = false, hoistFastMem = false} = {}) {
  const allowTail = Boolean(general && tailChaining);
  const allowed = general ? GENERAL_EXTERNAL_IMPORTS : STRICT_MEMORY_IMPORTS;
  const imports = WebAssembly.Module.imports(compiled);
  const memory = imports.pop();
  if (memory?.module !== 'env' || memory.name !== 'memory' || memory.kind !== 'memory' ||
      imports.some(({module,kind,name})=>{
        if (module !== 'env') return true;
        const canonical = canonicalImportName(name);
        if (allowTail && kind === 'table' && name === '__indirect_function_table') return false;
        if (allowTail && kind === 'function' && canonical === 'WafexResolveTailTarget') return false;
        if (hoistFastMem && kind === 'function' && FASTMEM_HELPER_SET.has(canonical)) return false;
        if (allowTail && hoistFastMem && kind === 'function' && (TAIL_HELPER_SET.has(canonical) || canonical === COLD_RET_EXPORT)) return false;
        return kind !== 'function' || !allowed.has(canonical);
      }))
    throw Error('unexpected memory runtime imports');
  const exports = WebAssembly.Module.exports(compiled);
  if (exports.length!==1 || exports[0].name!=='run' || exports[0].kind!=='function')
    throw Error('unexpected memory block entry');
  return imports;
}

const cachedImportsByMemory = new WeakMap();

// Returns a reusable { env } import bag for repeated instantiations against the
// same (memory, runtime, mode) tuple, avoiding per-block Module.imports/exports
// reflection and polymorphic env object allocation (~65-75% faster instantiate).
export function createMemoryBlockInstantiator(memory, runtime, {general = false, tailChaining = false, hoistFastMem = false, mem32Table32 = false} = {}) {
  const hoisted = hoistFastMem ? getCachedFastMemHelpers(memory, mem32Table32, runtime) : null;
  const env = { memory };
  const allowed = general ? GENERAL_EXTERNAL_IMPORTS : STRICT_MEMORY_IMPORTS;
  for (const name of allowed) {
    if (name in runtime) env[name] = runtime[name];
  }
  if (general && tailChaining) {
    if ('__indirect_function_table' in runtime) env.__indirect_function_table = runtime.__indirect_function_table;
    if ('WafexResolveTailTarget' in runtime) env.WafexResolveTailTarget = runtime.WafexResolveTailTarget;
  }
  if (hoisted) {
    for (const name of FASTMEM_HELPER_EXPORTS) env[name] = hoisted[name];
  }
  if (general && tailChaining && hoistFastMem && typeof runtime.WafexResolveTailTarget === 'function') {
    const tailProbe = getCachedTailProbeHelper(memory, mem32Table32, runtime);
    for (const name of TAIL_HELPER_EXPORTS) env[name] = tailProbe[name];
    if (hoisted && runtime.__indirect_function_table) {
      const coldRet = getCachedColdRetHelper(memory, mem32Table32, runtime, hoisted, tailProbe);
      env[COLD_RET_EXPORT] = coldRet[COLD_RET_EXPORT];
    }
  }
  for (const [shortName, canonical] of Object.entries(COMPACT_IMPORT_TO_CANONICAL)) {
    if (canonical in env) env[shortName] = env[canonical];
  }
  const importObject = { env };
  return (compiled) => new WebAssembly.Instance(compiled, importObject);
}

// Bind only the requested functions. In particular, v128 never crosses
// a JS call boundary, even on a miss in the generated block.
export function instantiateMemoryBlock(compiled, memory, runtime, {general = false, tailChaining = false, hoistFastMem = false, mem32Table32 = false, fast = false} = {}) {
  if (fast) {
    let byRuntime = cachedImportsByMemory.get(memory);
    if (!byRuntime) { byRuntime = new WeakMap(); cachedImportsByMemory.set(memory, byRuntime); }
    let byMode = byRuntime.get(runtime);
    if (!byMode) { byMode = new Map(); byRuntime.set(runtime, byMode); }
    const key = `${general ? 1 : 0}:${tailChaining ? 1 : 0}:${hoistFastMem ? 1 : 0}:${mem32Table32 ? 1 : 0}`;
    let fn = byMode.get(key);
    if (!fn) {
      fn = createMemoryBlockInstantiator(memory, runtime, {general, tailChaining, hoistFastMem, mem32Table32});
      byMode.set(key, fn);
    }
    return fn(compiled);
  }
  const env={memory};
  const hoisted = hoistFastMem ? getCachedFastMemHelpers(memory, mem32Table32, runtime) : null;
  const tailProbe = (general && tailChaining && hoistFastMem && typeof runtime.WafexResolveTailTarget === 'function')
    ? getCachedTailProbeHelper(memory, mem32Table32, runtime)
    : null;
  const coldRet = (tailProbe && hoisted && runtime.__indirect_function_table)
    ? getCachedColdRetHelper(memory, mem32Table32, runtime, hoisted, tailProbe)
    : null;
  for (const {name} of memoryImports(compiled, {general, tailChaining, hoistFastMem})) {
    const canonical = canonicalImportName(name);
    env[name] = (hoisted && FASTMEM_HELPER_SET.has(canonical))
      ? hoisted[canonical]
      : (tailProbe && TAIL_HELPER_SET.has(canonical))
        ? tailProbe[canonical]
        : (coldRet && canonical === COLD_RET_EXPORT)
          ? coldRet[COLD_RET_EXPORT]
          : runtime[canonical];
  }
  return new WebAssembly.Instance(compiled,{env});
}

// FastMem blocks carry variable type and helper sections. The final import
// must be the exact shared memory descriptor emitted by ModuleBuilder.
// Parses only the Wasm header and section headers through Section 2 (Import),
// avoiding a throwaway new WebAssembly.Module(bytes) compile on every block.
// When `shared` is true and limits already match, returns `bytes` zero-copy.
// instantiateMemoryBlock() still enforces full memoryImports() on the real Module.
export function adaptMemoryBlock(bytes, pages, shared, {general = false, tailChaining = false, mem32Table32 = false} = {}) {
  void general;
  void tailChaining;
  if (!Number.isSafeInteger(pages) || pages < 0) {
    throw new RangeError('expected a non-negative safe integer page count');
  }
  if (!(bytes instanceof Uint8Array) || bytes.length < 8 ||
      bytes[0] !== 0x00 || bytes[1] !== 0x61 || bytes[2] !== 0x73 || bytes[3] !== 0x6d ||
      bytes[4] !== 0x01 || bytes[5] !== 0x00 || bytes[6] !== 0x00 || bytes[7] !== 0x00) {
    throw Error('invalid wasm header');
  }
  let pos = 8;
  function section(id) {
    if (pos >= bytes.length || bytes[pos++] !== id) throw Error('unexpected section');
    let length = 0;
    for (let shift = 0; shift < 35; shift += 7) {
      if (pos >= bytes.length) throw Error('invalid section length');
      const b = bytes[pos++];
      if (shift === 28 && (b & 0xf0) !== 0) throw Error('invalid section length');
      length += (b & 127) * 2 ** shift;
      if (!(b & 128)) {
        const end = pos + length;
        if (end > bytes.length) throw Error('truncated section');
        return end;
      }
    }
    throw Error('invalid section length');
  }
  pos = section(1);
  const end = section(2);
  const effectivePages = mem32Table32 && (pages === 0 || pages > 65536) ? 65536 : pages;
  const limit = uleb(effectivePages);
  const memFlags = mem32Table32 ? 3 : 7;
  const desc = [3, 101, 110, 118, 6, 109, 101, 109, 111, 114, 121, 2, memFlags, 1, ...limit];
  const start = end - desc.length;
  if (start < pos || !desc.every((b, i) => bytes[start + i] === b)) throw Error('incorrect snapshot memory limits');
  if (shared) return bytes;
  // Buffer.slice() aliases its backing storage, so Uint8Array#slice() is not
  // safe here for Buffer inputs from snapshot-compiler.mjs. Copy the bytes
  // before clearing the shared-memory flag to preserve the caller's block.
  const result = Uint8Array.from(bytes);
  result[start + 12] = mem32Table32 ? 1 : 5;
  return result;
}

export function adaptRegisterBlock(bytes, pages) {
  if (!(bytes instanceof Uint8Array) || !Number.isSafeInteger(pages) || pages < 1 || pages > 262144)
    throw new TypeError("expected a memory64 block and valid page count");
  const expected = prefix(pages, 7, "run");
  if (!expected.every((byte, i) => bytes[i] === byte) || !WebAssembly.validate(bytes))
    throw new Error("unexpected wafex block ABI");
  const header = prefix(pages, 5, "f");
  const result = new Uint8Array(header.length + bytes.length - expected.length);
  result.set(header);
  result.set(bytes.subarray(expected.length), header.length);
  if (!WebAssembly.validate(result)) throw new Error("invalid unshared block");
  return result;
}
