// SPDX-License-Identifier: MIT
// Run with: node test/wasm-unsigned-vector-gt.mjs
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

function uleb(value) {
  const bytes = [];
  do {
    let byte = value & 0x7f;
    value >>>= 7;
    if (value !== 0) byte |= 0x80;
    bytes.push(byte);
  } while (value !== 0);
  return bytes;
}

function sleb(value) {
  const bytes = [];
  let more = true;
  while (more) {
    let byte = value & 0x7f;
    value >>= 7;
    const sign = (byte & 0x40) !== 0;
    more = !((value === 0 && !sign) || (value === -1 && sign));
    if (more) byte |= 0x80;
    bytes.push(byte);
  }
  return bytes;
}

function section(id, payload) {
  return [id, ...uleb(payload.length), ...payload];
}

function wasmName(value) {
  const bytes = [...Buffer.from(value, 'utf8')];
  return [...uleb(bytes.length), ...bytes];
}

const instructions = [];
function loadVector(address) {
  instructions.push(0x41, ...sleb(address), 0xfd, 0x00, 0x04, 0x00); // i32.const; v128.load align=16, offset=0
}
function storeVector() {
  instructions.push(0xfd, 0x0b, 0x04, 0x00); // v128.store align=16, offset=0
}
function compareVectors(lhs, rhs, output, opcode) {
  instructions.push(0x41, ...sleb(output));
  loadVector(lhs);
  loadVector(rhs);
  instructions.push(0xfd, opcode);
  storeVector();
}

compareVectors(0, 16, 96, 0x28);   // i8x16.gt_u
compareVectors(32, 48, 112, 0x32); // i16x8.gt_u
compareVectors(64, 80, 128, 0x3c); // i32x4.gt_u
const body = [0x00, ...instructions, 0x0b]; // no locals; end
const codePayload = [1, ...uleb(body.length), ...body];
const wasmBytes = Uint8Array.from([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  ...section(1, [1, 0x60, 0, 0]), // one () -> () type
  ...section(3, [1, 0]),          // one function, type 0
  ...section(5, [1, 0, 1]),       // one-page memory
  ...section(7, [
    2,
    ...wasmName('run'), 0x00, 0x00,
    ...wasmName('memory'), 0x02, 0x00,
  ]),
  ...section(10, codePayload),
]);

const input = new Uint8Array(96);
const view = new DataView(input.buffer);
const putLanes = (offset, values, bits) => {
  values.forEach((value, lane) => {
    const byteOffset = offset + lane * (bits / 8);
    if (bits === 8) view.setUint8(byteOffset, value);
    else if (bits === 16) view.setUint16(byteOffset, value, true);
    else view.setUint32(byteOffset, value, true);
  });
};

putLanes(0, [0, 255, 127, 128, 255, 1, 2, 128, 0, 255, 127, 128, 255, 1, 2, 128], 8);
putLanes(16, [0, 0, 128, 127, 255, 2, 1, 0, 1, 255, 127, 128, 0, 0, 2, 255], 8);
putLanes(32, [0, 65535, 32767, 32768, 65535, 1, 32768, 0], 16);
putLanes(48, [0, 0, 32768, 32767, 65535, 2, 0, 65535], 16);
putLanes(64, [0, 0xffffffff, 0x7fffffff, 0x80000000], 32);
putLanes(80, [0, 0, 0x80000000, 0x7fffffff], 32);

const instance = new WebAssembly.Instance(new WebAssembly.Module(wasmBytes));
assert.equal(typeof instance.exports.run, 'function');
const memoryBytes = new Uint8Array(instance.exports.memory.buffer);
memoryBytes.set(input);
instance.exports.run();
const wasmResult = memoryBytes.slice(96, 144);

const nativeReference = String.raw`
#include <stdint.h>
#include <stdio.h>
int main(void) {
  uint8_t in[96], out[48] = {0};
  if (fread(in, 1, sizeof(in), stdin) != sizeof(in)) return 2;
  for (unsigned lane = 0; lane < 16; ++lane) {
    if (in[lane] > in[16 + lane]) out[lane] = 0xff;
  }
  for (unsigned lane = 0; lane < 8; ++lane) {
    unsigned offset = lane * 2;
    uint16_t lhs = (uint16_t)in[32 + offset] | ((uint16_t)in[33 + offset] << 8);
    uint16_t rhs = (uint16_t)in[48 + offset] | ((uint16_t)in[49 + offset] << 8);
    if (lhs > rhs) out[16 + offset] = out[17 + offset] = 0xff;
  }
  for (unsigned lane = 0; lane < 4; ++lane) {
    unsigned offset = lane * 4;
    uint32_t lhs = (uint32_t)in[64 + offset] | ((uint32_t)in[65 + offset] << 8) |
                   ((uint32_t)in[66 + offset] << 16) | ((uint32_t)in[67 + offset] << 24);
    uint32_t rhs = (uint32_t)in[80 + offset] | ((uint32_t)in[81 + offset] << 8) |
                   ((uint32_t)in[82 + offset] << 16) | ((uint32_t)in[83 + offset] << 24);
    if (lhs > rhs) for (unsigned byte = 0; byte < 4; ++byte) out[32 + offset + byte] = 0xff;
  }
  return fwrite(out, 1, sizeof(out), stdout) == sizeof(out) ? 0 : 3;
}
`;

const tempDir = fs.mkdtempSync(path.join(os.tmpdir(), 'wafex-unsigned-vector-gt-'));
try {
  const nativePath = path.join(tempDir, 'reference');
  const compiler = spawnSync(process.env.CC || 'cc', ['-std=c11', '-O2', '-x', 'c', '-', '-o', nativePath], {
    input: nativeReference,
    encoding: 'utf8',
  });
  assert.equal(compiler.status, 0, `native reference compile failed: ${compiler.stderr}`);
  const reference = spawnSync(nativePath, [], { input, encoding: null });
  assert.equal(reference.status, 0, `native reference failed: ${reference.stderr}`);
  assert.deepEqual(wasmResult, Uint8Array.from(reference.stdout));
} finally {
  fs.rmSync(tempDir, { recursive: true, force: true });
}

assert.equal(wasmResult[2], 0x00, '0x7f is not greater than 0x80 as unsigned i8');
assert.equal(wasmResult[3], 0xff, '0x80 is greater than 0x7f as unsigned i8');
assert.equal(wasmResult[20], 0x00, '0x7fff is not greater than 0x8000 as unsigned i16');
assert.equal(wasmResult[22], 0xff, '0x8000 is greater than 0x7fff as unsigned i16');
assert.equal(wasmResult[40], 0x00, '0x7fffffff is not greater than 0x80000000 as unsigned i32');
assert.equal(wasmResult[44], 0xff, '0x80000000 is greater than 0x7fffffff as unsigned i32');
console.log('Node WebAssembly unsigned vector compare boundaries match native C reference');
