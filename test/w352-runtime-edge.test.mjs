// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";

import {
  createAudioImports,
  FEX_AUDIO_RING_HEADER_BYTES,
  FexAudioFormat,
} from "../runtime/private-audio/AudioImports.js";
import { createWebAudioPlayer } from "../runtime/private-audio/WebAudioPlayer.js";

function writeS16MonoRing(memory, ringOffset, capacityBytes, writePos, readPos, samplesI16) {
  const view = new DataView(memory.buffer);
  const dataBase = ringOffset + FEX_AUDIO_RING_HEADER_BYTES;
  for (let i = 0; i < samplesI16.length; i += 1) {
    const byteOff = (readPos + i * 2) % capacityBytes;
    view.setInt16(dataBase + byteOff, samplesI16[i], true);
  }
  view.setUint32(ringOffset + 0, writePos >>> 0, true);
  view.setUint32(ringOffset + 4, readPos >>> 0, true);
}

test("AudioImports mono 44100Hz 4410-frame write and ring wraparound", () => {
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 2 });
  const ringOffset = 4096;
  const capacityBytes = 16384; // 8192 mono S16LE frames
  const framesPerWrite = 4410; // 8820 bytes (100ms @ 44100Hz)
  const receivedChunks = [];

  const audio = createAudioImports({
    memory,
    onPcmChunk: (chunk) => {
      receivedChunks.push({
        handle: chunk.handle,
        sampleRate: chunk.sampleRate,
        channels: chunk.channels,
        samples: chunk.samples.slice(),
      });
    },
  });

  const handle = audio.imports.fex_audio_v1.stream_open(
    44100,
    1,
    FexAudioFormat.S16LE,
    ringOffset,
    capacityBytes,
  );
  assert.ok(handle > 0);

  // First 4410-frame write (8820 bytes): writePos 0 -> 8820
  const firstBatch = new Int16Array(framesPerWrite);
  for (let i = 0; i < framesPerWrite; i += 1) {
    firstBatch[i] = i % 2 === 0 ? 16384 : -16384;
  }
  writeS16MonoRing(memory, ringOffset, capacityBytes, framesPerWrite * 2, 0, firstBatch);
  const queued1 = audio.imports.fex_audio_v1.stream_write_notify(handle, framesPerWrite * 2);
  assert.equal(queued1, framesPerWrite * 2);

  // Second 4410-frame write (8820 bytes): wraps around 16384 (8820 -> 17640)
  const secondBatch = new Int16Array(framesPerWrite);
  for (let i = 0; i < framesPerWrite; i += 1) {
    secondBatch[i] = i % 3 === 0 ? 8192 : -8192;
  }
  writeS16MonoRing(
    memory,
    ringOffset,
    capacityBytes,
    framesPerWrite * 4,
    framesPerWrite * 2,
    secondBatch,
  );
  const queued2 = audio.imports.fex_audio_v1.stream_write_notify(handle, framesPerWrite * 2);
  assert.equal(queued2, framesPerWrite * 2);

  assert.equal(receivedChunks.length, 2);
  assert.equal(receivedChunks[0].sampleRate, 44100);
  assert.equal(receivedChunks[0].channels, 1);
  assert.equal(receivedChunks[0].samples.length, framesPerWrite);
  assert.equal(receivedChunks[0].samples[0], 0.5);
  assert.equal(receivedChunks[0].samples[1], -0.5);

  assert.equal(receivedChunks[1].samples.length, framesPerWrite);
  assert.equal(receivedChunks[1].samples[0], 0.25);
  assert.equal(receivedChunks[1].samples[1], -0.25);
  assert.equal(receivedChunks[1].samples[framesPerWrite - 1], secondBatch[framesPerWrite - 1] / 32768);

  const info = audio.getStream(handle);
  assert.equal(info.sampleRate, 44100);
  assert.equal(info.channels, 1);
  assert.equal(info.frameBytes, 2);
  assert.equal(info.totalBytesWritten, framesPerWrite * 4);
  assert.equal(info.totalBytesConsumed, framesPerWrite * 4);

  assert.equal(audio.imports.fex_audio_v1.stream_close(handle), 0);
  audio.retire();
});

test("AudioImports and WebAudioPlayer handle concurrent multi-stream enqueue, pause, and close", () => {
  const createdSources = [];
  class MockAudioContext {
    constructor() {
      this.state = "running";
      this.currentTime = 0;
      this.destination = {};
    }
    createBuffer(channels, length, sampleRate) {
      const channelData = Array.from({ length: channels }, () => new Float32Array(length));
      return {
        channels,
        length,
        sampleRate,
        getChannelData: (c) => channelData[c],
      };
    }
    createBufferSource() {
      const src = {
        buffer: null,
        connected: false,
        startedAt: null,
        connect() {
          this.connected = true;
        },
        start(when) {
          this.startedAt = when;
          createdSources.push(this);
        },
      };
      return src;
    }
    close() {
      this.state = "closed";
      return Promise.resolve();
    }
  }

  const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  const memory = new WebAssembly.Memory({ initial: 2, maximum: 2 });
  const audio = createAudioImports({
    memory,
    player,
    onPcmChunk: (chunk) => player.enqueuePcm(chunk),
    onStreamPause: ({ handle, paused }) => player.setPaused(handle, paused),
    onStreamClose: ({ handle }) => player.closeStream(handle),
  });

  // Stream 1: mono 44100Hz S16LE
  const h1 = audio.imports.fex_audio_v1.stream_open(44100, 1, FexAudioFormat.S16LE, 1024, 16384);
  // Stream 2: stereo 48000Hz F32LE
  const h2 = audio.imports.fex_audio_v1.stream_open(48000, 2, FexAudioFormat.F32LE, 32768, 16384);
  assert.ok(h1 > 0 && h2 > 0 && h1 !== h2);

  // Enqueue 4410 mono frames on h1
  const mono4410 = new Int16Array(4410).fill(16384);
  writeS16MonoRing(memory, 1024, 16384, 8820, 0, mono4410);
  assert.equal(audio.imports.fex_audio_v1.stream_write_notify(h1, 8820), 8820);

  // Enqueue 480 stereo frames on h2
  const view = new DataView(memory.buffer);
  const data2 = 32768 + FEX_AUDIO_RING_HEADER_BYTES;
  for (let i = 0; i < 480 * 2; i += 1) {
    view.setFloat32(data2 + i * 4, 0.5, true);
  }
  view.setUint32(32768 + 0, 480 * 8, true);
  view.setUint32(32768 + 4, 0, true);
  assert.equal(audio.imports.fex_audio_v1.stream_write_notify(h2, 480 * 8), 480 * 8);

  // Pause h1, keep h2 active
  assert.equal(audio.imports.fex_audio_v1.stream_pause(h1, 1), 0);
  writeS16MonoRing(memory, 1024, 16384, 8820 + 2048, 8820, new Int16Array(1024).fill(8192));
  assert.equal(audio.imports.fex_audio_v1.stream_write_notify(h1, 2048), 2048);

  // Close h1 while h2 remains open
  assert.equal(audio.imports.fex_audio_v1.stream_close(h1), 0);
  const statsMid = audio.getStats();
  assert.equal(statsMid.streams, 1);

  // Resume/write another chunk on h2
  for (let i = 0; i < 240 * 2; i += 1) {
    view.setFloat32(data2 + (480 * 8 + i * 4) % 16384, -0.25, true);
  }
  view.setUint32(32768 + 0, (480 + 240) * 8, true);
  assert.equal(audio.imports.fex_audio_v1.stream_write_notify(h2, 240 * 8), 240 * 8);

  assert.equal(createdSources.length, 3); // 1 from h1 (before pause), 2 from h2
  assert.equal(createdSources[0].buffer.sampleRate, 44100);
  assert.equal(createdSources[0].buffer.channels, 1);
  assert.equal(createdSources[1].buffer.sampleRate, 48000);
  assert.equal(createdSources[1].buffer.channels, 2);

  audio.retire();
  player.close();
  assert.equal(audio.getStats().retired, true);
  assert.equal(audio.getStats().streams, 0);
});
