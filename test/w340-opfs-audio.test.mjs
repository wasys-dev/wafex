// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";

import { createOpfsBlockDevice } from "@wasys-dev/web-devices/display/opfs-block-device.js";
import { handleOpfsWorkerMessage } from "@wasys-dev/web-devices/display/opfs-block-worker.js";
import {
  createAudioImports,
  WASM_AUDIO_RING_HEADER_BYTES,
  WasmAudioFormat,
} from "@wasys-dev/web-devices/audio/audio-imports.js";

test("OpfsBlockDevice throws on negative or out-of-range syncHandle.read error codes", async () => {
  const syncHandle = {
    getSize: () => 65536,
    read: () => -16, // FILE_ERROR_IO
    write: () => 0,
    truncate: () => {},
    flush: () => {},
    close: () => {},
  };
  const storageRoot = {
    async getFileHandle() {
      return {
        async createSyncAccessHandle() {
          return syncHandle;
        },
      };
    },
  };
  const dev = await createOpfsBlockDevice({
    name: "err-read.img",
    capacity: 65536,
    storageRoot,
    pageSize: 4096,
    sectorSize: 512,
  });
  await assert.rejects(() => dev.read(0, new Uint8Array(512)), /FILE_ERROR_IO/);
  await dev.close();
});

test("OpfsBlockWorker rejects read lengths exceeding u32 range", async () => {
  const responses = [];
  const prevPost = globalThis.postMessage;
  globalThis.postMessage = (msg) => responses.push(msg);
  try {
    await handleOpfsWorkerMessage({ id: 1, op: "read", offset: 0, length: 0x100000000 });
  } finally {
    globalThis.postMessage = prevPost;
  }
  assert.equal(responses.length, 1);
  assert.equal(responses[0].ok, false);
  assert.match(responses[0].error, /handle is not open|u32 length/i);
});

test("AudioImports handles wrapped DataView sample reads at ring boundary without RangeError", () => {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1 });
  const ringOffset = 1024;
  const capacityBytes = 16; // 4 stereo S16LE frames (4 bytes/frame)
  const chunks = [];
  const audio = createAudioImports({
    memory,
    onPcmChunk: (chunk) => chunks.push(chunk.samples.slice()),
  });
  const handle = audio.imports.wasm_audio.stream_open(
    48000,
    2,
    WasmAudioFormat.S16LE,
    ringOffset,
    capacityBytes,
  );
  assert.ok(handle > 0);

  // Simulate an unaligned read_pos (15) with 4 bytes queued (wraps across 15 -> 0,1,2)
  const view = new DataView(memory.buffer);
  const dataBase = ringOffset + WASM_AUDIO_RING_HEADER_BYTES;
  const u8 = new Uint8Array(memory.buffer);
  u8[dataBase + 15] = 0x00;
  u8[dataBase + 0] = 0x40; // 0x4000 = 16384 -> 0.5
  u8[dataBase + 1] = 0x00;
  u8[dataBase + 2] = 0xc0; // 0xc000 = -16384 -> -0.5
  view.setUint32(ringOffset + 0, 19, true); // write_pos
  view.setUint32(ringOffset + 4, 15, true); // read_pos (unaligned)

  const queued = audio.imports.wasm_audio.stream_write_notify(handle, 4);
  assert.equal(queued, 4);
  assert.equal(chunks.length, 1);
  assert.equal(chunks[0][0], 0.5);
  assert.equal(chunks[0][1], -0.5);
  audio.retire();
});
