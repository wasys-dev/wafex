// SPDX-License-Identifier: MIT
// Live PC-global gate for the experimental snapshot compiler (Node 25).
import assert from 'node:assert/strict';
import { randomFillSync } from 'node:crypto';
import fs from 'node:fs';
import {createMemoryBlockInstantiator, instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const [compilerPath] = process.argv.slice(2);
assert(compilerPath, 'usage: node test/z3-entry-binding.mjs <reuse-compiler.wasm>');
const compilerModule = new WebAssembly.Module(fs.readFileSync(compilerPath));
assert(WebAssembly.Module.exports(compilerModule).some(x => x.name === 'WafexFrontendReuseControl'));

function makeCompiler(module) {
  const memory = new WebAssembly.Memory({ address: 'i64', shared: true, initial: 512n, maximum: 262144n });
  const view = () => new DataView(memory.buffer);
  const bytes = (p, n) => new Uint8Array(memory.buffer, Number(p), Number(n));
  const put = (p, n) => view().setBigUint64(Number(p), BigInt(n), true);
  let e, thread = 0n, request, result, received;
  function syscall(number, ...args) {
    const [a, b, c] = args.map(Number);
    switch (Number(number)) {
      case 113: {
        const ns = process.hrtime.bigint();
        put(b, ns / 1000000000n); put(b + 8, ns % 1000000000n);
        return 0n;
      }
      case 66: {
        let n = 0;
        for (let i = 0; i < c; ++i) {
          const p = view().getBigUint64(b + 16 * i, true);
          const len = view().getBigUint64(b + 16 * i + 8, true);
          process.stderr.write(Buffer.from(bytes(p, len))); n += Number(len);
        }
        return BigInt(n);
      }
      case 245: {
        const name = new TextEncoder().encode('wafex-pcglobal\0');
        view().setUint32(a, 256, true); view().setUint32(a + 8, 1, true);
        put(a + 16, a + 32); put(a + 24, a + 48); put(a + 32, a + 224);
        [6, 65536, 25, a + 192, 0, 0].forEach((v, i) => put(a + 56 + 8 * i, v));
        randomFillSync(bytes(a + 192, 16)); bytes(a + 224, name.length).set(name);
        return 0n;
      }
      case 244: thread = args[0]; return 0n;
      case 278:
        for (let off = 0; off < b; off += 65536) randomFillSync(bytes(a + off, Math.min(65536, b - off)));
        return BigInt(b);
      case 172: case 96: case 178: return 1n;
      case 222: {
        const begin = memory.buffer.byteLength;
        const pages = Math.ceil(b / 65536);
        const end = begin + pages * 65536;
        if (e && typeof e.__wasm_brk_update === 'function')
          assert.equal(e.__wasm_brk_update(BigInt(end)), BigInt(end));
        else memory.grow(BigInt(pages));
        assert(memory.buffer.byteLength >= end);
        return BigInt(begin);
      }
      case 215: return 0n;
      case 64: process.stderr.write(Buffer.from(bytes(b, c))); return BigInt(c);
      case 48: case 123: case 167: case 226: case 233: return -38n;
      default: throw Error('unexpected compiler syscall ' + number);
    }
  }
  const imports = {
    env: { memory },
    linux: { syscall, get_thread_area: () => thread },
    linux_user_poll: { poll_needed: () => 0 },
    pilot: {
      marker() {}, operation() {},
      request(ptr) {
        assert(!received); received = true;
        const p = Number(ptr);
        put(p, request.pc);
        [request.limit, 128, request.code.length, 2 | 0x1000 | 0x8000 | 0x04000000]
          .forEach((v, i) => view().setUint32(p + 8 + 4 * i, v, true));
        bytes(p + 24, request.code.length).set(request.code);
      },
      result(ptr, len, decoded, blocks, ops, reads) {
        assert(received && !result);
        assert(Number(decoded) > 0 && Number(blocks) > 0 && Number(ops) > 0);
        result = { wasm: Buffer.from(bytes(ptr, len)), decoded: Number(decoded) };
      },
    },
  };
  for (const { module: ns, name, kind } of WebAssembly.Module.imports(module)) {
    if (kind === 'function') (imports[ns] ??= {})[name] ??= () => { throw Error('unexpected import ' + ns + '.' + name); };
  }
  e = new WebAssembly.Instance(module, imports).exports;
  const args = view().getBigUint64(Number(e.__wasm_process_args.value), true);
  syscall(245, args, 262144n);
  e.__init_libc(view().getBigUint64(Number(args) + 24, true), view().getBigUint64(Number(args) + 32, true));
  e.__libc_start_init(); e.__wasm_call_ctors();
  const ctrl = (op, arg = 0n, value = 0) => e.WafexFrontendReuseControl(op, arg, value);
  return {
    ctrl,
    compile(pc, code) {
      request = { pc, code, limit: 2 }; result = undefined; received = false;
      assert.equal(e.WafexCompileSnapshot(0), 0, 'compiler status');
      assert(result && result.decoded === 2, 'expected LEA and JMP');
      return result.wasm;
    },
    close() { e.WafexCloseCompiler(); },
  };
}

// The binding is a trailing custom section, never part of the reusable code.
function splitBinding(wasm, pc) {
  const mod = new WebAssembly.Module(wasm);
  const sections = WebAssembly.Module.customSections(mod, 'wafex.pc');
  assert.equal(sections.length, 1, 'missing or duplicate binding');
  assert.equal(sections[0].byteLength, 8);
  assert.equal(new DataView(sections[0]).getBigUint64(0, true), pc, 'wrong entry binding');
  const suffix = Buffer.from([0, 17, 8, ...Buffer.from('wafex.pc')]);
  assert(wasm.subarray(wasm.length - 19, wasm.length - 8).equals(suffix), 'binding must be last');
  const neutral = wasm.subarray(0, wasm.length - 19);
  const code = new WebAssembly.Module(neutral);
  const globals = WebAssembly.Module.imports(code).filter(i => i.kind === 'global');
  assert.deepEqual(globals, [{ module: 'env', name: 'wafex_entry_pc', kind: 'global' }]);
  return { neutral, code };
}

const FRAME = 0x40000n;
function instantiate(code, pc, override) {
  const memory = new WebAssembly.Memory({ address: 'i64', shared: true, initial: 128n, maximum: 128n });
  const env = {
    memory,
    wafex_entry_pc: override ?? new WebAssembly.Global({ value: 'i64', mutable: false }, pc),
  };
  const imports = { env };
  for (const imp of WebAssembly.Module.imports(code)) {
    if (imp.kind === 'function') {
      (imports[imp.module] ??= {})[imp.name] = () => { throw Error('unexpected runtime call ' + imp.module + '.' + imp.name); };
    } else {
      assert(imp.module === 'env' &&
        ((imp.kind === 'memory' && imp.name === 'memory') ||
         (imp.kind === 'global' && imp.name === 'wafex_entry_pc')), 'unexpected import');
    }
  }
  if (override !== undefined) return { instance: new WebAssembly.Instance(code, imports), memory };
  delete env.wafex_entry_pc;
  const fast = createMemoryBlockInstantiator(memory, env, { general: true });
  const instance = fast(code,pc);
  assert.throws(() => fast(code), /global|BigInt/i);
  assert.throws(() => fast(code, Number(pc)), TypeError);
  assert.throws(() => instantiateMemoryBlock(code, memory, env, { general: true }), /imports/);
  const checked = instantiateMemoryBlock(code, memory, env, { general: true, entryPC: pc });
  return { instance, checked, memory };
}

function execute(binding, pc, leaDelta) {
  const { instance, checked, memory } = instantiate(binding.code, pc);
  for (const block of [instance, checked]) {
  const dv = new DataView(memory.buffer), f = Number(FRAME);
  dv.setBigUint64(f + 24, pc, true);           // RIP
  dv.setBigUint64(f + 32, 0xfeedn, true);      // RAX
  dv.setBigUint64(f + 3256, 0x100000n, true);  // page cache
  dv.setBigUint64(f + 3264, (1n << 32n) | 1n, true);
  dv.setUint32(f + 4112, 50000, true);         // cooperative budget
  block.exports.run(FRAME);
  assert.equal(dv.getUint8(f + 1808), 0, 'guest fault');
  assert.equal(dv.getBigUint64(f + 32, true), pc + leaDelta, 'LEA result');
  assert.equal(dv.getBigUint64(f + 24, true), pc + 41n, 'JMP destination');
  }
}

const compiler = makeCompiler(compilerModule);
try {
  const a = 0x400100n, b = 0x1234500100n;
  // Two real x86 fixtures: RIP-relative LEA with positive/negative displacement,
  // followed by a short JMP. Keep the full authorized remainder of the page.
  for (const [disp, leaDelta] of [[0x10, 23n], [-16, -9n]]) {
    assert.equal(compiler.ctrl(0, 1n, 64), 1n);
    assert.equal(compiler.ctrl(2), 1n);
    assert.equal(compiler.ctrl(11, 0n, 1 | 4 | 8), 1n);
    const code = Buffer.alloc(4096 - 0x100, 0x90);
    Buffer.from([0x48, 0x8d, 0x05]).copy(code);
    code.writeInt32LE(disp, 3); code[7] = 0xeb; code[8] = 0x20;
    const first = splitBinding(compiler.compile(a, code), a);
    assert.equal(compiler.ctrl(1, 0n, 24), 1n, 'cold template not recorded');
    const second = splitBinding(compiler.compile(b, code), b);
    assert.equal(compiler.ctrl(1, 0n, 22), 1n, 'cross-PC template not hit');
    assert.equal(compiler.ctrl(1, 0n, 26), 1n, 'codegen not skipped');
    assert(first.neutral.equals(second.neutral), 'module depends on entry PC');

    // Instantiate exactly the same neutral Module with two distinct bindings.
    const shared = { code: first.code };
    execute(shared, a, leaDelta);
    execute(shared, b, leaDelta);
    assert.throws(() => splitBinding(compiler.compile(a, code), b), /wrong entry binding/);
    assert.throws(() => instantiate(first.code, a, new WebAssembly.Global({ value: 'i32' }, 0)),
      WebAssembly.LinkError, 'i32 binding must be rejected');
    assert.throws(() => instantiate(first.code, a, new WebAssembly.Global({ value: 'i64', mutable: true }, a)),
      WebAssembly.LinkError, 'mutable binding must be rejected');
    const noGlobal = {};
    for (const imp of WebAssembly.Module.imports(first.code)) {
      (noGlobal[imp.module] ??= {})[imp.name] = imp.kind === 'memory'
        ? new WebAssembly.Memory({ address: 'i64', shared: true, initial: 128n, maximum: 128n })
        : imp.kind === 'function' ? () => { throw Error('unexpected call'); } : undefined;
    }
    assert.throws(() => new WebAssembly.Instance(first.code, noGlobal),
      err => err instanceof WebAssembly.LinkError || err instanceof TypeError,
      'missing binding must be rejected');

    // Verification recompiles at the new PC and compares the complete raw
    // module before the per-installation binding section is appended.
    assert.equal(compiler.ctrl(11, 0n, 1 | 2 | 4 | 8), 1n);
    const verified = splitBinding(compiler.compile(b, code), b);
    assert(first.neutral.equals(verified.neutral));
    assert.equal(compiler.ctrl(1, 0n, 27), 1n, 'fresh compilation differs');
    assert.equal(compiler.ctrl(1, 0n, 28), 0n, 'verification mismatch');

    // Same prefix except for the displacement: never reuse the old template.
    const mutated = Buffer.from(code);
    mutated[3] ^= 1;
    const hits = compiler.ctrl(1, 0n, 22);
    splitBinding(compiler.compile(b, mutated), b);
    assert.equal(compiler.ctrl(1, 0n, 22), hits, 'changed bytes reused a template');
    console.log('[PASS] PC global LEA displacement=' + disp + ' cross-PC hit and execution');
  }
} finally {
  compiler.close();
}
