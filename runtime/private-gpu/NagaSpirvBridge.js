// SPDX-License-Identifier: MIT

/**
 * Instantiate the zero-dependency naga-spv-wgsl Wasm module and return a
 * synchronous `nagaCompile(spvBytes)` callback compatible with
 * `compileSpirvToWgsl({ nagaCompile })`.
 *
 * @param {Uint8Array | ArrayBuffer} wasmBytes
 * @returns {(spvBytes: Uint8Array | ArrayBufferView | ArrayBuffer, _info?: unknown) => string}
 */
export function createNagaSpirvCompiler(wasmBytes) {
  const bytes = wasmBytes instanceof Uint8Array
    ? wasmBytes
    : new Uint8Array(wasmBytes);
  const mod = new WebAssembly.Module(bytes);
  const instance = new WebAssembly.Instance(mod, {});
  const { memory, alloc, dealloc, spv_to_wgsl } = instance.exports;

  if (
    !(memory instanceof WebAssembly.Memory) ||
    typeof alloc !== "function" ||
    typeof dealloc !== "function" ||
    typeof spv_to_wgsl !== "function"
  ) {
    throw new TypeError("NagaSpirvBridge: invalid naga-spv-wgsl Wasm exports");
  }

  const decoder = new TextDecoder("utf-8");

  return function nagaCompile(spvBytes, _info) {
    let spv;
    if (spvBytes instanceof Uint8Array) {
      spv = spvBytes;
    } else if (ArrayBuffer.isView(spvBytes)) {
      spv = new Uint8Array(spvBytes.buffer, spvBytes.byteOffset, spvBytes.byteLength);
    } else if (spvBytes instanceof ArrayBuffer) {
      spv = new Uint8Array(spvBytes);
    } else {
      throw new TypeError("nagaCompile: expected Uint8Array or ArrayBuffer");
    }

    if (spv.byteLength === 0) {
      throw new RangeError("nagaCompile: empty SPIR-V input");
    }

    const inPtr = alloc(spv.byteLength) >>> 0;
    const scratchPtr = alloc(8) >>> 0;
    if (inPtr === 0 || scratchPtr === 0) {
      if (inPtr !== 0) dealloc(inPtr, spv.byteLength);
      if (scratchPtr !== 0) dealloc(scratchPtr, 8);
      throw new Error("nagaCompile: Wasm allocation failed");
    }

    let rc;
    let outPtr = 0;
    let outLen = 0;
    try {
      new Uint8Array(memory.buffer, inPtr, spv.byteLength).set(spv);
      rc = spv_to_wgsl(inPtr, spv.byteLength, scratchPtr, (scratchPtr + 4) >>> 0);
      const dv = new DataView(memory.buffer);
      outPtr = dv.getUint32(scratchPtr, true);
      outLen = dv.getUint32(scratchPtr + 4, true);
    } finally {
      dealloc(inPtr, spv.byteLength);
      dealloc(scratchPtr, 8);
    }

    let text = "";
    if (outPtr !== 0 && outLen > 0) {
      try {
        text = decoder.decode(new Uint8Array(memory.buffer, outPtr, outLen));
      } finally {
        dealloc(outPtr, outLen);
      }
    }

    if (rc !== 0) {
      throw new Error(text || `naga spv_to_wgsl failed with code ${rc}`);
    }
    return text;
  };
}
