// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";

import { createWebAudioPlayer } from "../runtime/private-audio/WebAudioPlayer.js";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");

function makeMockBuffersourceCtor({ suspended = false, onResume, onClose } = {}) {
  const scheduled = [];
  let activeContext = null;
  class MockAudioContext {
    constructor() {
      activeContext = this;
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
        disconnect: () => {},
        stop: () => {
          if (src.scheduledRecord) src.scheduledRecord.stopped = true;
        },
        start: (t, offset = 0, duration = null) => {
          src.scheduledRecord = {
            startAt: t,
            offsetSeconds: offset,
            durationSeconds: duration,
            channels: src.buffer.channels,
            length: src.buffer.length,
            sampleRate: src.buffer.sampleRate,
            chData: src.buffer.chData,
            source: src,
            stopped: false,
          };
          scheduled.push(src.scheduledRecord);
        },
      };
      return src;
    }
    close() {
      onClose?.();
      return Promise.resolve();
    }
  }
  return { MockAudioContext, scheduled, get context() { return activeContext; } };
}

test("WebAudioPlayer headless fallback and invalid channel/sampleRate/samples guards", () => {
  const player = createWebAudioPlayer();
  assert.equal(player.getStats().backend, "headless");

  assert.equal(player.enqueuePcm(), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 0, channels: 2, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: -48000, channels: 2, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 0, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: -2, samples: [0.5, 0.5] }), 0);
  assert.equal(player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1.5, samples: [0.5, 0.5] }), 0);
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

test("WebAudioPlayer isolates stream delivery from throwing state listeners", () => {
  const player = createWebAudioPlayer({ onStateChange: () => { throw new Error("listener failure"); } });
  assert.equal(player.enqueuePcm({ handle: 7, sampleRate: 48000, channels: 1, samples: new Float32Array([0.25]) }), 1);
  assert.equal(player.getStats().streams, 1);
  assert.equal(player.closeStream(7), true);
  assert.equal(player.getStats().streams, 0);
  player.close();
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

test("WebAudioPlayer exposes a synchronous gesture resume and tracks BufferSource completion/cleanup", async () => {
  let resumeCalls = 0;
  let stopped = 0;
  let disconnected = 0;
  const sources = [];
  class MockAudioContext {
    constructor() {
      this.state = "suspended";
      this.currentTime = 0;
      this.destination = {};
    }
    resume() {
      resumeCalls += 1;
      this.state = "running";
      return Promise.resolve();
    }
    createBuffer(channels, frames) {
      return { getChannelData: () => new Float32Array(frames), numberOfChannels: channels };
    }
    createBufferSource() {
      const source = {
        buffer: null,
        connect() {},
        start(startAt) { source.startAt = startAt; },
        stop() { stopped += 1; },
        disconnect() { disconnected += 1; },
      };
      sources.push(source);
      return source;
    }
    close() {
      this.state = "closed";
      return Promise.resolve();
    }
  }

  const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  assert.equal(player.getStats().audioContextState, "suspended");
  const resumePromise = player.resume();
  // resume() invokes AudioContext.resume() before returning to preserve user activation.
  assert.equal(resumeCalls, 1);
  assert.equal(await resumePromise, true);
  assert.equal(await player.resume(), true);
  assert.equal(resumeCalls, 1);

  player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.1, 0.2]) });
  player.enqueuePcm({ handle: 2, sampleRate: 48000, channels: 1, samples: new Float32Array([0.3, 0.4]) });
  assert.equal(sources.length, 2);
  assert.equal(sources[0].startAt, 0);
  assert.ok(sources[1].startAt > sources[0].startAt);
  assert.equal(player.getStats().framesPlayed, 4);
  assert.equal(player.getStats().framesRendered, 0);

  sources[0].onended();
  assert.equal(player.getStats().framesRendered, 2);
  assert.equal(player.closeStream(2), true);
  assert.equal(stopped, 1);
  assert.equal(disconnected, 2); // natural end plus explicit cancellation
  player.close();
});

test("WebAudioPlayer explicit gesture resume retries even while a background resume promise is pending", async () => {
  const resumeResolvers = [];
  let resumeCalls = 0;
  let ctxRef = null;
  class PendingResumeContext {
    constructor() {
      this.state = "suspended";
      this.currentTime = 0;
      this.destination = {};
      ctxRef = this;
    }
    resume() {
      resumeCalls += 1;
      return new Promise((resolve) => resumeResolvers.push(resolve));
    }
    createBuffer(channels, frames) {
      return { getChannelData: () => new Float32Array(frames), numberOfChannels: channels };
    }
    createBufferSource() {
      return { buffer: null, connect() {}, start() {}, stop() {}, disconnect() {} };
    }
    close() { this.state = "closed"; return Promise.resolve(); }
  }

  const player = createWebAudioPlayer({ audioContextCtor: PendingResumeContext });
  player.enqueuePcm({ handle: 1, sampleRate: 48000, channels: 1, samples: new Float32Array([0.5]) });
  assert.equal(resumeCalls, 1); // best-effort background resume
  assert.equal(player.getStats().framesPlayed, 0); // retained in the bounded host queue
  assert.equal(player.getStats().queuedFrames, 1);

  const gestureResume = player.resume();
  assert.equal(resumeCalls, 2); // must call native resume again in the trusted stack
  ctxRef.state = "running";
  for (const resolve of resumeResolvers) resolve();
  assert.equal(await gestureResume, true);
  assert.equal(player.getStats().framesPlayed, 1);
  assert.equal(player.getStats().queuedFrames, 1);
  player.close();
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
  assert.equal(player.getStats().framesPlayed, 3);
  assert.equal(scheduled.length, 4); // original tail and paused write resume before the new chunk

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

test("WebAudioPlayer BufferSource pause keeps only the unplayed offset and leaves other handles scheduled", () => {
  const mock = makeMockBuffersourceCtor();
  const { MockAudioContext, scheduled } = mock;
  const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  const handleOneWave = new Float32Array([0.1, 0.2, 0.3, 0.4]);
  player.enqueuePcm({ handle: 1, sampleRate: 4, channels: 1, samples: handleOneWave });
  player.enqueuePcm({ handle: 2, sampleRate: 4, channels: 1, samples: new Float32Array([0.8, 0.9]) });
  assert.equal(scheduled.length, 2);

  mock.context.currentTime = 2.5; // half of handle 1's one-second source has played
  assert.equal(player.setPaused(1, true), true);
  assert.equal(scheduled[0].stopped, true);
  assert.equal(scheduled[1].stopped, false); // handle 2 keeps its scheduled window
  assert.equal(player.getStats().framesDropped, 0);
  assert.equal(player.getStats().framesRendered, 2);

  assert.equal(player.setPaused(1, false), true);
  assert.equal(scheduled.length, 3);
  const resumed = scheduled[2];
  assert.equal(resumed.startAt, 3.5); // after the still-running handle 2 source
  assert.equal(resumed.offsetSeconds, 0.5);
  assert.equal(resumed.durationSeconds, 0.5);
  assert.deepEqual(Array.from(resumed.chData[0]).slice(2), [0.30000001192092896, 0.4000000059604645]);
  assert.equal(player.getStats().framesDropped, 0);
  player.close();
});

test("WebAudioPlayer keeps BufferSource pause queues bounded and drains them as capacity returns", () => {
  const mock = makeMockBuffersourceCtor();
  const { MockAudioContext, scheduled } = mock;
  const player = createWebAudioPlayer({ audioContextCtor: MockAudioContext });
  for (let i = 0; i < 64; i += 1) {
    player.enqueuePcm({ handle: 9, sampleRate: 48000, channels: 1, samples: new Float32Array([i / 100]) });
  }
  player.enqueuePcm({ handle: 9, sampleRate: 48000, channels: 1, samples: new Float32Array([0.9]) });
  assert.equal(scheduled.length, 64);
  assert.equal(player.getStats().framesDropped, 1);

  assert.equal(player.setPaused(9, true), true);
  for (let i = 0; i < 65; i += 1) {
    player.enqueuePcm({ handle: 9, sampleRate: 48000, channels: 1, samples: new Float32Array([0.5 + i / 1000]) });
  }
  assert.equal(player.getStats().framesDropped, 2); // reject newest write at the bounded pending-queue limit
  assert.equal(player.setPaused(9, false), true);
  assert.equal(scheduled.length, 128); // 64 retained sources resumed; 64 new frames remain host-queued

  mock.context.currentTime = scheduled[64].startAt + scheduled[64].durationSeconds;
  scheduled[64].source.onended();
  assert.equal(scheduled.length, 129); // completion frees a slot for the next queued paused write
  assert.equal(player.getStats().framesDropped, 2);
  player.close();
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

test("WebAudioPlayer pendingWorkletChunks enforces its cap while retaining paused audio until resume", async () => {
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
    p.enqueuePcm({ handle: 2, sampleRate: 48000, channels: 2, samples: chunk });
    p.enqueuePcm({ handle: 3, sampleRate: 48000, channels: 2, samples: chunk });
    p.enqueuePcm({ handle: 3, sampleRate: 48000, channels: 2, samples: chunk });
    assert.equal(p.closeStream(2), true);
    const droppedBeforePause = p.getStats().framesDropped;
    assert.equal(p.setPaused(3, true), true);
    assert.equal(p.getStats().framesDropped, droppedBeforePause);

    resolveAdd();
    await Promise.resolve();
    await Promise.resolve();

    // All 60 surviving stream-1 chunks flush; the 2 paused stream-3 chunks remain queued.
    assert.equal(posted.filter((message) => message.type === "pcm").length, 60);
    assert.equal(p.getStats().framesPlayed, 60);
    assert.equal(p.getStats().queuedFrames, 62); // 60 submitted plus 2 preserved for paused handle 3
    assert.equal(p.setPaused(3, false), true);
    assert.equal(posted.filter((message) => message.type === "pcm").length, 62);
    assert.deepEqual(posted.filter((message) => message.type === "pcm").slice(-2).map((message) => message.handle), [3, 3]);
    assert.equal(p.getStats().framesPlayed, 62);
    p.close();
  } finally {
    if (origNode === undefined) delete globalThis.AudioWorkletNode;
    else globalThis.AudioWorkletNode = origNode;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }
});

test("WebAudioPlayer bounds suspended PCM before MessagePort and resumes with the newest buffered audio", async () => {
  const origNode = globalThis.AudioWorkletNode;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;
  const posted = [];
  const workletPorts = [];
  const resumeResolvers = [];
  let resumeCalls = 0;
  let ctxRef = null;
  globalThis.AudioWorkletNode = class {
    constructor() {
      this.port = {
        onmessage: null,
        postMessage(message) {
          posted.push({ ...message, samples: message.samples ? new Float32Array(message.samples) : null });
        },
        close() {},
      };
      workletPorts.push(this.port);
    }
    connect() {}
    disconnect() {}
  };
  URL.createObjectURL = () => "blob:bounded-suspended-queue";
  URL.revokeObjectURL = () => {};

  class SuspendedWorkletContext {
    constructor() {
      this.state = "suspended";
      this.currentTime = 0;
      this.destination = {};
      this.audioWorklet = { addModule: () => Promise.resolve() };
      this.stateListeners = new Set();
      ctxRef = this;
    }
    addEventListener(_type, listener) { this.stateListeners.add(listener); }
    removeEventListener(_type, listener) { this.stateListeners.delete(listener); }
    dispatchStateChange() {
      for (const listener of this.stateListeners) listener();
    }
    resume() {
      resumeCalls += 1;
      return new Promise((resolve) => resumeResolvers.push(resolve));
    }
    close() { this.state = "closed"; return Promise.resolve(); }
  }

  const hadSampleRate = Object.hasOwn(globalThis, "sampleRate");
  const previousSampleRate = globalThis.sampleRate;
  globalThis.sampleRate = 48000;
  try {
    const player = createWebAudioPlayer({ audioContextCtor: SuspendedWorkletContext });
    await new Promise((resolve) => setTimeout(resolve, 0));

    for (let i = 0; i < 100; i += 1) {
      player.enqueuePcm({
        handle: 1,
        sampleRate: 48000,
        channels: 1,
        samples: new Float32Array([i / 100]),
      });
    }
    assert.equal(resumeCalls, 1);
    assert.equal(posted.length, 0); // suspended context never accumulates a MessagePort backlog
    assert.equal(player.getStats().pcmFramesReceived, 100);
    assert.equal(player.getStats().framesPlayed, 0);
    assert.equal(player.getStats().queuedFrames, 64);
    assert.equal(player.getStats().framesDropped, 36);

    const gestureResume = player.resume();
    assert.equal(resumeCalls, 2); // explicit gesture retries native resume
    ctxRef.state = "running";
    ctxRef.dispatchStateChange();
    for (const resolve of resumeResolvers) resolve();
    assert.equal(await gestureResume, true);
    assert.equal(posted.length, 64);
    assert.ok(Math.abs(posted[0].samples[0] - 0.36) < 1e-6);
    assert.ok(Math.abs(posted[63].samples[0] - 0.99) < 1e-6);
    assert.equal(player.getStats().framesPlayed, 64);

    // The worklet's own queue also caps defensively and renders the newest retained frame first.
    const source = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
    const match = source.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
    let ProcessorCtor = null;
    class BaseProcessor {
      constructor() { this.port = { onmessage: null, postMessage() {} }; }
    }
    new Function("AudioWorkletProcessor", "registerProcessor", `${match[1]}; return FexPcmWorkletProcessor;`)(
      BaseProcessor,
      (_name, ctor) => { ProcessorCtor = ctor; },
    );
    const processor = new ProcessorCtor();
    for (let i = 0; i < 100; i += 1) {
      processor.port.onmessage({ data: {
        type: "pcm", handle: 1, sampleRate: 48000, channels: 1,
        samples: new Float32Array([i / 100]),
      } });
    }
    assert.equal(processor.queue.length - processor.queueHead, 64);
    assert.equal(processor.queuedFrames, 64);
    assert.equal(processor.droppedFrames, 36);
    const outL = new Float32Array(1);
    const outR = new Float32Array(1);
    processor.process([], [[outL, outR]]);
    assert.ok(Math.abs(outL[0] - 0.36) < 1e-6);

    // If the worklet stops acknowledging PCM while the context says running,
    // keep the MessagePort at 64 outstanding chunks and bound the host queue too.
    for (let i = 100; i < 200; i += 1) {
      player.enqueuePcm({
        handle: 1,
        sampleRate: 48000,
        channels: 1,
        samples: new Float32Array([i / 100]),
      });
    }
    assert.equal(posted.length, 64);
    assert.equal(player.getStats().queuedFrames, 128);
    assert.equal(player.getStats().framesDropped, 72);

    workletPorts[0].onmessage({ data: {
      type: "stats",
      queuedFrames: 32,
      queuedChunks: 32,
      receivedFrames: 64,
      receivedChunks: 64,
      underruns: 0,
      underrunFrames: 0,
      renderedFrames: 0,
      nonSilentFrames: 0,
      droppedFrames: 0,
    } });
    assert.equal(posted.length, 96); // refill only the 32 acknowledged slots
    assert.equal(player.getStats().queuedFrames, 96);

    player.close();
  } finally {
    if (hadSampleRate) globalThis.sampleRate = previousSampleRate;
    else delete globalThis.sampleRate;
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
  proc.port.onmessage({ data: { type: "pcm", handle: 1, sampleRate: 48000, channels: 1, samples: mono } });

  const outL = new Float32Array(4);
  const outR = new Float32Array(4);
  assert.equal(proc.process([], [[outL, outR]]), true);
  assert.deepEqual(Array.from(outL), [0.125, -0.25, 0.5, -0.75]);
  assert.deepEqual(Array.from(outR), [0.125, -0.25, 0.5, -0.75]);
});

test("FexPcmWorkletProcessor resamples 44.1 kHz continuously across chunks and reports rendered signal", () => {
  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  assert.ok(m, "WORKLET_PROCESSOR_SOURCE should exist");

  const hadSampleRate = Object.hasOwn(globalThis, "sampleRate");
  const previousSampleRate = globalThis.sampleRate;
  globalThis.sampleRate = 48000;
  try {
    let Ctor = null;
    class MockAudioWorkletProcessor {
      constructor() {
        this.port = { onmessage: null, postMessage() {} };
      }
    }
    new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
      MockAudioWorkletProcessor,
      (_name, ctor) => { Ctor = ctor; },
    );
    const proc = new Ctor();
    proc.port.onmessage({ data: {
      type: "pcm", handle: 9, sampleRate: 44100, channels: 1,
      samples: new Float32Array([0, 1, 2, 3, 4, 5, 6, 7, 8, 9]),
    } });
    proc.port.onmessage({ data: {
      type: "pcm", handle: 9, sampleRate: 44100, channels: 1,
      samples: new Float32Array([10, 11, 12, 13, 14, 15, 16, 17, 18, 19]),
    } });

    const outL = new Float32Array(11);
    const outR = new Float32Array(11);
    proc.process([], [[outL, outR]]);
    assert.ok(Math.abs(outL[10] - 9.1875) < 1e-5);
    assert.equal(outR[10], outL[10]);
    assert.equal(proc.queuedFrames, 10);
    assert.equal(proc.renderedFrames, 11);
    assert.equal(proc.nonSilentFrames, 10);

    const nextL = new Float32Array(1);
    const nextR = new Float32Array(1);
    proc.process([], [[nextL, nextR]]);
    assert.ok(Math.abs(nextL[0] - 10.10625) < 1e-4);
    assert.equal(nextR[0], nextL[0]);
  } finally {
    if (hadSampleRate) globalThis.sampleRate = previousSampleRate;
    else delete globalThis.sampleRate;
  }
});

test("FexPcmWorkletProcessor freezes a stream's phase while another stream continues", () => {
  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  assert.ok(m);
  const hadSampleRate = Object.hasOwn(globalThis, "sampleRate");
  const previousSampleRate = globalThis.sampleRate;
  globalThis.sampleRate = 48000;
  try {
    let Ctor = null;
    class BaseProc {
      constructor() { this.port = { onmessage: null, postMessage() {} }; }
    }
    new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
      BaseProc,
      (_name, ctor) => { Ctor = ctor; },
    );
    const proc = new Ctor();
    proc.port.onmessage({ data: {
      type: "pcm", handle: 5, sampleRate: 44100, channels: 1,
      samples: new Float32Array([0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7]),
    } });
    const first = [[new Float32Array(1), new Float32Array(1)]];
    proc.process([], first);
    assert.ok(Math.abs(first[0][0][0] - 0.1) < 1e-6);
    assert.ok(Math.abs(proc.readIndex - 0.91875) < 1e-8);

    proc.port.onmessage({ data: { type: "pause", handle: 5, paused: true } });
    assert.equal(proc.queuedFrames, 7);
    assert.equal(proc.droppedFrames, 0);
    assert.equal(proc.streamPhase.get(5), 0.91875);
    proc.port.onmessage({ data: {
      type: "pcm", handle: 6, sampleRate: 48000, channels: 1,
      samples: new Float32Array([0.8, 0.9]),
    } });
    const otherStream = [[new Float32Array(2), new Float32Array(2)]];
    proc.process([], otherStream);
    assert.ok(Math.abs(otherStream[0][0][0] - 0.8) < 1e-6);
    assert.ok(Math.abs(otherStream[0][0][1] - 0.9) < 1e-6);
    assert.equal(proc.queuedFrames, 7);
    assert.equal(proc.underruns, 0);

    proc.port.onmessage({ data: { type: "pause", handle: 5, paused: false } });
    const resumed = [[new Float32Array(7), new Float32Array(7)]];
    proc.process([], resumed);
    const expected = [0.191875, 0.28375, 0.375625, 0.4675, 0.559375, 0.65125, 0.7];
    for (let i = 0; i < expected.length; i += 1) {
      assert.ok(Math.abs(resumed[0][0][i] - expected[i]) < 1e-5, `resumed frame ${i} continues the saved phase`);
    }
    assert.equal(proc.queuedFrames, 0);

    proc.port.onmessage({ data: { type: "clear", handle: 5 } });
    assert.equal(proc.streamPhase.has(5), false);
    proc.port.onmessage({ data: {
      type: "pcm", handle: 5, sampleRate: 44100, channels: 1,
      samples: new Float32Array([0.25, 0.75]),
    } });
    const afterClose = [[new Float32Array(1), new Float32Array(1)]];
    proc.process([], afterClose);
    assert.equal(afterClose[0][0][0], 0.25);
  } finally {
    if (hadSampleRate) globalThis.sampleRate = previousSampleRate;
    else delete globalThis.sampleRate;
  }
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

test("FexPcmWorkletProcessor batches empty quantum remainder and preserves pause/resume accounting", () => {
  const src = fs.readFileSync(path.join(REPO_ROOT, "runtime/private-audio/WebAudioPlayer.js"), "utf8");
  const m = src.match(/const WORKLET_PROCESSOR_SOURCE = `([\s\S]*?)`;/);
  assert.ok(m, "WORKLET_PROCESSOR_SOURCE should exist");

  let Ctor = null;
  class BaseProc {
    constructor() {
      this.posted = [];
      this.port = { onmessage: null, postMessage: (msg) => this.posted.push(msg) };
    }
  }
  new Function("AudioWorkletProcessor", "registerProcessor", `${m[1]}; return FexPcmWorkletProcessor;`)(
    BaseProc,
    (_name, ctor) => { Ctor = ctor; },
  );

  const hadSampleRate = Object.hasOwn(globalThis, "sampleRate");
  const previousSampleRate = globalThis.sampleRate;
  globalThis.sampleRate = 48000;
  try {
    const proc = new Ctor();
    const makeOutput = (frames, extra = false) => {
      const left = new Float32Array(frames).fill(9);
      const right = new Float32Array(frames).fill(9);
      const channels = [left, right];
      if (extra) channels.push(new Float32Array(frames).fill(7));
      return { channels, left, right };
    };

    // Silence before the first PCM chunk is not an underrun and is not counted
    // as rendered PCM. The unused third channel retains the existing behavior.
    const preStart = makeOutput(3, true);
    proc.process([], [preStart.channels]);
    assert.deepEqual(Array.from(preStart.left), [0, 0, 0]);
    assert.deepEqual(Array.from(preStart.right), [0, 0, 0]);
    assert.deepEqual(Array.from(preStart.channels[2]), [7, 7, 7]);
    assert.equal(proc.renderedFrames, 0);
    assert.equal(proc.underruns, 0);
    assert.equal(proc.underrunFrames, 0);

    // A partial quantum renders its two PCM frames and batches the remaining
    // silence into the same underrun-frame total as per-frame processing.
    proc.port.onmessage({ data: {
      type: "pcm", handle: 1, sampleRate: 48000, channels: 1,
      samples: new Float32Array([0.25, 0.5]),
    } });
    const partial = makeOutput(5, true);
    proc.process([], [partial.channels]);
    assert.deepEqual(Array.from(partial.left), [0.25, 0.5, 0, 0, 0]);
    assert.deepEqual(Array.from(partial.right), [0.25, 0.5, 0, 0, 0]);
    assert.deepEqual(Array.from(partial.channels[2]), [7, 7, 7, 7, 7]);
    assert.equal(proc.queuedFrames, 0);
    assert.equal(proc.renderedFrames, 2);
    assert.equal(proc.nonSilentFrames, 2);
    assert.equal(proc.underruns, 1);
    assert.equal(proc.underrunFrames, 3);

    // Paused queued data suppresses underrun accounting. New chunks for that
    // handle remain queued until resume, then render in order before silence.
    proc.port.onmessage({ data: {
      type: "pcm", handle: 7, sampleRate: 48000, channels: 1,
      samples: new Float32Array([0.75, 1]),
    } });
    proc.port.onmessage({ data: { type: "pause", handle: 7, paused: true } });
    const held = makeOutput(3);
    proc.process([], [held.channels]);
    assert.deepEqual(Array.from(held.left), [0, 0, 0]);
    assert.equal(proc.queuedFrames, 2);
    assert.equal(proc.underruns, 1);
    assert.equal(proc.underrunFrames, 3);

    proc.port.onmessage({ data: {
      type: "pcm", handle: 7, sampleRate: 48000, channels: 1,
      samples: new Float32Array([0.625]),
    } });
    proc.port.onmessage({ data: { type: "pause", handle: 7, paused: false } });
    const resumed = makeOutput(4);
    proc.process([], [resumed.channels]);
    assert.deepEqual(Array.from(resumed.left), [0.75, 1, 0.625, 0]);
    assert.deepEqual(Array.from(resumed.right), [0.75, 1, 0.625, 0]);
    assert.equal(proc.queuedFrames, 0);
    assert.equal(proc.renderedFrames, 5);
    assert.equal(proc.underruns, 2);
    assert.equal(proc.underrunFrames, 4);

    // Periodic stats still publish on the sixteenth active process call.
    proc.posted.length = 0;
    for (let i = 0; i < 12; i += 1) {
      const empty = makeOutput(1);
      proc.process([], [empty.channels]);
      assert.equal(empty.left[0], 0);
      assert.equal(empty.right[0], 0);
    }
    assert.equal(proc.processCalls, 16);
    assert.equal(proc.posted.length, 1);
    assert.equal(proc.posted[0].queuedFrames, 0);
    assert.equal(proc.posted[0].renderedFrames, 5);
    assert.equal(proc.posted[0].underruns, 2);
    assert.equal(proc.posted[0].underrunFrames, 16);
  } finally {
    if (hadSampleRate) globalThis.sampleRate = previousSampleRate;
    else delete globalThis.sampleRate;
  }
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

test("FexPcmWorkletProcessor bounds paused queues without evicting committed samples", () => {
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
  for (let i = 0; i < 64; i += 1) {
    proc.port.onmessage({ data: {
      type: "pcm", handle: 1, sampleRate: 48000, channels: 1,
      samples: new Float32Array([(i + 1) / 100]),
    } });
  }
  proc.port.onmessage({ data: { type: "pause", handle: 1, paused: true } });
  assert.equal(proc.getQueuedChunkCount(), 64);
  proc.port.onmessage({ data: {
    type: "pcm", handle: 2, sampleRate: 48000, channels: 1,
    samples: new Float32Array([0.99]),
  } });
  assert.equal(proc.getQueuedChunkCount(), 64);
  assert.equal(proc.queuedFrames, 64);
  assert.equal(proc.droppedFrames, 1); // new write rejected; paused queue stays intact

  proc.port.onmessage({ data: { type: "pause", handle: 1, paused: false } });
  const outL = new Float32Array(64);
  const outR = new Float32Array(64);
  proc.process([], [[outL, outR]]);
  assert.ok(Math.abs(outL[0] - 0.01) < 1e-6);
  assert.ok(Math.abs(outL[63] - 0.64) < 1e-6);
  assert.equal(proc.queuedFrames, 0);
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
