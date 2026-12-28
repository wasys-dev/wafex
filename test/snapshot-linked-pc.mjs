// SPDX-License-Identifier: MIT
// Real linked JIT differential: independently compile at A and B, then execute
// A's parameterized module with B's frame and compare the complete frame with
// an ordinary B compilation. Requires the snapshot compiler's memory64 host.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';
import {canReuseLinkedGuestPC} from '../runtime/linked-guest-pc.mjs';

const compilerOptions = {dispatch:true, memoryProvider:'external', externalProfile:'general', sharedMemory:true};
const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[2])), compilerOptions);
const reference = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[3])), compilerOptions);
const a = 0x400100n, b = 0x123450100n;
const opts = {memoryPages:1, mem32Table32:false};
const execute = (block, pc, budget, options = {}) => {
  const {tailChaining = false, mem32Table32 = false, nzcv = 0} = options;
  const memory = mem32Table32
    ? new WebAssembly.Memory({shared:true, initial:1, maximum:1})
    : new WebAssembly.Memory({address:'i64', shared:true, initial:1n, maximum:1n});
  const frame = new DataView(memory.buffer, 0, 4160);
  frame.setBigUint64(24, pc, true); // State.rip is the entry base
  frame.setUint32(1008 + 24, nzcv, true); // State.flags[RFLAG_NZCV_LOC]
  frame.setUint32(4112, budget, true); // CooperativeDispatchBudget
  for (let i = 0; i < 16; ++i) frame.setBigUint64(32 + i * 8, 0x1122334400000000n + BigInt(i), true);
  const calls = [];
  const runtime = tailChaining ? {
    __indirect_function_table:new WebAssembly.Table({element:'anyfunc', initial:1}),
    WafexResolveTailTarget(frameArg) {
      assert.equal(frameArg, 0n);
      calls.push(frame.getBigUint64(24, true));
      return 0n; // miss: return to the dispatcher
    },
  } : {};
  const instance = instantiateMemoryBlock(new WebAssembly.Module(block), memory, runtime,
    {general:true, tailChaining, mem32Table32});
  const reason = instance.exports.run(0n);
  return {reason, calls, frame:Buffer.from(new Uint8Array(memory.buffer, 0, 4160))};
};
try {
  // Two register moves plus a relative jump, and a straight fallthrough.
  for (const [hex, count, offset] of [
    ['4889d84889d1eb04', 3, 12n],
    ['4889d8', 1, 3n],
    ['4889d8ebf9', 2, -2n],
  ]) {
    const bytes = Buffer.from(hex, 'hex');
    const first = compiler.compile(a, bytes, count, 1, {relocatablePC:true});
    const second = compiler.compile(b, bytes, count, 1, {relocatablePC:true});
    assert.equal(first.relocatablePC?.exitOffset, offset, hex);
    assert.equal(second.relocatablePC?.exitOffset, offset, hex);
    assert.deepEqual(first.block, second.block, 'independent PC compilations must be identical: '+hex);
    assert(canReuseLinkedGuestPC(first.relocatablePC, bytes, b, Buffer.from(bytes), opts));
    const ordinary = reference.compile(b, bytes, count, 1);
    assert.deepEqual(compiler.compile(b, bytes, count, 1).block, ordinary.block,
      'ordinary JIT differs from fixed main compiler: '+hex);
    for (const budget of [0, 1, 32]) {
      assert.deepEqual(execute(first.block, b, budget), execute(ordinary.block, b, budget),
        'rebased execution differs: '+hex+' budget='+budget);
    }
    const changed = Buffer.from(bytes);
    changed[changed.length - 1] ^= 1;
    assert(!canReuseLinkedGuestPC(first.relocatablePC, bytes, b, changed, opts));
    assert(!canReuseLinkedGuestPC(first.relocatablePC, bytes, 0x400fffn, bytes, opts));
    assert(!canReuseLinkedGuestPC(first.relocatablePC, bytes, b + 1n, bytes, opts));
    assert(!canReuseLinkedGuestPC(first.relocatablePC, bytes, b, bytes, {...opts, memoryPages:2}));
    assert(!canReuseLinkedGuestPC(first.relocatablePC, bytes, b, bytes, {...opts, mem32Table32:true}));
  }
  // Both arms are in the decoded page; one jumps out and the other falls
  // through. The second case computes flags from two GPRs before branching.
  for (const [hex, count, minExit, maxExit] of [
    ['74054889d8eb0b4889d1', 4, 10n, 18n],
    ['4839d874054889d1eb0b4889d3', 5, 13n, 21n],
  ]) {
    const bytes = Buffer.from(hex, 'hex');
    const flags = {multiblock:true, hoistFastMem:true, tailChaining:true, mem32Table32:true};
    const first = compiler.compile(a, bytes, count, 1, {...flags, relocatablePC:true});
    const second = compiler.compile(b, bytes, count, 1, {...flags, relocatablePC:true});
    assert.equal(first.relocatablePC?.multiExit, true, hex);
    assert.equal(first.relocatablePC.exitMinOffset, minExit, hex);
    assert.equal(first.relocatablePC.exitMaxOffset, maxExit, hex);
    if (!first.block.equals(second.block)) {
      console.error('LINKED_PC_DIFF_A '+first.block.toString('base64'));
      console.error('LINKED_PC_DIFF_B '+second.block.toString('base64'));
    }
    assert.deepEqual(first.block, second.block, 'independent multi-block compilation: '+hex);
    assert(canReuseLinkedGuestPC(first.relocatablePC, bytes, b, bytes, {memoryPages:1, ...flags}));
    assert(!canReuseLinkedGuestPC({...first.relocatablePC, exitMaxOffset:4095n}, bytes, b, bytes, {memoryPages:1, ...flags}));
    const ordinary = reference.compile(b, bytes, count, 1, flags);
    for (const nzcv of [0, 1 << 30]) for (const budget of [0, 1, 32]) {
      assert.deepEqual(execute(first.block, b, budget, {...flags, nzcv}),
        execute(ordinary.block, b, budget, {...flags, nzcv}), 'multi-block execution: '+hex);
    }
  }
  // Literal operands of register-only instructions do not change with the
  // guest PC. Check independent compilation and actual frame/flag effects.
  for (const [hex, count] of [
    ['4883c001', 1], ['4883f801', 1], ['4883e0f0', 1],
    ['4883e801', 1], ['4883f001', 1], ['b801000000', 1],
    ['4883c0014889d8', 2],
  ]) {
    const bytes = Buffer.from(hex, 'hex');
    const flags = {multiblock:true, hoistFastMem:true, tailChaining:true, mem32Table32:true};
    const first = compiler.compile(a, bytes, count, 1, {...flags, relocatablePC:true});
    const second = compiler.compile(b, bytes, count, 1, {...flags, relocatablePC:true});
    assert(first.relocatablePC, 'literal proof: '+hex);
    assert(second.relocatablePC, 'second literal proof: '+hex);
    assert.deepEqual(first.block, second.block, 'literal module: '+hex);
    const ordinary = reference.compile(b, bytes, count, 1, flags);
    for (const nzcv of [0, 1 << 30]) for (const budget of [0, 1, 32]) {
      assert.deepEqual(execute(first.block, b, budget, {...flags, nzcv}),
        execute(ordinary.block, b, budget, {...flags, nzcv}), 'literal execution: '+hex);
    }
  }
  // RIP-relative LEA only computes an address. The generated value must use
  // the runtime entry, including signed displacement, and never access memory.
  for (const [hex, reg, disp] of [
    ['488d0500000000', 0, 0n], ['4c8d0dffffffff', 9, -1n],
    ['4c8d3d00000080', 15, -2147483648n], ['488d1dffffff7f', 3, 2147483647n],
  ]) {
    const bytes = Buffer.from(hex, 'hex');
    const flags = {multiblock:true, hoistFastMem:true, tailChaining:true, mem32Table32:true};
    const first = compiler.compile(a, bytes, 1, 1, {...flags, relocatablePC:true});
    const second = compiler.compile(b, bytes, 1, 1, {...flags, relocatablePC:true});
    assert.equal(first.relocatablePC?.exitOffset, 7n, 'LEA proof: '+hex);
    assert.equal(second.relocatablePC?.exitOffset, 7n, 'second LEA proof: '+hex);
    assert.deepEqual(first.block, second.block, 'LEA module: '+hex);
    assert(canReuseLinkedGuestPC(first.relocatablePC, bytes, b, bytes, {memoryPages:1, ...flags}));
    const ordinary = reference.compile(b, bytes, 1, 1, flags);
    for (const budget of [0, 1, 32]) {
      const actual = execute(first.block, b, budget, flags);
      assert.deepEqual(actual, execute(ordinary.block, b, budget, flags), 'LEA frame: '+hex);
      if (budget === 32) assert.equal(actual.frame.readBigUInt64LE(32 + reg * 8),
        BigInt.asUintN(64, b + 7n + disp), 'LEA result: '+hex);
    }
  }
  // A PC-derived value, a guest store, or an indirect exit in either arm
  // invalidates the whole graph, even if the other arm is otherwise safe.
  for (const hex of ['74054889d8eb0b488d0d00000000', '74054889d8eb0b488901', '74054889d8eb0bffe0']) {
    const bytes = Buffer.from(hex, 'hex');
    const flags = {multiblock:true, hoistFastMem:true, tailChaining:true};
    const requested = compiler.compile(a, bytes, 4, 1, {...flags, relocatablePC:true});
    assert.equal(requested.relocatablePC, null, hex);
    assert.deepEqual(requested.block, reference.compile(a, bytes, 4, 1, flags).block, hex);
  }
  // Keep the production configuration intact. A relocated block must still
  // use the tail resolver with the actual successor PC.
  {
    const flags = {mem32Table32:true, tailChaining:true, multiblock:true, hoistFastMem:true, branchPage:true};
    const bytes = Buffer.from('4889d8', 'hex');
    const first = compiler.compile(a, bytes, 1, 1, {...flags, relocatablePC:true});
    const second = compiler.compile(b, bytes, 1, 1, {...flags, relocatablePC:true});
    assert.equal(first.relocatablePC?.exitOffset, 3n);
    assert.equal(second.relocatablePC?.exitOffset, 3n);
    assert.deepEqual(first.block, second.block);
    assert(canReuseLinkedGuestPC(first.relocatablePC, bytes, b, bytes, {memoryPages:1, ...flags}));
    assert(!canReuseLinkedGuestPC(first.relocatablePC, bytes, b, bytes, opts));
    const ordinary = reference.compile(b, bytes, 1, 1, flags);
    for (const budget of [0, 1, 32]) {
      const actual = execute(first.block, b, budget, flags);
      assert.deepEqual(actual, execute(ordinary.block, b, budget, flags));
      if (budget === 32) assert.deepEqual(actual.calls, [b + 3n]);
    }
  }
  // Observation must preserve the exact ordinary output, including when the
  // production-style multiblock, fast-memory and tail options are enabled.
  const mov = Buffer.from('4889d8', 'hex');
  for (const flags of [{}, {multiblock:true, hoistFastMem:true, tailChaining:true}]) {
    const ordinary = reference.compile(a, mov, 1, 1, flags);
    assert.deepEqual(compiler.compile(a, mov, 1, 1, flags).block, ordinary.block);
    const observed = compiler.compile(a, mov, 1, 1, {...flags, observeLinkedPC:true});
    assert.deepEqual(observed.block, ordinary.block);
    assert(['proven','invalidExtent','notSingleBlock','unsupportedIR','unsafeExit']
      .includes(observed.linkedPCObservation));
    if (!flags.multiblock) assert.equal(observed.linkedPCObservation, 'proven');
    if (!flags.multiblock) assert.deepEqual(observed.linkedPCShape, {
      blocks:1, jumps:0, conditionalJumps:0, exits:1, callExits:0, returnExits:0, firstUnsupportedOp:null,
    });
    assert.equal(observed.relocatablePC, undefined);
  }
  // Observation does not change the ordinary branch module. Jump topology is
  // reported separately from data ops.
  {
    const bytes = Buffer.from('74034889d84889d1', 'hex'); // jz +3; mov rax,rbx; mov rcx,rdx
    const flags = {multiblock:true, hoistFastMem:true, tailChaining:true};
    const ordinary = reference.compile(a, bytes, 3, 1, flags);
    const observed = compiler.compile(a, bytes, 3, 1, {...flags, observeLinkedPC:true});
    assert.deepEqual(observed.block, ordinary.block);
    assert(observed.linkedPCShape.blocks >= 1);
    assert(observed.linkedPCShape.conditionalJumps + observed.linkedPCShape.exits >= 1);
    assert.notEqual(observed.linkedPCObservation, 'notChecked');
  }
  // RIP as data, a memory load, an immediate, indirect exit and a call must
  // retain the ordinary module, without a relocation proof.
  for (const [hex, count] of [
    ['8d0500000000', 1], ['488b0500000000', 1], ['48b80100000000000000', 1],
    ['ffe0', 1], ['e800000000', 1],
    ['b801000000ffe0', 2], ['4883c001488d0500000000', 2],
  ]) {
    const bytes = Buffer.from(hex, 'hex');
    const requested = compiler.compile(a, bytes, count, 1, {relocatablePC:true});
    const ordinary = reference.compile(a, bytes, count, 1);
    assert.equal(requested.relocatablePC, null, hex);
    assert.deepEqual(requested.block, ordinary.block, 'fallback changed: '+hex);
    const observed = compiler.compile(a, bytes, count, 1, {observeLinkedPC:true});
    assert.notEqual(observed.linkedPCObservation, 'proven', hex);
    assert(observed.linkedPCShape.blocks >= 1, hex);
    if (hex === '48b80100000000000000') {
      assert.match(observed.linkedPCShape.firstUnsupportedOp, /^(Inline)?Constant$/, hex);
    }
    assert.deepEqual(observed.block, ordinary.block, 'observation changed: '+hex);
  }
  console.log('SNAPSHOT_LINKED_PC_OK');
} finally {
  compiler.close();
  reference.close();
}
