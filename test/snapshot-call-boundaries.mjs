// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';

const module = new WebAssembly.Module(readFileSync(process.argv[2]));
const compiler = createSnapshotCompiler(module, {
  dispatch:true, memoryProvider:'external', externalProfile:'general',
  mem32Table32:true, multiblock:true, branchPage:true,
});
function compile(hex, limit, compat32=false) {
  return compiler.compile(0x400000n, Buffer.from(hex, 'hex'), limit, 8192,
    {tailChaining:true, compat32});
}
try {
  // 48 is a REX.W prefix in long mode and DEC EAX in compatibility mode.
  for (const compat of [false, true, false]) {
    const result = compile('4801c8eb00', 4, compat);
    assert.deepEqual(result.telemetry?.markers, compat ? [0, 1, 3] : [0, 3]);
    assert(WebAssembly.validate(result.block));
  }
  console.log('SINGLE_BLOCK_MODE_SWITCH_OK');

  // NOP; MOVABS RAX,imm64. The last five bytes look like a cross-page call.
  const literal = compile('9048b8000000e800100000', 2);
  assert.equal(literal.needBranchPage, undefined);
  assert.deepEqual(literal.telemetry?.markers, [0, 1]);
  assert(WebAssembly.validate(literal.block));
  // An actual call at the same offset must request its target and still
  // compile normally when the dispatcher declines the speculative grant.
  const caller = '909090909090e800100000c3';
  const pending = compile(caller, 16);
  assert.deepEqual(pending, {needBranchPage:0x401000n});
  const fallback = compiler.compile(0x400000n, Buffer.from(caller,'hex'), 16, 8192,
    {tailChaining:true, branchPage:false});
  assert(WebAssembly.validate(fallback.block));
  // CALL rel32; ADD eax,1; RET. The leaf is MOV eax,42; RET.
  // Reuse the same PC on short and long slices, including a staged second page.
  for (const crossPage of [false, true]) {
    const leaf = 'b82a000000c3';
    const code = crossPage ? 'e8fb0f000083c001c3' : 'e80400000083c001c3' + leaf;
    for (const budget of [4, 64, 2]) {
      if (crossPage) {
        assert.deepEqual(compile(code, budget), {needBranchPage:0x401000n});
        compiler.stageBranchPage(0x401000n, Buffer.from(leaf, 'hex'));
      }
      const result = compile(code, budget);
      assert(WebAssembly.validate(result.block));
      const decoded = result.telemetry.decoded;
      assert(decoded > 0 && decoded <= budget);
      if (budget === 64) assert.equal(decoded, 5, 'caller, leaf and continuation should still link');
      // FEX may already decode the fallthrough and a local call target as
      // ordinary blocks. The short-slice contract is the total bound above,
      // not a one-instruction region.
      if (crossPage && budget === 64) assert.equal(compiler.getUsedBranchPage(), 0x401000n);
      console.log('CALL_BUDGET_OK', {crossPage, budget, decoded});
    }
  }
  console.log('SNAPSHOT_CALL_BOUNDARIES_OK');
} finally {
  compiler.close();
}
