// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  FEX_AUDIO_ABI_VERSION,
  FEX_AUDIO_RING_HEADER_BYTES,
  FexAudioFormat,
  createAudioImports,
} from "../runtime/private-audio/AudioImports.js";

function writeRingBytes(memory, ringOffset, capacityBytes, payload) {
  const header = new DataView(memory.buffer, ringOffset, FEX_AUDIO_RING_HEADER_BYTES);
  const writePos = header.getUint32(0, true);
  const dataBase = ringOffset + FEX_AUDIO_RING_HEADER_BYTES;
  const start = (writePos % capacityBytes) >>> 0;
  const firstLen = Math.min(payload.length, capacityBytes - start);
  new Uint8Array(memory.buffer, dataBase + start, firstLen).set(payload.subarray(0, firstLen));
  if (firstLen < payload.length) {
    new Uint8Array(memory.buffer, dataBase, payload.length - firstLen).set(
      payload.subarray(firstLen),
    );
  }
  header.setUint32(0, (writePos + payload.length) >>> 0, true);
}

test("fex_audio_v1 stream_open, write_notify, wraparound, pause, underrun, and retire", () => {
  assert.equal(FEX_AUDIO_ABI_VERSION, 1);
  assert.equal(FEX_AUDIO_RING_HEADER_BYTES, 32);

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const events = [];
  const audio = createAudioImports({
    memory,
    onStreamOpen: (ev) => events.push(["open", ev]),
    onStreamWrite: (ev) => events.push(["write", ev]),
    onStreamPause: (ev) => events.push(["pause", ev]),
    onStreamClose: (ev) => events.push(["close", ev]),
  });
  const api = audio.imports.fex_audio_v1;

  // Invalid parameters
  assert.equal(api.stream_open(100, 2, FexAudioFormat.S16LE, 1024n, 64), -22);
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.S16LE, 1024n, 63), -22); // unaligned to 4B frame
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.S16LE, 0n, 64), -22);

  const ringOffset = 2048;
  const capacityBytes = 16; // 4 stereo S16LE frames
  const handle = api.stream_open(48000, 2, FexAudioFormat.S16LE, BigInt(ringOffset), capacityBytes);
  assert.equal(handle, 1);
  assert.equal(audio.getStream(handle).frameBytes, 4);

  // Write 3 frames (12 bytes)
  const p1 = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
  writeRingBytes(memory, ringOffset, capacityBytes, p1);
  assert.equal(api.stream_write_notify(handle, p1.length), 12);

  // Consume 2 frames (8 bytes), leaving read_pos=8, write_pos=12
  const r1 = audio.consumeFrames(handle, 2);
  assert.equal(r1.framesRead, 2);
  assert.equal(r1.underrun, false);
  assert.deepEqual(Array.from(r1.pcm), [1, 2, 3, 4, 5, 6, 7, 8]);

  // Write 3 more frames (12 bytes) -> wraps around capacityBytes=16
  const p2 = new Uint8Array([13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24]);
  writeRingBytes(memory, ringOffset, capacityBytes, p2);
  assert.equal(api.stream_write_notify(handle, p2.length), 16);

  // Pause blocks consumption without underrun
  assert.equal(api.stream_pause(handle, 1), 0);
  const rPaused = audio.consumeFrames(handle, 2);
  assert.equal(rPaused.framesRead, 0);
  assert.equal(rPaused.underrun, false);

  // Unpause and consume all 4 frames across wraparound, then request 1 more for underrun
  assert.equal(api.stream_pause(handle, 0), 0);
  const r2 = audio.consumeFrames(handle, 4);
  assert.equal(r2.framesRead, 4);
  assert.equal(r2.underrun, false);
  assert.deepEqual(Array.from(r2.pcm), [9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24]);

  const rUnder = audio.consumeFrames(handle, 2);
  assert.equal(rUnder.framesRead, 0);
  assert.equal(rUnder.underrun, true);
  assert.equal(audio.getStream(handle).underrunCount, 1);

  audio.retire();
  assert.equal(audio.getStream(handle), undefined);
  assert.equal(api.stream_close(handle), -9);
  assert.equal(events[events.length - 1][0], "close");
});
