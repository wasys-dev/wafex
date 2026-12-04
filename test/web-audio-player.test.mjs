// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";

import { createWebAudioPlayer } from "../runtime/private-audio/WebAudioPlayer.js";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");

function makeMockBuffersourceCtor({ suspended = false, onResume, onClose } = {}) {
  const scheduled = [];
  class MockAudioContext {
    constructor() {
      this.state = suspended ? "suspended" : "running";
      this.currentTime = 2.0;
      this.destination = {};
    }
    resume() {
      this.state = "running";
      onResume?.();
      return Promise.resolve();
    }
    createBuffer(channels, length, sampleRate) {
      const chData = Array.from({ length: channels }, () => new Float32Array(length));
      return { channels, length, sampleRate, chData, getChannelData: (c) => chData[c] };
    }
    createBufferSource() {
      const src = {
        buffer: null,
        connect: () => {},
        start: (t) =>
          scheduled.push({
            startAt: t,
            channels: src.buffer.channels,
            length: src.buffer.length,
            sampleRate: src.buffer.sampleRate,
            chData: src.buffer.chData,
          }),
      };
      return src;
    }
    close() {
      onClose?.();
      return Promise.resolve();
    }
  }
  return { MockAudioContext, scheduled };
}

test("WebAudioPlayer headless fallback and invalid channel/sampleRate/samples guards", () => {
  const player = createWebAudioPlayer();
  assert.equal(player.getStats().backend, "headless");

  assert.equal(player.enqueuePcm(), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 0, channels: 2, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: -48000, channels: 2, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 0, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: -2, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: [] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 4, samples: [0.1, 0.2, 0.3] }), 0);
  assert.equal(player.getStats().chunksReceived, 0);

  // Throwing / incomplete AudioContext constructors fall back cleanly to headless
  const throwingPlayer = createWebAudioPlayer({
    audioContextCtor: function BadCtx() {
      throw new Error("AudioContext blocked");
    },
  });
  assert.equal(throwingPlayer.getStats().backend, "headless");
  const incompletePlayer = createWebAudioPlayer({ audioContextCtor: function EmptyCtx() {} });
  assert.equal(incompletePlayer.getStats().backend, "headless");

  player.close();
  throwingPlayer.close();
  incompletePlayer.close();
});

test("WebAudioPlayer buffersource handles mono/stereo/quad deinterleaving, partial frames, and suspended resume", () => {
  let resumed = 0;
  let closed = 0;
  const { MockAudioContext, scheduled } = makeMockBuffersourceCtor({
    suspended: true,
    onResume: () => {
      resumed += 1;
    },
    onClose: () => {
      closed += 1;
    },
  });

  const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  assert.equal(player.getStats().backend, "buffersource");

  // Plain JS array input + trailing partial sample for stereo (5 samples -> 2 frames)
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: [0.1, -0.1, 0.2, -0.2, 0.9] }),
    2,
  );
  assert.equal(resumed, 1);

  // Quad-channel (4 channels) deinterleaving path
  assert.equal(
    player.enqueuePcm({
      handle: 2,
      sampleRate: 44100,
      channels: 4,
      samples: new Float32Array([0.1, 0.2, 0.3, 0.4, -0.1, -0.2, -0.3, -0.4]),
    }),
    2,
  );

  // Mono bulk copy path
  assert.equal(
    player.enqueuePcm({ handle: 3, sampleRate: 48000, channels: 1, samples: new Float32Array([0.5, -0.5]) }),
    2,
  );

  assert.equal(scheduled.length, 3);
  assert.deepEqual(Array.from(scheduled[0].chData[0]), [0.10000000149011612, 0.20000000298023224]);
  assert.deepEqual(Array.from(scheduled[0].chData[1]), [-0.10000000149011612, -0.20000000298023224]);
  assert.equal(scheduled[1].channels, 4);
  assert.ok(Math.abs(scheduled[1].chData[3][0] - 0.4) < 1e-6);
  assert.ok(Math.abs(scheduled[1].chData[3][1] + 0.4) < 1e-6);
  assert.deepEqual(Array.from(scheduled[2].chData[0]), [0.5, -0.5]);

  // Monotonic start times
  assert.equal(scheduled[0].startAt, 2.0);
  assert.ok(scheduled[1].startAt > scheduled[0].startAt);
  assert.ok(scheduled[2].startAt > scheduled[1].startAt);

  player.close();
  assert.equal(closed, 1);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: [0, 0] }), 0);
});

test("WebAudioPlayer pause/resume, closeStream, and idempotent teardown", () => {
  const { MockAudioContext, scheduled } = makeMockBuffersourceCtor();
  const events = [];
  const player = createWebAudioPlayer({
    audioContextCtor: MockAudioContext,
    onStateChange: (ev) => events.push(ev),
  });

  assert.equal(player.setPaused(999, true), false);
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([0.5, -0.5]) }),
    1,
  );
  assert.equal(player.setPaused(1, true), true);
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([1.0, -1.0]) }),
    1,
  );
  // Paused chunk increments framesEnqueued but does not play or schedule
  assert.equal(player.getStats().framesEnqueued, 2);
  assert.equal(player.getStats().framesPlayed, 1);
  assert.equal(scheduled.length, 1);

  assert.equal(player.setPaused(1, false), true);
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([0.25, -0.25]) }),
    1,
  );
  assert.equal(player.getStats().framesPlayed, 2);
  assert.equal(scheduled.length, 2);

  assert.equal(player.closeStream(1), true);
  assert.equal(player.closeStream(1), false);
  assert.equal(player.getStats().streams, 0);

  // Open another stream and verify close() tears down all streams and is idempotent
  player.enqueuePcm({ handle: 5, sampleRate: 48000, channels: 1, samples: new Float32Array([0.1]) });
  player.close();
  player.close();
  assert.equal(player.getStats().streams, 0);
  assert.equal(events.filter((e) => e.type === "close").length, 2);
});

test("WebAudioPlayer audioworklet backend, processor queue compaction, underrun/overrun, and teardown", async () => {
  const origNode = globalThis.AudioWorkletNode;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;
  const posted = [];
  const revokedUrls = [];
  let workletSource = null;
  let disconnected = 0;

  URL.createObjectURL = (blob) => {
    blob.text().then((txt) => {
      workletSource = txt;
    });
    return "blob:fex-test-worklet";
  };
  URL.revokeObjectURL = (url) => {
    revokedUrls.push(url);
  };
  globalThis.AudioWorkletNode = class MockAudioWorkletNode {
    constructor() {
      this.port = {
        postMessage: (msg) => posted.push({ ...msg }),
      };
    }
    connect() {}
    disconnect() {
      disconnected += 1;
    }
  };

  class MockWorkletAudioContext {
    constructor() {
      this.destination = {};
      this.audioWorklet = {
        addModule: () => Promise.resolve(),
      };
    }
    createBuffer() {
      return { getChannelData: () => new Float32Array(0) };
    }
    close() {
      return Promise.resolve();
    }
  }

  try {
    const player = createWebAudioPlayer({ audioContextCtor: MockWorkletAudioContext });
    assert.equal(player.getStats().backend, "audioworklet");
    // Wait microtasks for addModule() and blob.text()
    await new Promise((r) => setTimeout(r, 10));

    assert.equal(
      player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([0.5, -0.5]) }),
      1,
    );
    player.setPaused(1, true);
    player.setPaused(1, false);
    assert.equal(posted.length, 3);
    assert.equal(posted[0].type, "pcm");
    assert.equal(posted[1].type, "pause");
    assert.equal(posted[1].paused, true);
    assert.equal(posted[2].paused, false);

    // Exercise generated FexPcmWorkletProcessor directly (underrun, overrun compaction, pause, clear)
    assert.ok(workletSource);
    let ProcessorCtor = null;
    class BaseAudioWorkletProcessor {
      constructor() {
        this.port = { onmessage: null };
      }
    }
    const fn = new Function("AudioWorkletProcessor", "registerProcessor", workletSource);
    fn(BaseAudioWorkletProcessor, (_name, ctor) => {
      ProcessorCtor = ctor;
    });
    const proc = new ProcessorCtor();

    // 1. Underrun on empty queue outputs zeros
    const outEmpty = [[new Float32Array(4), new Float32Array(4)]];
    outEmpty[0][0].fill(1);
    outEmpty[0][1].fill(1);
    assert.equal(proc.process([], outEmpty), true);
    assert.deepEqual(Array.from(outEmpty[0][0]), [0, 0, 0, 0]);
    assert.deepEqual(Array.from(outEmpty[0][1]), [0, 0, 0, 0]);

    // 2. Push 40 chunks (triggering queueHead >= 32 compaction) and verify exact FIFO sample output
    for (let i = 1; i <= 40; i++) {
      proc.port.onmessage({ data: { type: "pcm", samples: new Float32Array([i * 0.01, -i * 0.01]) } });
    }
    const out40 = [[new Float32Array(40), new Float32Array(40)]];
    proc.process([], out40);
    assert.ok(Math.abs(out40[0][0][0] - 0.01) < 1e-6);
    assert.ok(Math.abs(out40[0][0][39] - 0.4) < 1e-6);
    assert.ok(Math.abs(out40[0][1][39] + 0.4) < 1e-6);

    // 3. Pause outputs silence without discarding queued samples; clear drops queue
    proc.port.onmessage({ data: { type: "pcm", samples: new Float32Array([0.75, -0.75]) } });
    proc.port.onmessage({ data: { type: "pause", paused: true } });
    const outPaused = [[new Float32Array(2), new Float32Array(2)]];
    proc.process([], outPaused);
    assert.deepEqual(Array.from(outPaused[0][0]), [0, 0]);

    proc.port.onmessage({ data: { type: "pause", paused: false } });
    proc.port.onmessage({ data: { type: "clear" } });
    const outCleared = [[new Float32Array(2), new Float32Array(2)]];
    proc.process([], outCleared);
    assert.deepEqual(Array.from(outCleared[0][0]), [0, 0]);

    player.close();
    assert.equal(disconnected, 1);
    assert.deepEqual(revokedUrls, ["blob:fex-test-worklet"]);
  } finally {
    if (origNode === undefined) delete globalThis.AudioWorkletNode;
    else globalThis.AudioWorkletNode = origNode;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }
});

test("WebAudioPlayer handles addModule rejection after close and throwing AudioWorklet port safely", async () => {
  const origNode = globalThis.AudioWorkletNode;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;
  const revokedUrls = [];
  let rejectAddModule;

  URL.createObjectURL = () => "blob:fex-test-reject";
  URL.revokeObjectURL = (u) => revokedUrls.push(u);

  try {
    // 1. close() called while addModule() is still pending, then addModule() rejects
    class PendingCtx {
      constructor() {
        this.state = "running";
        this.audioWorklet = {
          addModule: () =>
            new Promise((_res, rej) => {
              rejectAddModule = rej;
            }),
        };
      }
      createBuffer() {
        return {};
      }
      close() {
        this.state = "closed";
        return Promise.resolve();
      }
    }
    globalThis.AudioWorkletNode = class {};
    const p1 = createWebAudioPlayer({ audioContextCtor: PendingCtx });
    assert.equal(p1.getStats().backend, "audioworklet");
    p1.close();
    rejectAddModule(new Error("worklet load aborted"));
    await Promise.resolve();
    await Promise.resolve();
    // Backend must remain audioworklet (not flip to buffersource after close) and URL revoked once
    assert.equal(p1.getStats().backend, "audioworklet");
    assert.deepEqual(revokedUrls, ["blob:fex-test-reject"]);

    // 2. Throwing worklet port on postMessage does not crash enqueuePcm or setPaused
    class ReadyCtx {
      constructor() {
        this.state = "running";
        this.destination = {};
        this.audioWorklet = { addModule: () => Promise.resolve() };
      }
      close() {
        return Promise.resolve();
      }
    }
    globalThis.AudioWorkletNode = class {
      constructor() {
        this.port = {
          postMessage() {
            throw new Error("port detached");
          },
          close() {},
        };
      }
      connect() {}
      disconnect() {}
    };
    const p2 = createWebAudioPlayer({ audioContextCtor: ReadyCtx });
    await Promise.resolve();
    await Promise.resolve();
    assert.equal(p2.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([0.1, -0.1]) }), 1);
    assert.equal(p2.setPaused(1, true), true);
    p2.close();
  } finally {
    if (origNode === undefined) delete globalThis.AudioWorkletNode;
    else globalThis.AudioWorkletNode = origNode;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }
});

test("WebAudioPlayer deduplicates concurrent AudioContext.resume() calls and survives sync resume/close throws", async () => {
  let resumeCalls = 0;
  let resolveResume;
  let throwSyncResume = false;
  let bufferCreates = 0;

  class RaceCtx {
    constructor() {
      this.state = "suspended";
      this.currentTime = 0;
    }
    resume() {
      resumeCalls += 1;
      if (throwSyncResume) {
        throw new Error("sync resume boom");
      }
      return new Promise((res) => {
        resolveResume = () => {
          this.state = "running";
          res();
        };
      });
    }
    createBuffer(channels, frames) {
      bufferCreates += 1;
      return {
        getChannelData: () => new Float32Array(frames),
        numberOfChannels: channels,
      };
    }
    createBufferSource() {
      return {
        buffer: null,
        connect() {},
        start() {},
      };
    }
    close() {
      throw new Error("sync close boom");
    }
  }

  const player = createWebAudioPlayer({ audioContextCtor: RaceCtx });
  const samples = new Float32Array([0.1, -0.1, 0.2, -0.2]);

  // Multiple enqueuePcm calls while suspended & resume in flight must trigger only 1 resume()
  player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples });
  player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples });
  await Promise.resolve();
  assert.equal(resumeCalls, 1);

  resolveResume();
  await Promise.resolve();
  await Promise.resolve();

  // Synchronous throw from resume() when suspended again must not crash enqueuePcm()
  throwSyncResume = true;
  // Simulate external suspend by creating a second player whose ctx.state stays suspended
  const player2 = createWebAudioPlayer({ audioContextCtor: RaceCtx });
  assert.equal(player2.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples }), 2);
  await Promise.resolve();
  assert.equal(resumeCalls, 2);

  // Synchronous throw from close() must not escape player.close()
  player.close();
  player2.close();
  assert.ok(bufferCreates >= 2);
});

test("WebAudioPlayer queues initial PCM chunks during async addModule and flushes on ready or buffersource fallback", async () => {
  const origNode = globalThis.AudioWorkletNode;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;
  const posted = [];
  let resolveAdd;
  let rejectAdd;

  globalThis.AudioWorkletNode = class {
    constructor() {
      this.port = {
        postMessage: (m) => posted.push({ ...m, samples: m.samples ? new Float32Array(m.samples) : null }),
        close() {},
      };
    }
    connect() {}
    disconnect() {}
  };
  URL.createObjectURL = () => "blob:mock-pending";
  URL.revokeObjectURL = () => {};

  try {
    // 1. Queued while addModule pending, flushed when addModule resolves
    class PendingWorkletCtx {
      constructor() {
        this.state = "running";
        this.destination = {};
        this.audioWorklet = {
          addModule: () => new Promise((res) => { resolveAdd = res; }),
        };
      }
      close() {}
    }
    const p1 = createWebAudioPlayer({ audioContextCtor: PendingWorkletCtx });
    const chunk = new Float32Array([0.25, -0.25, 0.5, -0.5]);
    assert.equal(p1.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: chunk }), 2);
    assert.equal(p1.getStats().framesPlayed, 0);
    assert.equal(posted.length, 0);

    resolveAdd();
    await Promise.resolve();
    await Promise.resolve();
    assert.equal(posted.length, 1);
    assert.equal(p1.getStats().framesPlayed, 2);
    p1.close();

    // 2. Queued while addModule pending, flushed to buffersource when addModule rejects
    let bsScheduled = 0;
    class FallbackCtx {
      constructor() {
        this.state = "running";
        this.currentTime = 0;
        this.destination = {};
        this.audioWorklet = {
          addModule: () => new Promise((_, rej) => { rejectAdd = rej; }),
        };
      }
      createBuffer(channels, frames) {
        return { getChannelData: () => new Float32Array(frames), numberOfChannels: channels };
      }
      createBufferSource() {
        return { buffer: null, connect() {}, start() { bsScheduled += 1; } };
      }
      close() {}
    }
    const p2 = createWebAudioPlayer({ audioContextCtor: FallbackCtx });
    assert.equal(p2.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: chunk }), 2);
    assert.equal(bsScheduled, 0);
    rejectAdd(new Error("addModule blocked"));
    await Promise.resolve();
    await Promise.resolve();
    assert.equal(p2.getStats().backend, "buffersource");
    assert.equal(bsScheduled, 1);
    assert.equal(p2.getStats().framesPlayed, 2);
    p2.close();
  } finally {
    if (origNode === undefined) delete globalThis.AudioWorkletNode;
    else globalThis.AudioWorkletNode = origNode;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }
});

test("WebAudioPlayer pendingWorkletChunks enforces 64-chunk cap, closeStream purge, and paused skip", async () => {
  const origNode = globalThis.AudioWorkletNode;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;
  const posted = [];
  let resolveAdd;

  globalThis.AudioWorkletNode = class {
    constructor() {
      this.port = {
        postMessage: (m) => posted.push(m),
        close() {},
      };
    }
    connect() {}
    disconnect() {}
  };
  URL.createObjectURL = () => "blob:mock-cap";
  URL.revokeObjectURL = () => {};

  try {
    class PendingCtx {
      constructor() {
        this.state = "running";
        this.destination = {};
        this.audioWorklet = {
          addModule: () => new Promise((res) => { resolveAdd = res; }),
        };
      }
      close() {}
    }
    const p = createWebAudioPlayer({ audioContextCtor: PendingCtx });
    const chunk = new Float32Array([0.1, -0.1]);

    // Enqueue 70 chunks on stream 1 (exceeds 64 cap -> keeps 64), 2 on stream 2 (closed), 2 on stream 3 (paused)
    for (let i = 0; i < 70; i += 1) {
      p.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: chunk });
    }
    p.enqueuePcm({ handle: 2, sampleRate: 48000, channels: 2, samples: chunk });
    p.enqueuePcm({ handle: 3, sampleRate: 48000, channels: 2, samples: chunk });
    assert.equal(p.closeStream(2), true);
    assert.equal(p.setPaused(3, true), true);

    resolveAdd();
    await Promise.resolve();
    await Promise.resolve();

    // Only the 62 remaining stream-1 chunks in the 64-entry ring are flushed (stream 2 closed, stream 3 paused)
    assert.equal(posted.length, 62);
    assert.equal(p.getStats().framesPlayed, 62);
    p.close();
  } finally {
    if (origNode === undefined) delete globalThis.AudioWorkletNode;
    else globalThis.AudioWorkletNode = origNode;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }
});

test("FexPcmWorkletProcessor duplicates mono (channels=1) samples to L/R without 2x stride skip", () => {
  const src = fs.readFileSync(
    path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"),
    "utf8",
  );
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  assert.ok(m, "WORKLET_PROCESSOR_SOURCE should exist");

  let registeredCtor = null;
  class MockAudioWorkletProcessor {
    constructor() {
      this.port = { onmessage: null };
    }
  }
  const fn = new Function(
    "AudioWorkletProcessor",
    "registerProcessor",
    `${m[1]}; return FexPcmWorkletProcessor;`,
  );
  const Ctor = fn(MockAudioWorkletProcessor, (_name, cls) => {
    registeredCtor = cls;
  });
  assert.equal(registeredCtor, Ctor);

  const proc = new Ctor();
  const mono = new Float32Array([0.125, -0.25, 0.5, -0.75]);
  proc.port.onmessage({ data: { type: "pcm", handle: 1, sampleRate: 44100, channels: 1, samples: mono } });

  const outL = new Float32Array(4);
  const outR = new Float32Array(4);
  assert.equal(proc.process([], [[outL, outR]]), true);
  assert.deepEqual(Array.from(outL), [0.125, -0.25, 0.5, -0.75]);
  assert.deepEqual(Array.from(outR), [0.125, -0.25, 0.5, -0.75]);
});

test("WebAudioPlayer tracks queuedFrames, underruns, and resets queued state on closeStream", () => {
  const { MockAudioContext } = makeMockBuffersourceCtor();
  const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  assert.equal(player.getStats().queuedFrames, 0);

  player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array(4800 * 2) });
  assert.equal(player.getStats().queuedFrames, 4800);

  // Closing the last stream cleanly resets queuedFrames / nextStartTime
  assert.equal(player.closeStream(1), true);
  assert.equal(player.getStats().queuedFrames, 0);
  player.close();

  // Verify FexPcmWorkletProcessor underrun & queuedFrames accounting after first PCM
  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  let Ctor = null;
  class BaseProc {
    constructor() {
      this.posted = [];
      this.port = { onmessage: null, postMessage: (msg) => this.posted.push(msg) };
    }
  }
  new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
    BaseProc,
    (_n, cls) => {
      Ctor = cls;
    },
  );
  const proc = new Ctor();
  proc.port.onmessage({ data: { type: "pcm", handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([0.1, -0.1, 0.2, -0.2]) } });
  assert.equal(proc.queuedFrames, 2);
  const out = [[new Float32Array(5), new Float32Array(5)]];
  proc.process([], out);
  assert.equal(proc.queuedFrames, 0);
  assert.equal(proc.underruns, 1);
  assert.equal(proc.underrunFrames, 3);

  proc.port.onmessage({ data: { type: "clear" } });
  assert.equal(proc.queuedFrames, 0);
  assert.ok(proc.posted.some((p) => p.type === "stats" && p.queuedFrames === 0 && p.underruns === 1));
});

test("FexPcmWorkletProcessor isolates clear(handle) per stream and WebAudioPlayer guards NaN RMS + single-clear close", () => {
  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  let Ctor = null;
  class BaseProc {
    constructor() {
      this.posted = [];
      this.port = { onmessage: null, postMessage: (msg) => this.posted.push(msg) };
    }
  }
  new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
    BaseProc,
    (_n, cls) => {
      Ctor = cls;
    },
  );
  const proc = new Ctor();
  proc.port.onmessage({ data: { type: "pcm", handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.1, 0.2]) } });
  proc.port.onmessage({ data: { type: "pcm", handle: 2, sampleRate: 48000, channels: 1, samples: new Float32Array([0.5, 0.6, 0.7]) } });
  assert.equal(proc.queuedFrames, 5);

  // Clearing handle 1 must preserve handle 2's 3 queued frames
  proc.port.onmessage({ data: { type: "clear", handle: 1 } });
  assert.equal(proc.queuedFrames, 3);
  const outL = new Float32Array(3);
  const outR = new Float32Array(3);
  proc.process([], [[outL, outR]]);
  assert.ok(Math.abs(outL[0] - 0.5) < 1e-6);
  assert.ok(Math.abs(outL[2] - 0.7) < 1e-6);
  assert.equal(proc.queuedFrames, 0);

  // NaN samples must not poison lastRms/peakRms
  const player = createWebAudioPlayer();
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([Number.NaN, 0.5]) }), 2);
  assert.ok(Number.isFinite(player.getStats().lastRms));
  assert.ok(Number.isFinite(player.getStats().peakRms));
  player.close();
});

test("FexPcmWorkletProcessor resets hasReceivedPcm on clear and honors per-handle pause/resume without underruns", () => {
  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  let Ctor = null;
  class BaseProc {
    constructor() {
      this.posted = [];
      this.port = { onmessage: null, postMessage: (msg) => this.posted.push(msg) };
    }
  }
  new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
    BaseProc,
    (_n, cls) => {
      Ctor = cls;
    },
  );
  const proc = new Ctor();
  proc.port.onmessage({ data: { type: "pcm", handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.4, 0.6]) } });
  proc.port.onmessage({ data: { type: "pause", handle: 1, paused: true } });

  const outL = new Float32Array(2);
  const outR = new Float32Array(2);
  proc.process([], [[outL, outR]]);
  assert.deepEqual(Array.from(outL), [0, 0]);
  assert.equal(proc.queuedFrames, 2);
  assert.equal(proc.underruns, 0);

  // Resume handle 1 -> plays queued frames
  proc.port.onmessage({ data: { type: "pause", handle: 1, paused: false } });
  proc.process([], [[outL, outR]]);
  assert.ok(Math.abs(outL[0] - 0.4) < 1e-6);
  assert.equal(proc.queuedFrames, 0);

  // Clear handle 1 (last stream) resets hasReceivedPcm so subsequent idle process() does NOT count phantom underruns
  proc.port.onmessage({ data: { type: "clear", handle: 1 } });
  proc.process([], [[outL, outR]]);
  assert.equal(proc.underruns, 0);
  assert.equal(proc.underrunFrames, 0);
});

test("WebAudioPlayer rejects NaN sampleRate/channels and FexPcmWorkletProcessor compacts queue without slice", () => {
  const player = createWebAudioPlayer();
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: Number.NaN, channels: 2, samples: new Float32Array([0.1, 0.2]) }),
    0,
  );
  assert.equal(
    player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: Number.POSITIVE_INFINITY, samples: new Float32Array([0.1, 0.2]) }),
    0,
  );
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 2, samples: new Float32Array([0.1, 0.2]) }), 1);
  assert.equal(player.getStats().framesEnqueued, 1);
  assert.equal(player.getStats().framesPlayed, 1);
  player.close();

  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  let Ctor = null;
  class BaseProc {
    constructor() {
      this.posted = [];
      this.port = { onmessage: null, postMessage: (msg) => this.posted.push(msg) };
    }
  }
  new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
    BaseProc,
    (_n, cls) => {
      Ctor = cls;
    },
  );
  const proc = new Ctor();
  const origSlice = Array.prototype.slice;
  let sliceCalls = 0;
  Array.prototype.slice = function (...args) {
    sliceCalls += 1;
    return origSlice.apply(this, args);
  };
  try {
    for (let i = 0; i < 40; i += 1) {
      proc.port.onmessage({
        data: { type: "pcm", handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.25]) },
      });
    }
    const outL = new Float32Array(40);
    const outR = new Float32Array(40);
    proc.process([], [[outL, outR]]);
    assert.equal(sliceCalls, 0);
    assert.equal(proc.queuedFrames, 0);
    assert.ok(Math.abs(outL[39] - 0.25) < 1e-6);
  } finally {
    Array.prototype.slice = origSlice;
  }
});

test("WebAudioPlayer close() detaches worklet port.onmessage, closes port, and disconnects even when postMessage throws", async () => {
  const origNode = globalThis.AudioWorkletNode;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;

  let portClosed = false;
  let disconnected = false;
  let createdPort = null;
  let revokedUrl = null;
  class MockWorkletNode {
    constructor() {
      this.port = {
        onmessage: null,
        postMessage: (msg) => {
          if (msg?.type === "clear") throw new Error("detached port");
        },
        close: () => {
          portClosed = true;
        },
      };
      createdPort = this.port;
    }
    connect() {}
    disconnect() {
      disconnected = true;
    }
  }
  class MockCtx {
    constructor() {
      this.state = "running";
      this.destination = {};
      this.audioWorklet = { addModule: async () => {} };
    }
    close() {
      this.state = "closed";
      return Promise.resolve();
    }
  }

  globalThis.AudioWorkletNode = MockWorkletNode;
  URL.createObjectURL = () => "blob:mock-worklet-close";
  URL.revokeObjectURL = (u) => {
    revokedUrl = u;
  };
  try {
    const p = createWebAudioPlayer({ audioContextCtor: MockCtx });
    await new Promise((r) => setTimeout(r, 10));
    assert.ok(createdPort);
    assert.equal(typeof createdPort.onmessage, "function");

    p.close();
    assert.equal(createdPort.onmessage, null);
    assert.equal(portClosed, true);
    assert.equal(disconnected, true);
    assert.equal(revokedUrl, "blob:mock-worklet-close");
  } finally {
    if (origNode === undefined) delete globalThis.AudioWorkletNode;
    else globalThis.AudioWorkletNode = origNode;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }
});
