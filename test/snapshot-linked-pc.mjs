// SPDX-License-Identifier: MIT
// Real linked JIT differential: independently compile at A and B, then execute
// A's parameterized module with B's frame and compare the complete frame with
// an ordinary B compilation. Requires the snapshot compiler's memory64 host.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler, createSnapshotCompilerAsync, createSnapshotImports} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';
import {canReuseLinkedGuestPC} from '../runtime/linked-guest-pc.mjs';

const compilerOptions = {dispatch:true, memoryProvider:'external', externalProfile:'general', sharedMemory:true};
const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[2])), compilerOptions);
const reference = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[3])), compilerOptions);
const linked = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[2])),
  {...compilerOptions, linkedBlockReuse:true, collectMarkers:false});
const a = 0x400100n, b = 0x123450100n;
const opts = {memoryPages:1, mem32Table32:false};
const execute = (block, pc, budget, options = {}) => {
  const {tailChaining = false, mem32Table32 = false} = options;
  const memory = mem32Table32
    ? new WebAssembly.Memory({shared:true, initial:1, maximum:1})
    : new WebAssembly.Memory({address:'i64', shared:true, initial:1n, maximum:1n});
  const frame = new DataView(memory.buffer, 0, 4160);
  frame.setBigUint64(24, pc, true); // State.rip is the entry base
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
    const initial = linked.linkedReuseStats.hits;
    linked.compile(a, bytes, 1, 1, {...flags, relocatablePC:true});
    const replay = linked.compile(b, bytes, 1, 1, {...flags, relocatablePC:true});
    assert.equal(linked.linkedReuseStats.hits, initial + 1);
    assert.equal(replay.telemetry.linkedReuse, true);
    assert.equal(replay.relocatablePC.entryPC, b);
    assert.equal(linked.getLastDecodedBytes(), bytes.length);
    assert.equal(linked.getUsedBranchPage(), 0n);
    for (const budget of [0, 1, 32]) {
      const actual = execute(first.block, b, budget, flags);
      assert.deepEqual(actual, execute(ordinary.block, b, budget, flags));
      assert.deepEqual(execute(replay.block, b, budget, flags), actual);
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
    assert.equal(observed.relocatablePC, undefined);
  }
  // RIP as data, a memory load, an immediate, indirect exit and a call must
  // retain the ordinary module, without a relocation proof.
  for (const [hex, count] of [
    ['488d0500000000', 1], ['488b0500000000', 1], ['48b80100000000000000', 1],
    ['ffe0', 1], ['e800000000', 1],
  ]) {
    const bytes = Buffer.from(hex, 'hex');
    const requested = compiler.compile(a, bytes, count, 1, {relocatablePC:true});
    const ordinary = reference.compile(a, bytes, count, 1);
    assert.equal(requested.relocatablePC, null, hex);
    assert.deepEqual(requested.block, ordinary.block, 'fallback changed: '+hex);
    const observed = compiler.compile(a, bytes, count, 1, {observeLinkedPC:true});
    assert.notEqual(observed.linkedPCObservation, 'proven', hex);
    assert.deepEqual(observed.block, ordinary.block, 'observation changed: '+hex);
  }
  // Exercise the actual opt-in cache, not just the proof predicate. The
  // ordinary compiler remains independent of both cached compilations.
  {
    const bytes = Buffer.from('4889d84889d1', 'hex');
    const checkFrame = (result, pc, input, limit) => {
      const ordinary = reference.compile(pc, input, limit, 1);
      assert(result.block, 'linked compilation must produce a block');
      for (const budget of [0, 1, 32]) {
        assert.deepEqual(execute(result.block, pc, budget), execute(ordinary.block, pc, budget),
          'linked frame differs at '+pc.toString(16)+' limit='+limit+' budget='+budget);
      }
    };
    const initialHits = linked.linkedReuseStats.hits;
    const first = linked.compile(a, bytes, 1, 1, {relocatablePC:true});
    assert.equal(linked.linkedReuseStats.hits, initialHits, 'first request cannot hit');
    checkFrame(first, a, bytes, 1);
    const rebased = linked.compile(b, Buffer.from(bytes), 1, 1, {relocatablePC:true});
    assert.equal(linked.linkedReuseStats.hits, initialHits + 1, 'different PC must actually replay');
    checkFrame(rebased, b, bytes, 1);

    const changed = Buffer.from('4889c84889d1', 'hex');
    const beforeBytes = linked.linkedReuseStats.hits;
    checkFrame(linked.compile(b, changed, 1, 1, {relocatablePC:true}), b, changed, 1);
    assert.equal(linked.linkedReuseStats.hits, beforeBytes, 'changed bytes must not replay');

    // Re-prime the original bytes so the limit check cannot pass just because
    // the changed-byte request evicted the original entry.
    checkFrame(linked.compile(a, bytes, 1, 1, {relocatablePC:true}), a, bytes, 1);
    const beforeLimit = linked.linkedReuseStats.hits;
    checkFrame(linked.compile(b, bytes, 2, 1, {relocatablePC:true}), b, bytes, 2);
    assert.equal(linked.linkedReuseStats.hits, beforeLimit, 'changed limit must not replay');
  }
  console.log('SNAPSHOT_LINKED_PC_OK', JSON.stringify(linked.linkedReuseStats));
} finally {
  compiler.close();
  reference.close();
  linked.close();
  assert.equal(linked.linkedReuseStats.bytes, 0);
  assert.equal(linked.linkedReuseStats.entries, 0);
}

// Exercise the actual host callback, including the copy from shared memory
// and the decoded extent consumed by the Linux adapter.
const browser = await createSnapshotCompilerAsync(new WebAssembly.Module(readFileSync(process.argv[2])),
  {...compilerOptions, linkedBlockReuse:true, collectMarkers:false});
try {
  const memory = new WebAssembly.Memory({initial:1, maximum:1, shared:true});
  const imports = createSnapshotImports(browser, () => memory);
  const snapshot = Uint8Array.of(0x48,0x89,0xd8);
  const run = (pc) => {
    new Uint8Array(memory.buffer,128,snapshot.length).set(snapshot);
    const size=imports.compile_snapshot(pc,128n,snapshot.length,32n,256n,65000,1);
    assert(size>8);
    assert.equal(new DataView(memory.buffer).getUint32(32,true),1);
    assert.equal(imports.take_consumed_bytes(),3);
    return new Uint8Array(memory.buffer,256,size).slice();
  };
  const original=run(a);
  assert.deepEqual(run(b),original);
  assert.equal(browser.linkedReuseStats.hits,1);
  snapshot[2]=0xc8;
  assert.notDeepEqual(run(b),original);
  assert.equal(browser.linkedReuseStats.hits,1);
  console.log('LINKED_ASYNC_IMPORT_OK', JSON.stringify(browser.linkedReuseStats));
} finally {
  browser.close();
  assert.equal(browser.linkedReuseStats.bytes,0);
}
