// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const usage = 'usage: node test/snapshot-indirect-call.mjs /path/to/compiler.wasm [--require-two-way]';
const args = process.argv.slice(2);
const requireTwoWay = args.includes('--require-two-way');
const wasmPath = args.find(arg => arg !== '--require-two-way');
if (!wasmPath) {
  console.error(usage);
  process.exitCode = 2;
} else {
  try {
    const result = run(readFileSync(wasmPath), requireTwoWay);
    console.log(JSON.stringify(result));
  } catch (error) {
    console.error(`snapshot-indirect-call: ${error?.stack ?? error}`);
    process.exitCode = 1;
  }
}

function run(compilerBytes, requireTwoWay) {
  const compilerModule = new WebAssembly.Module(compilerBytes);
  const compiler = createSnapshotCompiler(compilerModule, {
    dispatch: true,
    memoryProvider: 'external',
    externalProfile: 'general',
    collectMarkers: false,
  });

  try {
    const callPc = 0x400000n;
    const targetA = 0x501000n;
    const targetB = 0x502000n;
    const stackTop = 0x7000n;
    const frame = 0x1000;
    const epochAddress = 0x8000;
    const tailCacheAddress = 0x9000;

    // These offsets follow the FEXCore x86 CpuStateFrame layout used by
    // IRCompiler.cpp: CPUState.rip/gregs at 24/32; JITPointers at 1840;
    // MonoBackpatcherWrite and L2Pointer at 1920 and 3344 respectively.
    const state = {
      rip: 24,
      rax: 32,
      rsp: 32 + 4 * 8,
      monoBackpatcherWrite: 1920,
      l2Pointer: 3344,
      cooperativeDispatchBudget: 4112,
    };

    const compileResult = compiler.compile(callPc, Uint8Array.of(0xff, 0xd0), 1, 32, {
      tailChaining: true,
      mem32Table32: true,
    });
    assert(compileResult.block instanceof Uint8Array, 'FF D0 must produce an executable snapshot block');
    assert.equal(compileResult.telemetry.decoded, 1, 'fixture must compile exactly one indirect call');

    const memory = new WebAssembly.Memory({initial: 32, maximum: 32});
    const table = new WebAssembly.Table({element: 'anyfunc', initial: 8});
    const view = new DataView(memory.buffer);
    const resolverTargets = [];
    const targetCalls = [];
    const storeCalls = [];
    let currentEpoch = 1n;
    let slots = new Map([[targetA, 1], [targetB, 2]]);

    const getU64 = address => view.getBigUint64(Number(address), true);
    const setU64 = (address, value) => view.setBigUint64(Number(address), BigInt(value), true);
    const setU32 = (address, value) => view.setUint32(Number(address), value, true);

    const targetModule = new WebAssembly.Module(makeTargetModule([101, 202, 303, 404]));
    const targetExports = new WebAssembly.Instance(targetModule).exports;
    table.set(1, targetExports.target0);
    table.set(2, targetExports.target1);
    table.set(3, targetExports.target2);
    table.set(4, targetExports.target3);
    const outputLabels = new Map([
      [101n, 'A@epoch1'], [202n, 'B@epoch1'],
      [303n, 'A@epoch2'], [404n, 'B@epoch2'],
    ]);

    const runtime = {
      __indirect_function_table: table,
      WafexMemoryStore(address, value, frameArg, width) {
        assert.equal(Number(frameArg), frame, 'call stack store must carry the supplied frame');
        assert.equal(width, 8, '64-bit CALL must push one 8-byte return address');
        const stackAddress = Number(address);
        assert(stackAddress >= 0 && stackAddress + 8 <= memory.buffer.byteLength,
          'guest stack fixture must fit the imported memory');
        setU64(stackAddress, value);
        storeCalls.push({address: String(address), value: String(value), width});
      },
      WafexResolveTailTarget(frameArg) {
        assert.equal(Number(frameArg), frame, 'resolver must receive the supplied frame');
        const rip = getU64(frame + state.rip);
        resolverTargets.push(String(rip));
        return BigInt(slots.get(rip) ?? 0);
      },
    };

    const instance = instantiateMemoryBlock(
      new WebAssembly.Module(compileResult.block), memory, runtime,
      {general: true, tailChaining: true, mem32Table32: true},
    );
    const runBlock = instance.exports.run;
    assert.equal(typeof runBlock, 'function', 'compiled snapshot must export run');

    const epochValue = value => {
      currentEpoch = BigInt(value);
      setU64(epochAddress, currentEpoch);
      setU64(tailCacheAddress, currentEpoch);
      setU64(frame + state.monoBackpatcherWrite, epochAddress);
      setU64(frame + state.l2Pointer, tailCacheAddress);
    };
    epochValue(1n);

    function invoke(target, label, expectedOutput) {
      setU64(frame + state.rip, callPc);
      setU64(frame + state.rax, target);
      setU64(frame + state.rsp, stackTop);
      setU32(frame + state.cooperativeDispatchBudget, 64);
      const result = runBlock(BigInt(frame));
      assert.equal(result, BigInt(expectedOutput),
        `${label} must call the resolved table slot; got ${String(result)}, ` +
        `frame.rip=${String(getU64(frame + state.rip))}, ` +
        `frame.rax=${String(getU64(frame + state.rax))}, ` +
        `frame.rsp=${String(getU64(frame + state.rsp))}, resolverTargets=${JSON.stringify(resolverTargets)}, ` +
        `stackStores=${JSON.stringify(storeCalls)}`);
      assert.equal(outputLabels.get(result), label, `${label} must enter its controlled Wasm table target`);
      const rip = getU64(frame + state.rip);
      const rsp = getU64(frame + state.rsp);
      const returnAddress = getU64(rsp);
      targetCalls.push({label, rip: String(rip), rsp: String(rsp), returnAddress: String(returnAddress)});
      assert.equal(rip, target, `${label} must materialize target RIP in the frame`);
      assert.equal(rsp, stackTop - 8n, `${label} must materialize the decremented RSP in the frame`);
      assert.equal(returnAddress, callPc + 2n,
        `${label} must observe the CALL's exact return address`);
      return result;
    }

    const before = resolverTargets.length;
    invoke(targetA, 'A@epoch1', 101);
    invoke(targetB, 'B@epoch1', 202);
    invoke(targetA, 'A@epoch1', 101);
    invoke(targetB, 'B@epoch1', 202);
    const initialResolverCalls = resolverTargets.length - before;
    assert.equal(targetCalls.length, 4, 'all four A/B calls must execute through the real instance');
    assert.equal(storeCalls.length, 4, 'each guest CALL must push its return address');

    epochValue(2n);
    slots = new Map([[targetA, 3], [targetB, 4]]);
    const beforeInvalidation = resolverTargets.length;
    invoke(targetA, 'A@epoch2', 303);
    invoke(targetB, 'B@epoch2', 404);
    const invalidationResolverCalls = resolverTargets.length - beforeInvalidation;
    assert.equal(targetCalls.length, 6, 'post-epoch calls must enter the new targets');

    const twoWayObserved = initialResolverCalls === 2;
    const report = {
      mode: 'external-general-tail-chaining-mem32-table32',
      guestBytes: 'ffd0',
      decoded: compileResult.telemetry.decoded,
      initialTargetOrder: targetCalls.slice(0, 4).map(call => call.label),
      initialResolverTargets: resolverTargets.slice(0, initialResolverCalls),
      initialResolverCalls,
      singleWayAlternatingBaselineCalls: 4,
      twoWayObserved,
      epochAfterInvalidation: String(currentEpoch),
      invalidationResolverCalls,
      postInvalidationTargets: targetCalls.slice(4).map(call => call.label),
      stackStores: storeCalls.length,
      ripRspAndReturnAddressVerified: true,
    };
    if (requireTwoWay) {
      assert(twoWayObserved,
        `expected A/B/A/B to resolve twice with a two-way cache; observed ${initialResolverCalls} resolver calls`);
    }
    return report;
  } finally {
    compiler.close();
  }
}

function uleb(value) {
  const result = [];
  do {
    const rest = Math.floor(value / 128);
    result.push((value % 128) | (rest ? 0x80 : 0));
    value = rest;
  } while (value);
  return result;
}

function sleb(value) {
  const result = [];
  let more = true;
  while (more) {
    let byte = value & 0x7f;
    value >>= 7;
    const sign = (byte & 0x40) !== 0;
    more = !((value === 0 && !sign) || (value === -1 && sign));
    if (more) byte |= 0x80;
    result.push(byte);
  }
  return result;
}

function section(id, payload) {
  return [id, ...uleb(payload.length), ...payload];
}

function makeTargetModule(outputs) {
  const bytes = [0, 97, 115, 109, 1, 0, 0, 0];
  bytes.push(...section(1, [1, 0x60, 1, 0x7e, 1, 0x7e]));
  bytes.push(...section(3, [outputs.length, ...outputs.map(() => 0)]));
  const exports = [outputs.length];
  for (let i = 0; i < outputs.length; i++) {
    const name = new TextEncoder().encode(`target${i}`);
    exports.push(name.length, ...name, 0, i);
  }
  bytes.push(...section(7, exports));
  const code = [outputs.length];
  for (const output of outputs) {
    const body = [0, 0x42, ...sleb(output), 0x0b];
    code.push(...uleb(body.length), ...body);
  }
  bytes.push(...section(10, code));
  return Uint8Array.from(bytes);
}
