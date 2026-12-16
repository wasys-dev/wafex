// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import {
  WASM_GPU_ABI_VERSION,
  WASM_GPU_RING_HEADER_BYTES,
  WASM_GPU_RING_MAGIC,
  copyStagingRange,
  createGpuImports,
  createStagingSlab,
} from "@wasys-dev/web-devices/gpu/gpu-imports.js";

function initRing(memory, ringAddr, ringBytes) {
  const dv = new DataView(memory.buffer, ringAddr, ringBytes);
  dv.setUint32(0, WASM_GPU_RING_MAGIC, true);
  dv.setUint32(4, WASM_GPU_ABI_VERSION, true);
  dv.setUint32(8, WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(12, ringBytes - WASM_GPU_RING_HEADER_BYTES, true);
  dv.setUint32(16, 0, true);
  dv.setUint32(20, 0, true);
  dv.setUint32(24, 0, true);
}

test("copyStagingRange rejects non-safe or overflowing offset/bytes", () => {
  const slab = createStagingSlab(64);
  const staging = new Uint8Array(16);
  assert.throws(() => copyStagingRange(slab, staging, -1, 4), RangeError);
  assert.throws(() => copyStagingRange(slab, staging, 0, -1), RangeError);
  assert.throws(() => copyStagingRange(slab, staging, 12, 8), RangeError);
  assert.throws(() => copyStagingRange(slab, staging, Number.MAX_SAFE_INTEGER, 1), RangeError);
  const empty = copyStagingRange(slab, staging, 16, 0);
  assert.equal(empty.byteLength, 0);
});

test("createGpuImports rejects BigInt pointer overflow and validates buffer_readback", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 2 });
  const ringAddr = 1024;
  const ringBytes = 1024;
  initRing(memory, ringAddr, ringBytes);

  const readData = new Uint8Array([1, 2, 3, 4]);
  const bridge = createGpuImports({
    memory,
    backend: {
      kind: "mock",
      createContext() {},
      destroyContext() {},
      executeBatch() {},
      readBuffer(bufferId, offset, size) {
        if (bufferId === 1 && offset === 0 && size === 4) return readData;
        return new Uint8Array(0);
      },
    },
  });
  const fns = bridge.imports.wasm_gpu;

  assert.equal(fns.context_create(1, BigInt(Number.MAX_SAFE_INTEGER), 4096, 4096n, 256), -22);
  const ctx = fns.context_create(1, BigInt(ringAddr), ringBytes, 4096n, 256);
  assert.ok(ctx > 0);

  // buffer_readback returns 0 on success and < 0 on error
  assert.equal(fns.buffer_readback(ctx, 1, 0n, 8192n, 4), 0);
  assert.deepEqual(new Uint8Array(memory.buffer, 8192, 4), readData);
  assert.equal(fns.buffer_readback(ctx, 1, BigInt(Number.MAX_SAFE_INTEGER), 8192n, 4), -22);
  assert.equal(fns.buffer_readback(ctx, 1, 0n, BigInt(memory.buffer.byteLength), 4), -22);
  assert.equal(fns.buffer_readback(ctx, 0, 0n, 8192n, 4), -22);
  assert.equal(fns.context_destroy(ctx), 0);
  bridge.retire();
});
