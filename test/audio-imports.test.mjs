// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import {
  FEX_AUDIO_ABI_VERSION,
  FEX_AUDIO_RING_HEADER_BYTES,
  FexAudioFormat,
  createAudioImports,
} from "../runtime/private-audio/AudioImports.js";
import { createWebAudioPlayer } from "../runtime/private-audio/WebAudioPlayer.js";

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

test("PCM conversions read both parts of a wrapped memory64 ring above 4 GiB", (t) => {
  let memory;
  try {
    memory = new WebAssembly.Memory({ address: "i64", initial: 65537n, maximum: 65537n });
  } catch (error) {
    if (!(error instanceof TypeError || error instanceof RangeError)) throw error;
    return t.skip("engine cannot allocate a memory64 above 4 GiB");
  }
  const offset = 2 ** 32 + 4096;
  const cases = [
    [FexAudioFormat.S16LE, new Int16Array([16384, -8192])],
    [FexAudioFormat.S32LE, new Int32Array([2 ** 30, -(2 ** 29)])],
    [FexAudioFormat.F32LE, new Float32Array([0.5, -0.25])],
  ];
  for (const [format, pcm] of cases) {
    const received = [];
    const bridge = createAudioImports({ memory, onPcmChunk: ({ samples }) => received.push(...samples) });
    const api = bridge.imports.fex_audio_v1;
    const handle = api.stream_open(48000, 1, format, BigInt(offset), pcm.byteLength);
    assert.ok(handle > 0);
    const header = new DataView(memory.buffer, offset, FEX_AUDIO_RING_HEADER_BYTES);
    header.setUint32(0, pcm.BYTES_PER_ELEMENT, true);
    header.setUint32(4, pcm.BYTES_PER_ELEMENT, true);
    writeRingBytes(memory, offset, pcm.byteLength, new Uint8Array(pcm.buffer));
    assert.equal(api.stream_write_notify(handle, pcm.byteLength), pcm.byteLength);
    assert.deepEqual(received, [0.5, -0.25]);
    bridge.retire();
  }
});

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

test("AudioImports onPcmChunk wraparound + WebAudioPlayer headless and buffersource backends", () => {
  const player = createWebAudioPlayer();
  assert.equal(player.getStats().backend, "headless");

  const memory = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (chunk) => {
      chunks.push(chunk);
      player.enqueuePcm(chunk);
    },
    onStreamPause: (ev) => player.setPaused(ev.handle, ev.paused),
    onStreamClose: (ev) => player.closeStream(ev.handle),
  });
  const api = audio.imports.fex_audio_v1;

  const ringOffset = 3072;
  const capacityBytes = 8; // 2 stereo S16LE frames
  const handle = api.stream_open(48000, 2, FexAudioFormat.S16LE, BigInt(ringOffset), capacityBytes);
  assert.equal(handle, 1);

  // Frame 1: [+16384, -16384] -> [+0.5, -0.5]
  const f1 = new Uint8Array(4);
  new DataView(f1.buffer).setInt16(0, 16384, true);
  new DataView(f1.buffer).setInt16(2, -16384, true);
  writeRingBytes(memory, ringOffset, capacityBytes, f1);
  assert.equal(api.stream_write_notify(handle, 4), 4);

  // Frame 2 + Frame 3 (wraps around 8B ring): [+32767, 0], [-32768, +16384]
  const f23 = new Uint8Array(8);
  const dv23 = new DataView(f23.buffer);
  dv23.setInt16(0, 32767, true);
  dv23.setInt16(2, 0, true);
  dv23.setInt16(4, -32768, true);
  dv23.setInt16(6, 16384, true);
  writeRingBytes(memory, ringOffset, capacityBytes, f23);
  assert.equal(api.stream_write_notify(handle, 8), 8);

  assert.equal(chunks.length, 2);
  assert.ok(chunks[0].samples instanceof Float32Array);
  assert.ok(Math.abs(chunks[0].samples[0] - 0.5) < 1e-4);
  assert.ok(Math.abs(chunks[0].samples[1] + 0.5) < 1e-4);

  const stats = player.getStats();
  assert.equal(stats.streams, 1);
  assert.equal(stats.chunksReceived, 2);
  assert.equal(stats.framesEnqueued, 3);
  assert.equal(stats.framesPlayed, 3);
  assert.ok(stats.peakRms > 0.4);

  // Pause & close
  assert.equal(api.stream_pause(handle, 1), 0);
  player.enqueuePcm({ handle, sampleRate: 48000, channels: 2, samples: new Float32Array([1, 1]) });
  assert.equal(player.getStats().framesEnqueued, 4);
  assert.equal(player.getStats().framesPlayed, 3);

  assert.equal(api.stream_close(handle), 0);
  assert.equal(player.getStats().streams, 0);
  player.close();

  // Mock buffersource AudioContext
  const started = [];
  class MockAudioContext {
    constructor() {
      this.state = "running";
      this.currentTime = 0;
      this.destination = {};
    }
    createBuffer(channels, length, sampleRate) {
      const chData = Array.from({ length: channels }, () => new Float32Array(length));
      return { channels, length, sampleRate, getChannelData: (c) => chData[c] };
    }
    createBufferSource() {
      return {
        buffer: null,
        connect: () => {},
        start: (t) => started.push(t),
      };
    }
    close() {}
  }
  const bufPlayer = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  assert.equal(bufPlayer.getStats().backend, "buffersource");
  bufPlayer.enqueuePcm({ handle: 2, sampleRate: 48000, channels: 2, samples: new Float32Array([0.25, -0.25]) });
  assert.equal(started.length, 1);
  bufPlayer.close();
});

test("AudioImports reuses pre-allocated PCM scratch buffer across stream_write_notify calls", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push({ buf: c.samples.buffer, first: c.samples[0], len: c.samples.length }),
  });
  const api = audio.imports.fex_audio_v1;
  const ringOffset = 4096;
  const capBytes = 1024;
  const handle = api.stream_open(48000, 1, FexAudioFormat.S16LE, BigInt(ringOffset), capBytes);
  assert.ok(handle > 0);

  const hdr = new DataView(memory.buffer, ringOffset, 32);
  const data = new DataView(memory.buffer, ringOffset + 32, capBytes);
  data.setInt16(0, 16384, true);
  hdr.setUint32(0, 2, true);
  assert.equal(api.stream_write_notify(handle, 2), 2);

  data.setInt16(2, -16384, true);
  hdr.setUint32(0, 4, true);
  assert.equal(api.stream_write_notify(handle, 2), 2);

  assert.equal(chunks.length, 2);
  assert.equal(chunks[0].buf, chunks[1].buf);
  assert.ok(Math.abs(chunks[0].first - 0.5) < 1e-3);
  assert.ok(Math.abs(chunks[1].first + 0.5) < 1e-3);
});

test("AudioImports typed-array view cache handles memory growth and F32LE/S32LE wraparound", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 4 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push({ samples: c.samples.slice(), buf: c.samples.buffer }),
  });
  const api = audio.imports.fex_audio_v1;
  const ringOffset = 4096;
  const capBytes = 16; // 4 F32LE mono samples
  const handle = api.stream_open(48000, 1, FexAudioFormat.F32LE, BigInt(ringOffset), capBytes);
  assert.ok(handle > 0);

  // Grow memory to invalidate cached ArrayBuffer and verify view re-creation.
  memory.grow(1);

  const f32Input = new Float32Array([0.25, -0.5, 0.75]);
  writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(f32Input.buffer));
  assert.equal(api.stream_write_notify(handle, 12), 12);

  // Wrap around 16-byte ring with 3 more F32LE samples.
  const f32Wrap = new Float32Array([-0.25, 0.125, -0.875]);
  writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(f32Wrap.buffer));
  assert.equal(api.stream_write_notify(handle, 12), 12);

  assert.equal(chunks.length, 2);
  assert.equal(chunks[0].buf, chunks[1].buf);
  assert.deepEqual(Array.from(chunks[0].samples), [0.25, -0.5, 0.75]);
  assert.deepEqual(Array.from(chunks[1].samples), [-0.25, 0.125, -0.875]);
  audio.retire();
});

test("AudioImports 1-entry MRU stream cache hits on repeated notifies and invalidates on close/retire", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const received = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => received.push({ handle: c.handle, sample0: c.samples[0] }),
  });
  const api = audio.imports.fex_audio_v1;
  const h1 = api.stream_open(48000, 1, FexAudioFormat.S16LE, 4096n, 256);
  const h2 = api.stream_open(48000, 1, FexAudioFormat.S16LE, 8192n, 256);
  assert.ok(h1 > 0 && h2 > 0);

  const f = new Uint8Array(2);
  new DataView(f.buffer).setInt16(0, 16384, true);
  for (let i = 0; i < 4; i++) {
    writeRingBytes(memory, 4096, 256, f);
    assert.equal(api.stream_write_notify(h1, 2), 2);
  }
  assert.equal(received.length, 4);
  assert.ok(received.every((r) => r.handle === h1 && Math.abs(r.sample0 - 0.5) < 1e-3));

  assert.equal(api.stream_close(h1), 0);
  assert.equal(api.stream_write_notify(h1, 2), -9);
  assert.equal(audio.getStream(h1), undefined);

  writeRingBytes(memory, 8192, 256, f);
  assert.equal(api.stream_write_notify(h2, 2), 2);
  assert.equal(received[4].handle, h2);

  audio.retire();
  assert.equal(api.stream_write_notify(h2, 2), -9);
  assert.equal(audio.getStream(h2), undefined);
});

test("AudioImports hdrU32 and power-of-2 ring wraparound handle S32LE and F32LE cleanly", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push(c.samples.slice()),
  });
  const api = audio.imports.fex_audio_v1;
  const ringOffset = 4096; // 4-byte aligned -> hdrU32 fast-path
  const capBytes = 16; // power-of-2 (4 S32LE mono frames)
  const h = api.stream_open(48000, 1, FexAudioFormat.S32LE, BigInt(ringOffset), capBytes);
  assert.ok(h > 0);

  const s1 = new Int32Array([1073741824, -1073741824, 536870912]);
  writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(s1.buffer));
  assert.equal(api.stream_write_notify(h, 12), 12);

  // Wrap around 16-byte ring with 3 more S32LE samples
  const s2 = new Int32Array([-536870912, 268435456, -268435456]);
  writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(s2.buffer));
  assert.equal(api.stream_write_notify(h, 12), 12);

  assert.equal(chunks.length, 2);
  assert.deepEqual(Array.from(chunks[0]), [0.5, -0.5, 0.25]);
  assert.deepEqual(Array.from(chunks[1]), [-0.25, 0.125, -0.125]);
  audio.retire();
});

test("AudioImports unaligned DataView fallback handles S16LE/F32LE/S32LE cleanly", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push(c.samples.slice()),
  });
  const api = audio.imports.fex_audio_v1;
  const ringOffset = 4097; // intentionally unaligned -> lazy DataView fallback
  const capBytes = 12;
  const h = api.stream_open(48000, 1, FexAudioFormat.F32LE, BigInt(ringOffset), capBytes);
  assert.ok(h > 0);

  const f1 = new Float32Array([0.5, -0.25]);
  writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(f1.buffer));
  assert.equal(api.stream_write_notify(h, 8), 8);

  const f2 = new Float32Array([0.75, -0.5]); // wraps around 12-byte ring
  writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(f2.buffer));
  assert.equal(api.stream_write_notify(h, 8), 8);

  assert.equal(chunks.length, 2);
  assert.deepEqual(Array.from(chunks[0]), [0.5, -0.25]);
  assert.deepEqual(Array.from(chunks[1]), [0.75, -0.5]);
  audio.retire();
});

test("WebAudioPlayer mono/stereo buffersource deinterleaving, monotonic scheduling, and MRU stream cache", () => {
  const scheduled = [];
  class MockAudioContext {
    constructor() {
      this.state = "running";
      this.currentTime = 1.0;
      this.destination = {};
    }
    createBuffer(channels, length, sampleRate) {
      const chData = Array.from({ length: channels }, () => new Float32Array(length));
      return { channels, length, sampleRate, chData, getChannelData: (c) => chData[c] };
    }
    createBufferSource() {
      const src = {
        buffer: null,
        connect: () => {},
        start: (t) => scheduled.push({ startAt: t, chData: src.buffer.chData, sampleRate: src.buffer.sampleRate }),
      };
      return src;
    }
    close() {}
  }

  const events = [];
  const player = createWebAudioPlayer({
    audioContextCtor: MockAudioContext,
    onStateChange: (ev) => events.push(ev),
  });
  assert.equal(player.getStats().backend, "buffersource");

  // Mono bulk copy fast-path (handle 1)
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.125, -0.25, 0.5]) }),
    3,
  );
  // Repeated handle 1 hits MRU stream cache
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.75]) }),
    1,
  );
  // Stereo interleaved fast-path (handle 2)
  assert.equal(
    player.enqueuePcm({
      handle: 2,
      sampleRate: 48000,
      channels: 2,
      samples: new Float32Array([0.25, -0.25, 0.5, -0.5]),
    }),
    2,
  );

  assert.equal(scheduled.length, 3);
  assert.deepEqual(Array.from(scheduled[0].chData[0]), [0.125, -0.25, 0.5]);
  assert.deepEqual(Array.from(scheduled[1].chData[0]), [0.75]);
  assert.deepEqual(Array.from(scheduled[2].chData[0]), [0.25, 0.5]);
  assert.deepEqual(Array.from(scheduled[2].chData[1]), [-0.25, -0.5]);
  assert.equal(scheduled[0].startAt, 1.0);
  assert.ok(Math.abs(scheduled[1].startAt - (1.0 + 3 / 48000)) < 1e-9);
  assert.ok(Math.abs(scheduled[2].startAt - (1.0 + 4 / 48000)) < 1e-9);

  // Close stream 2 (invalidates MRU cache) and verify open event count
  assert.equal(player.closeStream(2), true);
  assert.equal(player.closeStream(2), false);
  assert.equal(player.getStats().streams, 1);
  assert.equal(events.filter((e) => e.type === "open").length, 2);
  player.close();
});

test("AudioImports handles pow2 vs non-pow2 frameBytes, partial-frame tail retention, and memory.grow refresh", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 3 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push(c.samples.slice()),
  });
  const api = audio.imports.fex_audio_v1;

  // 3-channel S16LE -> 6 bytes/frame (non-power-of-2)
  const ringOffset = 4096;
  const capBytes = 24; // 4 frames
  const h = api.stream_open(48000, 3, FexAudioFormat.S16LE, BigInt(ringOffset), capBytes);
  assert.ok(h > 0);
  const s = audio.getStream(h);
  assert.equal(s.frameBytes, 6);

  // Write 8 bytes (1 complete 6-byte frame + 2-byte partial tail)
  const partial = new Uint8Array(8);
  const dv = new DataView(partial.buffer);
  dv.setInt16(0, 16384, true);
  dv.setInt16(2, -16384, true);
  dv.setInt16(4, 8192, true);
  dv.setInt16(6, 16384, true); // first sample of frame 2
  writeRingBytes(memory, ringOffset, capBytes, partial);
  assert.equal(api.stream_write_notify(h, 8), 8);
  assert.equal(chunks.length, 1);
  assert.equal(chunks[0].length, 3);

  // Grow memory and supply remaining 4 bytes of frame 2
  memory.grow(1);
  const tail = new Uint8Array(4);
  const dv2 = new DataView(tail.buffer);
  dv2.setInt16(0, -8192, true);
  dv2.setInt16(2, 0, true);
  writeRingBytes(memory, ringOffset, capBytes, tail);
  assert.equal(api.stream_write_notify(h, 4), 6);
  assert.equal(chunks.length, 2);
  assert.ok(Math.abs(chunks[1][0] - 0.5) < 1e-3);
  assert.ok(Math.abs(chunks[1][1] + 0.25) < 1e-3);
  assert.equal(chunks[1][2], 0);
  audio.retire();
});

test("AudioImports handles uint32 2^32 header wraparound across non-pow2 capacity ring", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push(c.samples.slice()),
  });
  const api = audio.imports.fex_audio_v1;

  const ringOffset = 4096;
  const capBytes = 24; // non-pow2 (6 stereo S16LE frames)
  const h = api.stream_open(48000, 2, FexAudioFormat.S16LE, BigInt(ringOffset), capBytes);
  assert.ok(h > 0);

  // Position write_pos & read_pos near 2^32 boundary: 0xfffffff8 (mod 24 = 16)
  const hdr = new DataView(memory.buffer, ringOffset, FEX_AUDIO_RING_HEADER_BYTES);
  const startPos = 0xfffffff8;
  hdr.setUint32(0, startPos, true);
  hdr.setUint32(4, startPos, true);

  // Write 16 bytes (4 stereo frames): 8 bytes at [16..24), wrapping to 8 bytes at [0..8)
  const payload = new Uint8Array(16);
  const dv = new DataView(payload.buffer);
  const expected = [16384, -16384, 8192, -8192, 32767, 0, -32768, 16384];
  for (let i = 0; i < expected.length; i++) {
    dv.setInt16(i * 2, expected[i], true);
  }
  writeRingBytes(memory, ringOffset, capBytes, payload);
  assert.equal(hdr.getUint32(0, true), 8); // (0xfffffff8 + 16) >>> 0 === 8

  assert.equal(api.stream_write_notify(h, 16), 16);
  assert.equal(hdr.getUint32(4, true), 8); // read_pos also wrapped cleanly to 8
  assert.equal(chunks.length, 1);
  assert.equal(chunks[0].length, 8);
  assert.ok(Math.abs(chunks[0][0] - 0.5) < 1e-3);
  assert.ok(Math.abs(chunks[0][1] + 0.5) < 1e-3);
  assert.ok(Math.abs(chunks[0][4] - 1.0) < 1e-3);
  assert.ok(Math.abs(chunks[0][6] + 1.0) < 1e-3);

  // Also verify consumeFrames across uint32 wraparound
  const h2 = api.stream_open(48000, 2, FexAudioFormat.S16LE, BigInt(8192), capBytes);
  const audioNoChunk = createAudioImports({ memory });
  const api2 = audioNoChunk.imports.fex_audio_v1;
  const h3 = api2.stream_open(48000, 2, FexAudioFormat.S16LE, BigInt(12288), capBytes);
  const hdr3 = new DataView(memory.buffer, 12288, FEX_AUDIO_RING_HEADER_BYTES);
  hdr3.setUint32(0, 0xfffffffc, true);
  hdr3.setUint32(4, 0xfffffffc, true);
  writeRingBytes(memory, 12288, capBytes, payload.subarray(0, 8));
  assert.equal(hdr3.getUint32(0, true), 4);
  const res = audioNoChunk.consumeFrames(h3, 2);
  assert.equal(res.framesRead, 2);
  assert.equal(res.underrun, false);
  assert.equal(hdr3.getUint32(4, true), 4);
  assert.deepEqual(Array.from(res.pcm), Array.from(payload.subarray(0, 8)));

  void h2;
  audio.retire();
  audioNoChunk.retire();
});

test("WebAudioPlayer + AudioImports handle suspend/resume, closeStream, AudioContext.close(), and multi-round restarts", async () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  let ctxCloseCount = 0;
  let ctxResumeCount = 0;
  let ctxState = "suspended";

  class MockAudioContext {
    constructor() {
      ctxState = "suspended";
      this.currentTime = 0;
      this.destination = {};
    }
    get state() {
      return ctxState;
    }
    async resume() {
      ctxResumeCount += 1;
      ctxState = "running";
    }
    createBuffer(channels, frames) {
      const chs = Array.from({ length: channels }, () => new Float32Array(frames));
      return { getChannelData: (c) => chs[c] };
    }
    createBufferSource() {
      return { buffer: null, connect() {}, start() {} };
    }
    async close() {
      ctxCloseCount += 1;
      ctxState = "closed";
    }
  }

  for (let round = 0; round < 2; round++) {
    ctxState = "suspended";
    const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
    const audio = createAudioImports({
      memory,
      onPcmChunk: (chunk) => player.enqueuePcm(chunk),
      onStreamPause: ({ handle, paused }) => player.setPaused(handle, paused),
      onStreamClose: ({ handle }) => player.closeStream(handle),
    });
    const api = audio.imports.fex_audio_v1;
    const h = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
    assert.ok(h > 0);

    const payload = new Uint8Array(16);
    new Float32Array(payload.buffer).set([0.25, -0.25, 0.5, -0.5]);
    writeRingBytes(memory, 4096, 256, payload);
    assert.equal(api.stream_write_notify(h, 16), 16);
    await Promise.resolve();
    assert.equal(ctxState, "running");

    // Pause -> enqueue is suppressed -> resume -> closeStream -> retire -> close
    assert.equal(api.stream_pause(h, 1), 0);
    assert.equal(api.stream_pause(h, 0), 0);
    assert.equal(api.stream_close(h), 0);
    assert.equal(player.getStats().streams, 0);

    audio.retire();
    audio.retire(); // idempotent
    assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
    player.close();
    player.close(); // idempotent, must not double-close AudioContext
    assert.equal(player.setPaused(h, true), false);
  }

  assert.equal(ctxResumeCount, 2);
  assert.equal(ctxCloseCount, 2);
});

test("AudioImports guards detached/shrunk ring buffer and completes retire() even if onStreamClose throws", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  let closeCalls = 0;
  let throwOnClose = false;
  const audio = createAudioImports({
    memory,
    onStreamClose: () => {
      closeCalls += 1;
      if (throwOnClose && closeCalls === 1) {
        throw new Error("boom in audio close");
      }
    },
  });
  const api = audio.imports.fex_audio_v1;
  const h1 = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  const h2 = api.stream_open(48000, 2, FexAudioFormat.F32LE, 8192n, 256);
  assert.ok(h1 > 0 && h2 > 0);

  // Simulate detached/shrunk ring buffer via proxy memory returning a 0-byte ArrayBuffer
  const detachedMem = new WebAssembly.Memory({ initial: 2 });
  const origDescriptor = Object.getOwnPropertyDescriptor(WebAssembly.Memory.prototype, "buffer");
  let forceDetached = false;
  const wrappedAudio = createAudioImports({ memory: detachedMem });
  const hDetached = wrappedAudio.imports.fex_audio_v1.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.ok(hDetached > 0);
  // Swap getter on detachedMem instance only to simulate detached ArrayBuffer (byteLength === 0)
  Object.defineProperty(detachedMem, "buffer", {
    get() {
      return forceDetached ? new ArrayBuffer(0) : origDescriptor.get.call(this);
    },
  });
  forceDetached = true;
  assert.equal(wrappedAudio.imports.fex_audio_v1.stream_write_notify(hDetached, 16), -9);
  assert.equal(wrappedAudio.consumeFrames(hDetached, 4), null);
  wrappedAudio.retire();

  // retire() must finish closing all streams even if onStreamClose throws on the first one
  throwOnClose = true;
  audio.retire();
  audio.retire();
  assert.equal(closeCalls, 2);
  assert.equal(audio.getStream(h1), undefined);
  assert.equal(audio.getStream(h2), undefined);
});

test("AudioImports rejects negative/NaN sampleRate, channelCount > 16, zero capacityBytes, and rolls back failed onStreamOpen", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  let failOpen = true;
  const audio = createAudioImports({
    memory,
    maxStreams: 1,
    onStreamOpen: () => {
      if (failOpen) throw new Error("onStreamOpen boom");
    },
  });
  const api = audio.imports.fex_audio_v1;

  // 1. Invalid sampleRate, channels, format, capacityBytes -> -22 (-EINVAL)
  assert.equal(api.stream_open(-48000, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
  assert.equal(api.stream_open(Number.NaN, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
  assert.equal(api.stream_open(48000 + 0x100000000, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
  assert.equal(api.stream_open(48000, 0, FexAudioFormat.F32LE, 4096n, 256), -22);
  assert.equal(api.stream_open(48000, 17, FexAudioFormat.F32LE, 4096n, 256), -22);
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 0), -22);
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, -256), -22);

  // 2. Throwing onStreamOpen rolls back maxStreams=1 slot cleanly
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
  failOpen = false;
  const h = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.ok(h > 0);
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 8192n, 256), -12); // -ENOMEM

  // 3. Invalid handles on write_notify/pause/close return -9 (-EBADF)
  assert.equal(api.stream_write_notify(999, 16), -9);
  assert.equal(api.stream_pause(999, 1), -9);
  assert.equal(api.stream_close(999), -9);
  assert.equal(api.stream_close(h), 0);
  assert.equal(api.stream_close(h), -9);
  audio.retire();
});

test("AudioImports and WebAudioPlayer release streams, AudioContext, and buffers across multi-round restarts", () => {
  const origAudioCtx = globalThis.AudioContext;
  let ctxClosed = 0;

  globalThis.AudioContext = class MockAudioContext {
    constructor() {
      this.state = "running";
      this.sampleRate = 48000;
      this.currentTime = 0;
      this.destination = {};
    }
    createBuffer(channels, frames, sampleRate) {
      return {
        numberOfChannels: channels,
        length: frames,
        sampleRate,
        getChannelData: () => new Float32Array(frames),
      };
    }
    createBufferSource() {
      return {
        buffer: null,
        connect() {},
        start() {},
        stop() {},
        disconnect() {},
      };
    }
    close() {
      this.state = "closed";
      ctxClosed++;
      return Promise.resolve();
    }
  };

  try {
    for (let round = 0; round < 2; round++) {
      const memory = new WebAssembly.Memory({ initial: 2 });
      const player = createWebAudioPlayer();
      const audio = createAudioImports({
        memory,
        onStreamOpen: player.onStreamOpen,
        onStreamClose: player.onStreamClose,
      });
      const api = audio.imports.fex_audio_v1;
      const h = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
      assert.ok(h > 0);
      assert.equal(player.getStats().streams, 0); // created lazily on enqueuePcm
      player.enqueuePcm({ handle: h, sampleRate: 48000, channels: 2, samples: new Float32Array(64) });
      assert.equal(player.getStats().streams, 1);

      audio.retire();
      player.close();
      assert.equal(audio.getStream(h), undefined);
      assert.equal(player.getStats().streams, 0);
      assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
    }
    assert.equal(ctxClosed, 2);
  } finally {
    if (origAudioCtx === undefined) delete globalThis.AudioContext;
    else globalThis.AudioContext = origAudioCtx;
  }
});

test("worker.js onPcmChunk slices exact chunk bytes without detaching pcmScratch and patch_compiled_worker_js upgrades legacy workers", async () => {
  const fs = await import("node:fs");
  const os = await import("node:os");
  const path = await import("node:path");
  const { execFileSync } = await import("node:child_process");
  const { fileURLToPath } = await import("node:url");

  // 1. Verify AudioImports.onPcmChunk + slice() preserves exact frame count and non-diluted RMS across multiple chunks
  const mem = new WebAssembly.Memory({ initial: 1 });
  const player = createWebAudioPlayer();
  const posted = [];
  const audio = createAudioImports({
    memory: mem,
    onPcmChunk(chunk) {
      const owned = chunk.samples.slice();
      const buf = owned.buffer;
      posted.push({ handle: chunk.handle, sampleRate: chunk.sampleRate, channels: chunk.channels, samples: buf });
    },
  });
  const handle = audio.imports.fex_audio_v1.stream_open(44100, 1, FexAudioFormat.S16LE, 4096n, 256);
  assert.ok(handle > 0);
  const pcm16 = new Int16Array([16384, -16384, 16384, -16384]);
  writeRingBytes(mem, 4096, 256, new Uint8Array(pcm16.buffer));
  assert.equal(audio.imports.fex_audio_v1.stream_write_notify(handle, 8), 8);
  writeRingBytes(mem, 4096, 256, new Uint8Array(pcm16.buffer));
  assert.equal(audio.imports.fex_audio_v1.stream_write_notify(handle, 8), 8);
  assert.equal(posted.length, 2);
  assert.equal(posted[0].samples.byteLength, 16);
  assert.equal(posted[1].samples.byteLength, 16);
  for (const msg of posted) {
    player.enqueuePcm({
      handle: msg.handle,
      sampleRate: msg.sampleRate,
      channels: msg.channels,
      samples: new Float32Array(msg.samples),
    });
  }
  const st = player.getStats();
  assert.equal(st.streams, 1);
  assert.equal(st.chunksReceived, 2);
  assert.equal(st.framesEnqueued, 8);
  assert.ok(st.peakRms > 0.49 && st.peakRms < 0.51, `expected ~0.5 RMS, got ${st.peakRms}`);
  audio.retire();
  player.close();

  // 2. Verify patch_compiled_worker_js upgrades legacy onPcmChunk(chunk) { const buf = chunk.samples.buffer; }
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const builderScript = path.join(repoRoot, "scripts/build-private-code-arena-runtime.py");
  const cppText = fs.readFileSync(path.join(repoRoot, "Source/Interface/HLE/RuntimeImports.cpp"), "utf8");
  const helpers = [...new Set([...cppText.matchAll(/"(FEXWasm\w+)"/g)].map((m) => m[1]))].sort();
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w178-audio-patch-"));
  try {
    const kernelDist = path.join(tmpDir, "kernel", "dist");
    const runtimeDir = path.join(tmpDir, "runtime");
    fs.mkdirSync(path.join(kernelDist, "private-code-arena"), { recursive: true });
    fs.mkdirSync(runtimeDir, { recursive: true });
    fs.writeFileSync(
      path.join(tmpDir, "private-code-arena-build.json"),
      JSON.stringify({ distroRevision: "a".repeat(40), helpers }, null, 2),
      "utf8",
    );
    fs.writeFileSync(path.join(runtimeDir, "fex-browser-runner.html"), "<html></html>", "utf8");
    const legacyWorker = [
      'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
      'import { createPersistentCodeCache } from "./private-code-arena/PersistentCodeCache.js";',
      "const active_generated_code_retires = new Set();",
      "let shared_code_cache;",
      "const get_shared_code_cache = () => {",
      "    if (!shared_code_cache) {",
      "        shared_code_cache = createPersistentCodeCache({",
      '            dbName: "fex-wasm-code-cache",',
      "            maxEntries: 24576,",
      "            maxTotalBytes: 192 * 1024 * 1024,",
      "            hydrateFromHost: () => new Promise((resolve) => { let ch = null; setTimeout(() => finish(null), 30000); }),",
      "            onPersist: (batch) => { postMessage({ type: \"code_cache_put\", batch }, transfer); },",
      "        });",
      "    }",
      "    return shared_code_cache;",
      "};",
      "void get_shared_code_cache();",
      "const await_shared_code_cache_ready = async () => { setTimeout(resolve, 25000); };",
      "const emit_code_cache_stats = () => {};",
      "const retire_active_generated_code = () => { cache.flushSync?.(); };",
      "function init() {",
      "    const ensureAudioBridge = () => ({",
      "        audioBridge: createAudioImports({",
      "            onPcmChunk(chunk) {",
      "                const buf = chunk.samples.buffer;",
      "                postMessage({ type: \"audio_pcm\", samples: buf }, [buf]);",
      "            },",
      "        }),",
      "    });",
      "    return () => createGeneratedCodeImports({ codeCache: get_shared_code_cache() });",
      "}",
    ].join("\n");
    fs.writeFileSync(path.join(kernelDist, "worker.js"), legacyWorker, "utf8");
    const out = JSON.parse(
      execFileSync("python3", [builderScript, "--sync-runtime-dir", tmpDir, "--update-code-arena-only"], {
        encoding: "utf8",
      }),
    );
    assert.equal(out.workerPatched, true);
    const workerAfter = fs.readFileSync(path.join(kernelDist, "worker.js"), "utf8");
    assert.match(workerAfter, /const owned = chunk\.samples\.slice\(\);/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("AudioImports unaligned DataView fallback wraps uint32 2^32 across non-pow2 ring and recovers across multi-round memory.grow + AudioContext resume/close", async () => {
  const origAudioCtx = globalThis.AudioContext;
  let resumeCalls = 0;
  let closeCalls = 0;

  globalThis.AudioContext = class MockAudioContext {
    constructor() {
      this.state = "suspended";
      this.sampleRate = 48000;
      this.currentTime = 0;
      this.destination = {};
    }
    resume() {
      resumeCalls++;
      this.state = "running";
      return Promise.resolve();
    }
    createBuffer(channels, frames, sampleRate) {
      return {
        numberOfChannels: channels,
        length: frames,
        sampleRate,
        getChannelData: () => new Float32Array(frames),
      };
    }
    createBufferSource() {
      return { buffer: null, connect() {}, start() {}, stop() {}, disconnect() {} };
    }
    close() {
      this.state = "closed";
      closeCalls++;
      return Promise.resolve();
    }
  };

  try {
    // Round 1: unaligned ringOffset (4097) + non-pow2 capacity (24) + uint32 2^32 wraparound + memory.grow
    const mem1 = new WebAssembly.Memory({ initial: 1, maximum: 3 });
    const chunks1 = [];
    const player1 = createWebAudioPlayer();
    const audio1 = createAudioImports({
      memory: mem1,
      onPcmChunk: (chunk) => {
        chunks1.push(chunk.samples.slice());
        player1.enqueuePcm(chunk);
      },
      onStreamClose: player1.onStreamClose,
    });
    const api1 = audio1.imports.fex_audio_v1;
    const ringOffset = 4097; // unaligned -> DataView fallback
    const capBytes = 24; // non-pow2 (6 F32LE mono frames)
    const h1 = api1.stream_open(48000, 1, FexAudioFormat.F32LE, BigInt(ringOffset), capBytes);
    assert.ok(h1 > 0);

    mem1.grow(1); // grow mid-round -> invalidates cached ArrayBuffer
    const hdr = new DataView(mem1.buffer, ringOffset, 32);
    const readPos = 0xfffffffc;
    const writePos = 8; // (writePos - readPos) >>> 0 === 12 bytes (3 F32LE samples)
    hdr.setUint32(0, writePos, true);
    hdr.setUint32(4, readPos, true);
    const dataBase = ringOffset + 32;
    const dv = new DataView(mem1.buffer);
    const s0Off = (readPos % capBytes) >>> 0;
    const s1Off = ((readPos + 4) >>> 0) % capBytes;
    const s2Off = ((readPos + 8) >>> 0) % capBytes;
    dv.setFloat32(dataBase + s0Off, 0.25, true);
    dv.setFloat32(dataBase + s1Off, -0.5, true);
    dv.setFloat32(dataBase + s2Off, 0.75, true);

    assert.equal(api1.stream_write_notify(h1, 12), 12);
    assert.equal(chunks1.length, 1);
    assert.deepEqual(Array.from(chunks1[0]), [0.25, -0.5, 0.75]);
    assert.equal(hdr.getUint32(4, true), writePos);

    audio1.retire();
    player1.close();
    assert.equal(audio1.getStream(h1), undefined);
    assert.equal(api1.stream_write_notify(h1, 4), -9);

    // Round 2: fresh instance + suspended AudioContext auto-resume
    const mem2 = new WebAssembly.Memory({ initial: 1, maximum: 2 });
    const player2 = createWebAudioPlayer();
    const audio2 = createAudioImports({
      memory: mem2,
      onPcmChunk: (chunk) => player2.enqueuePcm(chunk),
      onStreamClose: player2.onStreamClose,
    });
    const h2 = audio2.imports.fex_audio_v1.stream_open(48000, 1, FexAudioFormat.F32LE, 4096n, 24);
    assert.ok(h2 > 0);
    writeRingBytes(mem2, 4096, 24, new Uint8Array(new Float32Array([0.5, -0.5]).buffer));
    assert.equal(audio2.imports.fex_audio_v1.stream_write_notify(h2, 8), 8);
    await Promise.resolve();
    assert.ok(resumeCalls >= 1);

    audio2.retire();
    player2.close();
    assert.equal(closeCalls, 2);
  } finally {
    if (origAudioCtx === undefined) delete globalThis.AudioContext;
    else globalThis.AudioContext = origAudioCtx;
  }
});

test("AudioImports forwards WebAudioPlayer queuedFrames and underruns via getStats() and defers u8View", () => {
  const memory = new WebAssembly.Memory({ initial: 2 });
  let mockPlayerStats = {
    streams: 1,
    queuedFrames: 1024,
    underruns: 2,
    underrunFrames: 256,
    pcmChunksReceived: 4,
    pcmFramesReceived: 2048,
    framesRendered: 1536,
    workletNonSilentFrames: 1500,
    framesDropped: 10,
    audioContextState: "running",
  };
  const audio = createAudioImports({
    memory,
    player: { getStats: () => mockPlayerStats },
    onPcmChunk: () => {},
  });
  const api = audio.imports.fex_audio_v1;
  const h = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.ok(h > 0);
  writeRingBytes(memory, 4096, 256, new Uint8Array(16));
  assert.equal(api.stream_write_notify(h, 16), 16);

  assert.deepEqual(audio.getStats(), {
    streams: 1,
    retired: false,
    streamOpenCalls: 1,
    streamOpenFailures: 0,
    lastOpenError: null,
    writeNotifyCalls: 1,
    writeNotifyEbadf: 0,
    queuedFrames: 1024,
    underruns: 2,
    underrunFrames: 256,
    pcmChunksReceived: 4,
    pcmFramesReceived: 2048,
    framesRendered: 1536,
    workletNonSilentFrames: 1500,
    framesDropped: 10,
    audioContextState: "running",
  });

  mockPlayerStats = { streams: 0, queuedFrames: 0, underruns: 2, underrunFrames: 256 };
  assert.equal(audio.getStats().queuedFrames, 0);
  audio.retire();
  assert.equal(audio.getStats().retired, true);
});

test("WebAudioPlayer mono buffersource scheduling avoids Float32Array.subarray() allocations", () => {
  const scheduled = [];
  class MockMonoAudioContext {
    constructor() {
      this.currentTime = 0;
      this.state = "running";
      this.destination = {};
    }
    createBuffer(channels, length, sampleRate) {
      const chData = Array.from({ length: channels }, () => new Float32Array(length));
      return { channels, length, sampleRate, chData, getChannelData: (c) => chData[c] };
    }
    createBufferSource() {
      const src = {
        buffer: null,
        connect: () => {},
        start: (t) => scheduled.push({ startAt: t, ch0: src.buffer.chData[0] }),
      };
      return src;
    }
    close() {}
  }

  const player = createWebAudioPlayer({ audioContextCtor: MockMonoAudioContext });
  const mono = new Float32Array([0.125, -0.25, 0.5, -0.75]);
  const origSubarray = Float32Array.prototype.subarray;
  let subarrayCalls = 0;
  Float32Array.prototype.subarray = function (...args) {
    if (this === mono) {
      subarrayCalls += 1;
    }
    return origSubarray.apply(this, args);
  };

  try {
    assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1, samples: mono }), 4);
    assert.equal(subarrayCalls, 0);
    assert.equal(scheduled.length, 1);
    assert.deepEqual(Array.from(scheduled[0].ch0), [0.125, -0.25, 0.5, -0.75]);
  } finally {
    Float32Array.prototype.subarray = origSubarray;
    player.close();
  }
});

test("AudioImports F32LE stream_write_notify copies directly without f32View.subarray() across ring wraparound", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push(c.samples.slice()),
  });
  const api = audio.imports.fex_audio_v1;
  const ringOffset = 4096;
  const capBytes = 16; // 4 float32 samples
  const h = api.stream_open(48000, 1, FexAudioFormat.F32LE, BigInt(ringOffset), capBytes);
  assert.ok(h > 0);

  const origSubarray = Float32Array.prototype.subarray;
  let guestF32SubarrayCalls = 0;
  Float32Array.prototype.subarray = function (...args) {
    if (this.buffer === memory.buffer) {
      guestF32SubarrayCalls += 1;
    }
    return origSubarray.apply(this, args);
  };

  try {
    // Advance read/write pos to offset 12 so the next 12-byte write wraps around the 16-byte ring
    writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(new Float32Array([0.1, 0.2, 0.3]).buffer));
    assert.equal(api.stream_write_notify(h, 12), 12);
    writeRingBytes(memory, ringOffset, capBytes, new Uint8Array(new Float32Array([0.25, -0.5, 0.75]).buffer));
    assert.equal(api.stream_write_notify(h, 12), 12);

    assert.equal(guestF32SubarrayCalls, 0);
    assert.equal(chunks.length, 2);
    assert.deepEqual(Array.from(chunks[1]), [0.25, -0.5, 0.75]);
  } finally {
    Float32Array.prototype.subarray = origSubarray;
  }
  audio.retire();
});

test("AudioImports tracks streamOpenCalls/Failures/lastOpenError, writeNotifyCalls/Ebadf, and rate-limits onError/warn", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const errors = [];
  const audio = createAudioImports({
    memory,
    onError: (ev) => errors.push(ev),
  });
  const api = audio.imports.fex_audio_v1;

  // Trigger 10 stream_open failures -> onError rate-limited to 8
  for (let i = 0; i < 10; i += 1) {
    assert.equal(api.stream_open(0, 2, FexAudioFormat.F32LE, 4096n, 256), -22);
  }
  assert.equal(errors.length, 8);
  assert.equal(errors[0].op, "stream_open");
  assert.equal(errors[0].errno, -22);
  assert.match(errors[0].reason, /invalid params/);

  // Open 1 valid stream + 1 valid write + 2 EBADF writes
  const h = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.ok(h > 0);
  writeRingBytes(memory, 4096, 256, new Uint8Array(16));
  assert.equal(api.stream_write_notify(h, 16), 16);
  assert.equal(api.stream_write_notify(999, 16), -9);
  assert.equal(api.stream_write_notify(998, 16), -9);

  const st = audio.getStats();
  assert.equal(st.streamOpenCalls, 11);
  assert.equal(st.streamOpenFailures, 10);
  assert.match(st.lastOpenError, /invalid params/);
  assert.equal(st.writeNotifyCalls, 3);
  assert.equal(st.writeNotifyEbadf, 2);
  audio.retire();

  // Also verify console.warn fallback is rate-limited when onError is not provided
  const origWarn = console.warn;
  let warnCalls = 0;
  console.warn = () => {
    warnCalls += 1;
  };
  try {
    const audioNoCb = createAudioImports({ memory });
    for (let i = 0; i < 10; i += 1) {
      assert.equal(audioNoCb.imports.fex_audio_v1.stream_open(48000, 0, FexAudioFormat.S16LE, 4096n, 256), -22);
    }
    assert.equal(warnCalls, 8);
    audioNoCb.retire();
  } finally {
    console.warn = origWarn;
  }
});

test("AudioImports shares streams across worker instances via sharedRegistrySab", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
  const sharedRegistrySab = new SharedArrayBuffer(4096);
  const chunksA = [];
  const chunksB = [];
  const closedB = [];

  const audioA = createAudioImports({
    memory,
    sharedRegistrySab,
    onPcmChunk: (c) => chunksA.push(c),
  });
  const audioB = createAudioImports({
    memory,
    sharedRegistrySab,
    onPcmChunk: (c) => chunksB.push(c),
    onStreamClose: (ev) => closedB.push(ev.handle),
  });

  const apiA = audioA.imports.fex_audio_v1;
  const apiB = audioB.imports.fex_audio_v1;

  // Worker A opens stream; Worker B writes to it via sharedRegistrySab
  const h1 = apiA.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.equal(h1, 1);

  const pcm = new Float32Array([0.25, -0.25, 0.5, -0.5]);
  writeRingBytes(memory, 4096, 256, new Uint8Array(pcm.buffer));
  const queued = apiB.stream_write_notify(h1, 16);
  assert.equal(queued, 16);
  assert.equal(chunksA.length, 0);
  assert.equal(chunksB.length, 1);
  assert.deepEqual(Array.from(chunksB[0].samples), [0.25, -0.25, 0.5, -0.5]);

  // Verify Atomics-updated read_pos in guest memory
  const hdrI32 = new Int32Array(memory.buffer, 4096, 8);
  assert.equal(Atomics.load(hdrI32, 1), 16);

  // Worker A retire() must NOT close shared slot while Worker B is active
  audioA.retire();
  assert.equal(apiB.stream_pause(h1, 1), 0);

  // Worker B closes stream; slot 1 can be reopened with a new generation
  assert.equal(apiB.stream_close(h1), 0);
  assert.deepEqual(closedB, [1]);
  assert.equal(apiB.stream_write_notify(h1, 8), -9);

  const audioC = createAudioImports({ memory, sharedRegistrySab });
  const h2 = audioC.imports.fex_audio_v1.stream_open(44100, 1, FexAudioFormat.S16LE, 8192n, 256);
  assert.equal(h2, 1);
  assert.equal(audioC.imports.fex_audio_v1.stream_close(h2), 0);
  audioB.retire();
  audioC.retire();
});

test("AudioImports sharedRegistrySab multi-worker edge cases: slot allocation/reuse, out-of-slots, invalid handles, generation bump, and callbacks", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 4, shared: true });
  const sharedRegistrySab = new SharedArrayBuffer(4096);
  const openedA = [];
  const openedC = [];
  const chunksB = [];

  const audioA = createAudioImports({
    memory,
    sharedRegistrySab,
    maxStreams: 2,
    onStreamOpen: (ev) => openedA.push(ev),
  });
  const audioB = createAudioImports({
    memory,
    sharedRegistrySab,
    maxStreams: 2,
    onPcmChunk: (c) => chunksB.push(c),
  });
  const audioC = createAudioImports({
    memory,
    sharedRegistrySab,
    maxStreams: 2,
    onStreamOpen: (ev) => openedC.push(ev),
  });

  const apiA = audioA.imports.fex_audio_v1;
  const apiB = audioB.imports.fex_audio_v1;
  const apiC = audioC.imports.fex_audio_v1;

  // 1. Concurrent slot allocation across workers A and B + onStreamOpen callback
  const h1 = apiA.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  const h2 = apiB.stream_open(44100, 1, FexAudioFormat.S16LE, 8192n, 256);
  assert.equal(h1, 1);
  assert.equal(h2, 2);
  assert.equal(openedA.length, 1);
  assert.equal(openedA[0].handle, 1);
  assert.equal(openedA[0].sampleRate, 48000);

  // 2. Out-of-slots (-ENOMEM = -12) across workers when maxStreams=2 is reached globally
  assert.equal(apiC.stream_open(48000, 2, FexAudioFormat.F32LE, 12288n, 256), -12);
  assert.equal(audioC.getStats().streamOpenCalls, 1);
  assert.equal(audioC.getStats().streamOpenFailures, 1);

  // 3. Invalid / out-of-range handles return -EBADF (-9) and increment writeNotifyEbadf
  for (const badHandle of [0, -1, 999, 1.5]) {
    assert.equal(apiB.stream_write_notify(badHandle, 8), -9);
    assert.equal(apiB.stream_pause(badHandle, 1), -9);
    assert.equal(apiB.stream_close(badHandle), -9);
  }
  assert.equal(audioB.getStats().writeNotifyEbadf, 4);

  // 4. Worker B caches handle 1 (gen 1), Worker A closes handle 1, Worker C reopens slot 1 (gen 2) at 12288n
  writeRingBytes(memory, 4096, 256, new Uint8Array(new Float32Array([0.25, -0.25]).buffer));
  assert.equal(apiB.stream_write_notify(h1, 8), 8);
  assert.equal(chunksB.length, 1);
  assert.equal(chunksB[0].sampleRate, 48000);

  assert.equal(apiA.stream_close(h1), 0);
  const h1Reopened = apiC.stream_open(44100, 2, FexAudioFormat.F32LE, 12288n, 256);
  assert.equal(h1Reopened, 1);
  assert.equal(openedC.length, 1);
  assert.equal(openedC[0].handle, 1);
  assert.equal(openedC[0].sampleRate, 44100);

  // Worker B detects generation bump on handle 1 and reads from the new ring (12288n, 44100 Hz)
  writeRingBytes(memory, 12288, 256, new Uint8Array(new Float32Array([0.5, -0.5]).buffer));
  assert.equal(apiB.stream_write_notify(1, 8), 8);
  assert.equal(chunksB.length, 2);
  assert.equal(chunksB[1].sampleRate, 44100);
  assert.deepEqual(Array.from(chunksB[1].samples), [0.5, -0.5]);

  assert.equal(apiC.stream_close(1), 0);
  assert.equal(apiB.stream_close(h2), 0);
  audioA.retire();
  audioB.retire();
  audioC.retire();
});

test("AudioImports handles uint32 writePos/readPos wraparound and non-pow2 capacity ring wrap", () => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (c) => chunks.push(c),
  });
  const api = audio.imports.fex_audio_v1;

  // 1. Power-of-2 ring (64 bytes, S16LE 2ch -> frameBytes=4) with uint32 wraparound across 0xfffffff8 -> 0x00000008
  const h1 = api.stream_open(48000, 2, FexAudioFormat.S16LE, 4096n, 64);
  assert.equal(h1, 1);
  const hdr1 = new Uint32Array(memory.buffer, 4096, 8);
  hdr1[1] = 0xfffffff8; // read_pos
  hdr1[0] = 0x00000008; // write_pos (16 bytes queued across uint32 wrap)
  const data1 = new Int16Array(memory.buffer, 4096 + 32, 32);
  // Start at 0xfffffff8 & 63 = 56 (int16 idx 28..31) and wrap to 0..7 (int16 idx 0..3)
  data1[28] = 16384;
  data1[29] = -16384;
  data1[30] = 8192;
  data1[31] = -8192;
  data1[0] = 4096;
  data1[1] = -4096;
  data1[2] = 2048;
  data1[3] = -2048;

  assert.equal(api.stream_write_notify(h1, 16), 16);
  assert.equal(chunks.length, 1);
  assert.equal(chunks[0].samples.length, 8);
  assert.ok(Math.abs(chunks[0].samples[0] - 0.5) < 1e-4);
  assert.ok(Math.abs(chunks[0].samples[4] - 0.125) < 1e-4);
  assert.equal(hdr1[1], 0x00000008);

  // 2. Non-pow2 capacity (24 bytes, 3ch S16LE -> frameBytes=6) wrapping from offset 18 -> 6
  const h2 = api.stream_open(44100, 3, FexAudioFormat.S16LE, 8192n, 24);
  assert.equal(h2, 2);
  const hdr2 = new Uint32Array(memory.buffer, 8192, 8);
  hdr2[1] = 18; // read_pos
  hdr2[0] = 30; // write_pos (12 bytes = 2 frames, wrapping across 24)
  const data2 = new Int16Array(memory.buffer, 8192 + 32, 12);
  data2[9] = 16384;
  data2[10] = 0;
  data2[11] = -16384;
  data2[0] = 8192;
  data2[1] = 0;
  data2[2] = -8192;

  assert.equal(api.stream_write_notify(h2, 12), 12);
  assert.equal(chunks.length, 2);
  assert.equal(chunks[1].channels, 3);
  assert.equal(chunks[1].samples.length, 6);
  assert.ok(Math.abs(chunks[1].samples[0] - 0.5) < 1e-4);
  assert.ok(Math.abs(chunks[1].samples[3] - 0.25) < 1e-4);

  audio.retire();
});

test("AudioImports retire() in sharedRegistrySab mode clears views/scratch and blocks post-retire re-attach", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true });
  const sharedRegistrySab = new SharedArrayBuffer(64 * 16 * 4);
  const chunksB = [];
  const chunksC = [];

  const audioA = createAudioImports({ memory, sharedRegistrySab, maxStreams: 4 });
  const audioB = createAudioImports({
    memory,
    sharedRegistrySab,
    maxStreams: 4,
    onPcmChunk: (c) => chunksB.push(c),
  });
  const audioC = createAudioImports({
    memory,
    sharedRegistrySab,
    maxStreams: 4,
    onPcmChunk: (c) => chunksC.push(c),
  });

  const h1 = audioA.imports.fex_audio_v1.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.equal(h1, 1);

  writeRingBytes(memory, 4096, 256, new Uint8Array(new Float32Array([0.25, -0.25]).buffer));
  assert.equal(audioB.imports.fex_audio_v1.stream_write_notify(h1, 8), 8);
  assert.equal(chunksB.length, 1);
  assert.equal(audioB.getStats().streams, 1);

  // Retiring worker B clears its local stream map and blocks post-retire re-attach
  audioB.retire();
  assert.equal(audioB.getStats().retired, true);
  assert.equal(audioB.getStats().streams, 0);
  assert.equal(audioB.getStream(h1), undefined);
  assert.equal(audioB.consumeFrames(h1, 1), null);
  assert.equal(audioB.imports.fex_audio_v1.stream_write_notify(h1, 8), -9); // -EBADF
  assert.equal(audioB.imports.fex_audio_v1.stream_pause(h1, 1), -9); // -EBADF
  assert.equal(audioB.imports.fex_audio_v1.stream_close(h1), -9); // -EBADF
  assert.equal(audioB.getStats().streams, 0);

  // Sibling worker A's sharedRegistrySab slot remains alive for worker C
  writeRingBytes(memory, 4096, 256, new Uint8Array(new Float32Array([0.5, -0.5]).buffer));
  assert.equal(audioC.imports.fex_audio_v1.stream_write_notify(h1, 8), 8);
  assert.equal(chunksC.length, 1);
  assert.deepEqual(Array.from(chunksC[0].samples), [0.5, -0.5]);

  audioA.retire();
  audioC.retire();
});

test("AudioImports guards null/OOB ring pointers, maxStreams=0, and double stream_close in sharedRegistrySab mode", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true });
  const sharedRegistrySab = new SharedArrayBuffer(64 * 16 * 4);

  const zeroMax = createAudioImports({ memory, maxStreams: 0 });
  assert.equal(zeroMax.imports.fex_audio_v1.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256), -12); // -ENOMEM
  zeroMax.retire();

  const audio = createAudioImports({ memory, sharedRegistrySab, maxStreams: 2 });
  const api = audio.imports.fex_audio_v1;
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, null, 256), -22); // -EINVAL
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 1n << 60n, 256), -22); // -EINVAL
  assert.equal(api.stream_open(48000, 2, FexAudioFormat.F32LE, 65500n, 256), -22); // -EINVAL (ring exceeds memory)

  const h1 = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
  assert.equal(h1, 1);
  assert.equal(api.stream_close(h1), 0);
  assert.equal(api.stream_close(h1), -9); // -EBADF on double close
  audio.retire();
});

test("AudioImports consumeFrames updates underrunCount on both SAB (hdrI32) and non-SAB (hdrU32) memories", () => {
  for (const shared of [true, false]) {
    const memory = new WebAssembly.Memory({ initial: 1, maximum: 1, shared });
    const audio = createAudioImports({ memory });
    const api = audio.imports.fex_audio_v1;
    const h = api.stream_open(48000, 2, FexAudioFormat.F32LE, 4096n, 256);
    assert.ok(h > 0);
    const res = audio.consumeFrames(h, 4);
    assert.equal(res.underrun, true);
    assert.equal(res.framesRead, 0);
    assert.equal(new DataView(memory.buffer).getUint32(4096 + 28, true), 1);
    audio.retire();
  }
});
