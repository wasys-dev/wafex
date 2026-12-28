// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const compiler = createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[2])), {
  dispatch: true, memoryProvider: 'external', externalProfile: 'general', mem32Table32: true,
  multiblock: true,
});
try {
  // shl rsi,35; movabs rcx,32<<32; add rsi,rcx; shr rsi,32; jmp out
  const pc = 0x400000n;
  const code = Buffer.from('48c1e62348b900000000200000004801ce48c1ee20eb7f', 'hex');
  const {block, telemetry} = compiler.compile(pc, code, 64, 32);
  assert.equal(telemetry.decoded, 5);
  const memory = new WebAssembly.Memory({initial: 32, maximum: 32});
  const instance = instantiateMemoryBlock(new WebAssembly.Module(block), memory, {},
    {general: true, mem32Table32: true});
  const view = new DataView(memory.buffer);
  const frame = 4096;
  for (const input of [6n, 0n, 0x1fffffffn]) {
    view.setBigUint64(frame + 24, pc, true);
    view.setBigUint64(frame + 40, 123n, true);
    view.setBigUint64(frame + 80, input, true);
    view.setUint32(frame + 4112, 64, true);
    instance.exports.run(BigInt(frame));
    assert.equal(view.getBigUint64(frame + 80, true), BigInt.asUintN(32, input * 8n + 32n));
    assert.equal(view.getBigUint64(frame + 40, true), 32n << 32n);
  }
  console.log('SHIFT_CONSTANT_OK');
} finally {
  compiler.close();
}
