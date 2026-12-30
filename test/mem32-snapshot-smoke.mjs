// SPDX-License-Identifier: MIT
// Smoke test for Mem32Table32 (r.dispatch bit 0x200) snapshot block compilation.
// Usage:
//   node test/mem32-snapshot-smoke.mjs --pkg <DIR> [--expect-unsupported]
import assert from 'node:assert/strict';
import { randomFillSync } from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const MEM32_TABLE32_FLAG = 0x200;

function parseArgs(argv) {
  const opts = { pkg: null, expectUnsupported: false };
  for (let i = 0; i < argv.length; ++i) {
    const a = argv[i];
    if (a === '--pkg' && i + 1 < argv.length) {
      opts.pkg = path.resolve(argv[++i]);
    } else if (a === '--expect-unsupported') {
      opts.expectUnsupported = true;
    } else {
      throw new Error(`unknown argument: ${a}`);
    }
  }
  if (!opts.pkg) {
    throw new Error('--pkg <DIR> is required');
  }
  return opts;
}

// mov rax, [rdi]; add rax, 7; mov [rsi], rax; ret
const SAMPLE_BLOCK = Buffer.from('488b074883c007488906c3', 'hex');

function compileWithMode(mod, pc, input, modeFlags) {
  const memory = new WebAssembly.Memory({ address: 'i64', shared: true, initial: 512n, maximum: 262144n });
  const view = () => new DataView(memory.buffer);
  const bytes = (p, n) => new Uint8Array(memory.buffer, Number(p), Number(n));
  const put = (p, v) => view().setBigUint64(Number(p), BigInt(v), true);
  let thread = 0n;
  let result = null;
  let received = false;
  const mappings = new Map();

  function syscall(number, ...args) {
    const [a, b, c, d, e] = args.map(Number);
    switch (Number(number)) {
      case 113: {
        const ns = process.hrtime.bigint();
        put(b, ns / 1000000000n);
        put(b + 8, ns % 1000000000n);
        return 0n;
      }
      case 66: {
        let total = 0;
        for (let i = 0; i < c; i++) {
          total += Number(view().getBigUint64(b + 16 * i + 8, true));
        }
        return BigInt(total);
      }
      case 245: {
        const text = new TextEncoder().encode('wafex-compiler\0');
        view().setUint32(a, 256, true);
        view().setUint32(a + 8, 1, true);
        put(a + 16, a + 32);
        put(a + 24, a + 48);
        put(a + 32, a + 224);
        [6, 65536, 25, a + 192, 0, 0].forEach((v, i) => put(a + 56 + 8 * i, v));
        randomFillSync(bytes(a + 192, 16));
        bytes(a + 224, text.length).set(text);
        return 0n;
      }
      case 244: thread = args[0]; return 0n;
      case 278: randomFillSync(bytes(a, b)); return BigInt(b);
      case 172: case 96: case 178: return 1n;
      case 222: {
        assert(!a && b > 0 && c === 3 && d === 34 && e === -1);
        const p = memory.grow(BigInt(Math.ceil(b / 65536))) * 65536n;
        mappings.set(p, b);
        return p;
      }
      case 215: mappings.delete(args[0]); return 0n;
      case 64: return BigInt(c);
      case 48: case 123: case 167: case 226: case 233: return -38n;
      default: throw new Error(`unexpected compiler syscall ${number}`);
    }
  }

  const imports = {
    env: { memory },
    linux: { syscall, get_thread_area: () => thread },
    linux_user_poll: { poll_needed: () => 0 },
    pilot: {
      marker() {},
      operation() {},
      request(ptr) {
        assert(!received, 'duplicate request()');
        received = true;
        const a = Number(ptr);
        put(a, pc);
        [32, 4096, input.length, modeFlags].forEach((v, i) => view().setUint32(a + 8 + 4 * i, v, true));
        bytes(a + 24, input.length).set(input);
      },
      result(ptr, len, decoded, blocks, ops, reads) {
        assert(received && !result);
        result = { block: Buffer.from(bytes(ptr, len)), decoded, blocks, ops, reads };
      },
    },
  };
  for (const { module: ns, name, kind } of WebAssembly.Module.imports(mod)) {
    if (kind === 'function') {
      (imports[ns] ??= {})[name] ??= () => { throw new Error(`unexpected import ${ns}.${name}`); };
    }
  }

  const e = new WebAssembly.Instance(mod, imports).exports;
  const args = view().getBigUint64(Number(e.__wasm_process_args.value), true);
  syscall(245, args, 262144n);
  e.__init_libc(view().getBigUint64(Number(args) + 24, true), view().getBigUint64(Number(args) + 32, true));
  e.__libc_start_init();
  e.__wasm_call_ctors();

  let status;
  try {
    status = e.WafexCompileSnapshot();
  } catch (err) {
    return { ok: false, error: `WafexCompileSnapshot threw: ${err.message}` };
  }
  if (status !== 0 || !result) {
    return { ok: false, status, error: `WafexCompileSnapshot returned status=${status}` };
  }
  return { ok: true, status, ...result };
}

function inspectMem32Block(blockBytes) {
  try {
    new WebAssembly.Module(blockBytes);
  } catch (err) {
    throw new Error(`mem32 block failed WebAssembly.validate: ${err.message}`);
  }
  const mod = new WebAssembly.Module(blockBytes);
  const imports = WebAssembly.Module.imports(mod);
  const mem32 = new WebAssembly.Memory({ initial: 16, maximum: 64, shared: true });
  const table32 = new WebAssembly.Table({ element: 'anyfunc', initial: 16 });
  const stub = () => 0n;
  const stubVoid = () => {};
  const importObj = {};
  for (const imp of imports) {
    importObj[imp.module] ??= {};
    if (imp.kind === 'memory') {
      importObj[imp.module][imp.name] = mem32;
    } else if (imp.kind === 'table') {
      importObj[imp.module][imp.name] = table32;
    } else if (imp.kind === 'function') {
      importObj[imp.module][imp.name] = (/store|write|release/i.test(imp.name) ||
        imp.name === 'ms' || imp.name === 'vs' || imp.name === 'fb' ||
        (imp.name.length === 2 && imp.name[0] === 'f' && imp.name[1] >= '5' && imp.name[1] <= '9'))
        ? stubVoid
        : stub;
    }
  }
  const inst = new WebAssembly.Instance(mod, importObj);
  return {
    moduleImports: imports.map((i) => `${i.module}.${i.name}:${i.kind}`),
    exports: Object.keys(inst.exports),
  };
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const compilerPath = path.join(opts.pkg, 'compiler.wasm');
  assert(fs.existsSync(compilerPath), `missing compiler.wasm: ${compilerPath}`);
  const mod = new WebAssembly.Module(fs.readFileSync(compilerPath));

  // Mode 2 = external memory provider, plus bit 0x200 = Mem32Table32.
  const modeFlags = 2 | MEM32_TABLE32_FLAG;
  const compiled = compileWithMode(mod, 0x400000n, SAMPLE_BLOCK, modeFlags);

  if (opts.expectUnsupported) {
    if (!compiled.ok) {
      console.log(JSON.stringify({
        status: 'UNSUPPORTED_REJECTED_CLEANLY',
        pkg: opts.pkg,
        modeFlags: `0x${modeFlags.toString(16)}`,
        error: compiled.error,
      }, null, 2));
      return;
    }
    let instError = null;
    try {
      inspectMem32Block(compiled.block);
    } catch (err) {
      instError = err.message;
    }
    assert(instError !== null, 'expected pre-v1.9 mem32 instantiation to fail against 32-bit shared Memory/Table');
    console.log(JSON.stringify({
      status: 'UNSUPPORTED_CONFIRMED',
      pkg: opts.pkg,
      modeFlags: `0x${modeFlags.toString(16)}`,
      blockBytes: compiled.block.length,
      instantiationError: instError,
    }, null, 2));
    return;
  }

  assert(compiled.ok, `mem32 compile failed: ${compiled.error}`);
  const details = inspectMem32Block(compiled.block);
  console.log(JSON.stringify({
    status: 'PASS',
    pkg: opts.pkg,
    modeFlags: `0x${modeFlags.toString(16)}`,
    blockBytes: compiled.block.length,
    decoded: compiled.decoded,
    ...details,
  }, null, 2));
}

main().catch((err) => {
  console.error(JSON.stringify({ status: 'FAIL', error: err.message }));
  process.exit(1);
});
