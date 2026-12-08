// SPDX-License-Identifier: MIT
// Queued-frame delay tracking, underrun accounting, and clean stop-drain reset
// adapted from MIT-licensed pithings/unkernel (js/core/sound-ring.ts); see THIRD_PARTY_NOTICES.md.

const WORKLET_PROCESSOR_SOURCE = `
class FexPcmWorkletProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.queue = [];
    this.queueChannels = [];
    this.queueHandles = [];
    this.queueHead = 0;
    this.readIndex = 0;
    this.paused = false;
    this.pausedHandles = new Set();
    this.queuedFrames = 0;
    this.underruns = 0;
    this.underrunFrames = 0;
    this.hasReceivedPcm = false;
    this.inUnderrun = false;
    this.processCalls = 0;
    this.statsMsg = {
      type: "stats",
      queuedFrames: 0,
      underruns: 0,
      underrunFrames: 0,
    };
    const postStats = () => {
      this.statsMsg.queuedFrames = this.queuedFrames;
      this.statsMsg.underruns = this.underruns;
      this.statsMsg.underrunFrames = this.underrunFrames;
      this.port.postMessage?.(this.statsMsg);
    };
    this.postStats = postStats;
    this.port.onmessage = (ev) => {
      const msg = ev.data;
      if (!msg) return;
      if (msg.type === "pcm" && msg.samples) {
        const ch = msg.channels > 0 ? (msg.channels | 0) : 2;
        const frames = ch === 2 ? (msg.samples.length >>> 1) : ch === 1 ? msg.samples.length : Math.floor(msg.samples.length / ch);
        this.queue.push(msg.samples);
        this.queueChannels.push(ch);
        this.queueHandles.push(msg.handle ?? 0);
        this.queuedFrames += frames;
        this.hasReceivedPcm = true;
        this.inUnderrun = false;
      } else if (msg.type === "pause") {
        if (msg.handle === undefined) {
          this.paused = Boolean(msg.paused);
        } else if (msg.paused) {
          this.pausedHandles.add(msg.handle);
        } else {
          this.pausedHandles.delete(msg.handle);
        }
        this.inUnderrun = false;
      } else if (msg.type === "clear") {
        if (msg.handle === undefined) {
          this.queue.length = 0;
          this.queueChannels.length = 0;
          this.queueHandles.length = 0;
          this.queueHead = 0;
          this.readIndex = 0;
          this.queuedFrames = 0;
          this.pausedHandles.clear();
          this.hasReceivedPcm = false;
        } else {
          const targetHandle = msg.handle;
          this.pausedHandles.delete(targetHandle);
          if (this.queueHead < this.queueHandles.length && this.queueHandles[this.queueHead] === targetHandle) {
            this.readIndex = 0;
          }
          let writeIdx = 0;
          let remainingFrames = 0;
          for (let i = this.queueHead; i < this.queue.length; i += 1) {
            if (this.queueHandles[i] === targetHandle) continue;
            const s = this.queue[i];
            const c = this.queueChannels[i] || 2;
            const h = this.queueHandles[i];
            this.queue[writeIdx] = s;
            this.queueChannels[writeIdx] = c;
            this.queueHandles[writeIdx] = h;
            const totalSamples = writeIdx === 0 && i === this.queueHead ? (s.length - this.readIndex) : s.length;
            remainingFrames += c === 2 ? (totalSamples >>> 1) : c === 1 ? totalSamples : Math.floor(totalSamples / c);
            writeIdx += 1;
          }
          this.queue.length = writeIdx;
          this.queueChannels.length = writeIdx;
          this.queueHandles.length = writeIdx;
          this.queueHead = 0;
          this.queuedFrames = remainingFrames;
          if (writeIdx === 0) {
            this.readIndex = 0;
            this.hasReceivedPcm = false;
          }
        }
        this.inUnderrun = false;
        this.postStats();
      } else if (msg.type === "stats") {
        this.postStats();
      }
    };
  }
  process(inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) return true;
    const chCount = out.length;
    const frameCount = out[0].length;
    if (
      this.paused ||
      (this.pausedHandles.size > 0 &&
        this.queueHead < this.queueHandles.length &&
        this.pausedHandles.has(this.queueHandles[this.queueHead]))
    ) {
      for (let c = 0; c < chCount; c += 1) out[c].fill(0);
      return true;
    }
    const out0 = out[0];
    const out1 = chCount >= 2 ? out[1] : null;
    for (let f = 0; f < frameCount; f += 1) {
      let sampleL = 0;
      let sampleR = 0;
      if (this.queueHead < this.queue.length) {
        this.inUnderrun = false;
        const cur = this.queue[this.queueHead];
        const srcCh = this.queueChannels[this.queueHead] || 2;
        if (srcCh === 1) {
          sampleL = cur[this.readIndex] || 0;
          sampleR = sampleL;
          this.readIndex += 1;
        } else {
          sampleL = cur[this.readIndex] || 0;
          sampleR = cur[this.readIndex + 1] !== undefined ? cur[this.readIndex + 1] : sampleL;
          this.readIndex += srcCh;
        }
        if (this.queuedFrames > 0) this.queuedFrames -= 1;
        if (this.readIndex >= cur.length) {
          this.queue[this.queueHead] = null;
          this.queueHead += 1;
          this.readIndex = 0;
          if (this.queueHead >= this.queue.length) {
            this.queue.length = 0;
            this.queueChannels.length = 0;
            this.queueHandles.length = 0;
            this.queueHead = 0;
          } else if (this.queueHead >= 32 && this.queueHead * 2 >= this.queue.length) {
            const rem = this.queue.length - this.queueHead;
            this.queue.copyWithin(0, this.queueHead);
            this.queueChannels.copyWithin(0, this.queueHead);
            this.queueHandles.copyWithin(0, this.queueHead);
            this.queue.length = rem;
            this.queueChannels.length = rem;
            this.queueHandles.length = rem;
            this.queueHead = 0;
          }
        }
      } else if (this.hasReceivedPcm) {
        if (!this.inUnderrun) {
          this.inUnderrun = true;
          this.underruns += 1;
        }
        this.underrunFrames += 1;
      }
      if (out0) out0[f] = sampleL;
      if (out1) out1[f] = sampleR;
    }
    this.processCalls += 1;
    if ((this.processCalls & 15) === 0) {
      this.postStats();
    }
    return true;
  }
}
registerProcessor("fex-pcm-worklet", FexPcmWorkletProcessor);
`;

function computeRms(samples, full = false) {
  if (!samples || samples.length === 0) {
    return 0;
  }
  const step = full ? 1 : Math.max(1, samples.length >> 6);
  let sumSq = 0;
  let count = 0;
  for (let i = 0; i < samples.length; i += step) {
    const v = samples[i];
    if (Number.isFinite(v)) {
      sumSq += v * v;
    }
    count += 1;
  }
  const rms = count > 0 ? Math.sqrt(sumSq / count) : 0;
  return Number.isFinite(rms) ? rms : 0;
}

export function createWebAudioPlayer(options = {}) {
  const { audioContextCtor, onStateChange, enableRmsTelemetry = false } = options;
  const Ctor =
    audioContextCtor ||
    (typeof globalThis !== "undefined"
      ? globalThis.AudioContext || globalThis.webkitAudioContext
      : undefined);

  let ctx = null;
  let workletNode = null;
  let workletReady = false;
  let workletBlobUrl = null;
  let backend = "headless";
  let nextStartTime = 0;
  const MAX_PENDING_WORKLET_CHUNKS = 64;
  const pendingWorkletChunks = [];

  if (typeof Ctor === "function") {
    try {
      ctx = new Ctor();
      if (
        ctx &&
        ctx.audioWorklet &&
        typeof ctx.audioWorklet.addModule === "function" &&
        typeof Blob !== "undefined" &&
        typeof URL !== "undefined" &&
        typeof URL.createObjectURL === "function" &&
        typeof AudioWorkletNode !== "undefined"
      ) {
        backend = "audioworklet";
        const blob = new Blob([WORKLET_PROCESSOR_SOURCE], { type: "application/javascript" });
        workletBlobUrl = URL.createObjectURL(blob);
        Promise.resolve(ctx.audioWorklet.addModule(workletBlobUrl))
          .then(() => {
            if (closed || !ctx || ctx.state === "closed") {
              pendingWorkletChunks.length = 0;
              pendingWorkletFrames = 0;
              return;
            }
            workletNode = new AudioWorkletNode(ctx, "fex-pcm-worklet", {
              numberOfInputs: 0,
              numberOfOutputs: 1,
              outputChannelCount: [2],
            });
            if (ctx.destination) {
              workletNode.connect(ctx.destination);
            }
            if (workletNode.port) {
              workletNode.port.onmessage = (ev) => {
                const msg = ev?.data;
                if (!msg || msg.type !== "stats") return;
                if (typeof msg.queuedFrames === "number") workletQueuedFrames = Math.max(0, msg.queuedFrames | 0);
                if (typeof msg.underruns === "number") workletUnderruns = Math.max(0, msg.underruns | 0);
                if (typeof msg.underrunFrames === "number") workletUnderrunFrames = Math.max(0, msg.underrunFrames | 0);
              };
            }
            workletReady = true;
            for (let i = 0; i < pendingWorkletChunks.length; i += 1) {
              const c = pendingWorkletChunks[i];
              const s = streams.get(c.handle);
              if (!s || s.paused) continue;
              postWorkletPcm(c.handle, c.sampleRate, c.channels, c.samples);
              framesPlayed += c.frames;
              s.framesPlayed += c.frames;
              workletQueuedFrames += c.frames;
            }
            pendingWorkletChunks.length = 0;
            pendingWorkletFrames = 0;
          })
          .catch(() => {
            if (!closed) {
              backend = ctx && typeof ctx.createBuffer === "function" ? "buffersource" : "headless";
              if (backend === "buffersource" && ctx && ctx.state !== "closed") {
                for (let i = 0; i < pendingWorkletChunks.length; i += 1) {
                  const c = pendingWorkletChunks[i];
                  const s = streams.get(c.handle);
                  if (!s || s.paused) continue;
                  scheduleBufferSource(c.samples, c.sampleRate, c.channels, c.frames);
                  framesPlayed += c.frames;
                  s.framesPlayed += c.frames;
                }
              }
            }
            pendingWorkletChunks.length = 0;
            pendingWorkletFrames = 0;
          })
          .finally(() => {
            if (workletBlobUrl && typeof URL !== "undefined" && typeof URL.revokeObjectURL === "function") {
              URL.revokeObjectURL(workletBlobUrl);
              workletBlobUrl = null;
            }
          });
      } else if (ctx && typeof ctx.createBuffer === "function") {
        backend = "buffersource";
      } else {
        ctx = null;
        backend = "headless";
      }
    } catch {
      ctx = null;
      backend = "headless";
    }
  }

  const streams = new Map();
  let lastStreamHandle = -1;
  let lastStream = null;
  const workletPcmMsg = { type: "pcm", handle: 0, sampleRate: 0, channels: 0, samples: null };
  let chunksReceived = 0;
  let framesEnqueued = 0;
  let framesPlayed = 0;
  let pendingWorkletFrames = 0;
  let workletQueuedFrames = 0;
  let workletUnderruns = 0;
  let workletUnderrunFrames = 0;
  let lastSampleRate = 48000;
  let peakRms = 0;
  let lastRms = 0;
  let closed = false;
  let resumePromise = null;

  function emitState(ev) {
    if (typeof onStateChange === "function") {
      onStateChange(ev);
    }
  }

  function ensureStream(handle, sampleRate, channels) {
    if (handle === lastStreamHandle && lastStream !== null) {
      lastStream.sampleRate = sampleRate;
      lastStream.channels = channels;
      return lastStream;
    }
    let s = streams.get(handle);
    if (!s) {
      s = {
        handle,
        sampleRate,
        channels,
        paused: false,
        framesEnqueued: 0,
        framesPlayed: 0,
      };
      streams.set(handle, s);
      emitState({ type: "open", handle, sampleRate, channels, backend });
    } else {
      s.sampleRate = sampleRate;
      s.channels = channels;
    }
    lastStreamHandle = handle;
    lastStream = s;
    return s;
  }

  function scheduleBufferSource(samples, sampleRate, channels, frames) {
    if (!ctx || typeof ctx.createBuffer !== "function") {
      return;
    }
    const buf = ctx.createBuffer(channels, frames, sampleRate);
    if (channels === 1) {
      const ch0 = buf.getChannelData(0);
      if (samples.length === frames) {
        ch0.set(samples);
      } else {
        for (let f = 0; f < frames; f += 1) {
          ch0[f] = samples[f];
        }
      }
    } else if (channels === 2) {
      const ch0 = buf.getChannelData(0);
      const ch1 = buf.getChannelData(1);
      for (let f = 0, s = 0; f < frames; f += 1, s += 2) {
        ch0[f] = samples[s] || 0;
        ch1[f] = samples[s + 1] || 0;
      }
    } else {
      for (let ch = 0; ch < channels; ch += 1) {
        const channelData = buf.getChannelData(ch);
        for (let f = 0, s = ch; f < frames; f += 1, s += channels) {
          channelData[f] = samples[s] || 0;
        }
      }
    }
    const src = ctx.createBufferSource();
    src.buffer = buf;
    if (ctx.destination) {
      src.connect(ctx.destination);
    }
    const now = typeof ctx.currentTime === "number" ? ctx.currentTime : 0;
    const startAt = Math.max(now, nextStartTime);
    src.start(startAt);
    nextStartTime = startAt + frames / sampleRate;
  }

  function postWorkletPcm(handle, sampleRate, channels, f32) {
    if (!workletNode || !workletNode.port) return;
    workletPcmMsg.handle = handle;
    workletPcmMsg.sampleRate = sampleRate;
    workletPcmMsg.channels = channels;
    workletPcmMsg.samples = f32;
    try {
      workletNode.port.postMessage(workletPcmMsg);
    } catch {
      // ignore closed/detached port
    } finally {
      workletPcmMsg.samples = null;
    }
  }

  function enqueuePcm({ handle = 1, sampleRate = 48000, channels = 2, samples } = {}) {
    if (
      closed ||
      !samples ||
      samples.length === 0 ||
      !Number.isFinite(channels) ||
      channels <= 0 ||
      !Number.isFinite(sampleRate) ||
      sampleRate <= 0
    ) {
      return 0;
    }
    const isInputF32 = samples instanceof Float32Array;
    const f32 = isInputF32 ? samples : new Float32Array(samples);
    const frames =
      channels === 2 ? (f32.length >>> 1) : channels === 1 ? f32.length : Math.floor(f32.length / channels);
    if (frames <= 0) {
      return 0;
    }

    const stream = ensureStream(handle, sampleRate, channels);
    const fullRms = Boolean(
      enableRmsTelemetry || (typeof globalThis !== "undefined" && globalThis.__fexAudioRmsTelemetry),
    );
    lastRms = computeRms(f32, fullRms);
    if (lastRms > peakRms) {
      peakRms = lastRms;
    }
    chunksReceived += 1;
    framesEnqueued += frames;
    stream.framesEnqueued += frames;
    lastSampleRate = sampleRate;

    if (!stream.paused) {
      if (ctx && ctx.state === "suspended" && typeof ctx.resume === "function" && !resumePromise) {
        const targetCtx = ctx;
        try {
          resumePromise = Promise.resolve(targetCtx.resume())
            .catch(() => {})
            .finally(() => {
              resumePromise = null;
            });
        } catch {
          resumePromise = null;
        }
      }
      if (backend === "audioworklet") {
        if (workletReady && workletNode && workletNode.port) {
          postWorkletPcm(handle, sampleRate, channels, f32);
          framesPlayed += frames;
          stream.framesPlayed += frames;
          workletQueuedFrames += frames;
        } else {
          if (pendingWorkletChunks.length >= MAX_PENDING_WORKLET_CHUNKS) {
            const dropped = pendingWorkletChunks.shift();
            if (dropped) pendingWorkletFrames = Math.max(0, pendingWorkletFrames - dropped.frames);
          }
          pendingWorkletChunks.push({
            handle,
            sampleRate,
            channels,
            samples: isInputF32 ? new Float32Array(f32) : f32,
            frames,
          });
          pendingWorkletFrames += frames;
        }
      } else if (backend === "buffersource" && ctx && ctx.state !== "closed") {
        scheduleBufferSource(f32, sampleRate, channels, frames);
        framesPlayed += frames;
        stream.framesPlayed += frames;
      } else {
        framesPlayed += frames;
        stream.framesPlayed += frames;
      }
    }

    return frames;
  }

  function setPaused(handle, paused) {
    if (closed) return false;
    const stream = handle === lastStreamHandle && lastStream !== null ? lastStream : streams.get(handle);
    if (!stream) {
      return false;
    }
    stream.paused = Boolean(paused);
    if (workletReady && workletNode && workletNode.port) {
      try {
        workletNode.port.postMessage({ type: "pause", handle, paused: stream.paused });
      } catch {
        // ignore closed/detached port
      }
    }
    emitState({ type: "pause", handle, paused: stream.paused, backend });
    return true;
  }

  function closeStreamInternal(handle, skipWorkletClear) {
    const existed = streams.delete(handle);
    if (existed) {
      if (pendingWorkletChunks.length > 0) {
        for (let i = pendingWorkletChunks.length - 1; i >= 0; i -= 1) {
          if (pendingWorkletChunks[i].handle === handle) {
            pendingWorkletFrames = Math.max(0, pendingWorkletFrames - pendingWorkletChunks[i].frames);
            pendingWorkletChunks.splice(i, 1);
          }
        }
      }
      if (streams.size === 0) {
        nextStartTime = 0;
        pendingWorkletFrames = 0;
        workletQueuedFrames = 0;
      }
      if (handle === lastStreamHandle) {
        lastStreamHandle = -1;
        lastStream = null;
      }
      if (!skipWorkletClear && workletReady && workletNode && workletNode.port) {
        try {
          workletNode.port.postMessage({ type: "clear", handle });
        } catch {
          // ignore
        }
      }
      emitState({ type: "close", handle, backend });
    }
    return existed;
  }

  function closeStream(handle) {
    return closeStreamInternal(handle, false);
  }

  function getQueuedFrames() {
    if (closed) return 0;
    if (backend === "audioworklet") {
      return workletReady ? workletQueuedFrames : pendingWorkletFrames;
    }
    if (backend === "buffersource" && ctx && typeof ctx.currentTime === "number") {
      const remSec = Math.max(0, nextStartTime - ctx.currentTime);
      return Math.round(remSec * lastSampleRate);
    }
    return 0;
  }

  function getStats() {
    return {
      streams: streams.size,
      chunksReceived,
      framesEnqueued,
      framesPlayed,
      queuedFrames: getQueuedFrames(),
      underruns: workletUnderruns,
      underrunFrames: workletUnderrunFrames,
      peakRms,
      lastRms,
      backend,
    };
  }

  function close() {
    if (closed) return;
    closed = true;
    pendingWorkletChunks.length = 0;
    pendingWorkletFrames = 0;
    workletQueuedFrames = 0;
    for (const handle of streams.keys()) {
      closeStreamInternal(handle, true);
    }
    lastStreamHandle = -1;
    lastStream = null;
    if (workletNode) {
      const port = workletNode.port;
      if (port) {
        try {
          port.postMessage?.({ type: "clear" });
        } catch {
          // ignore
        }
        port.onmessage = null;
        try {
          port.close?.();
        } catch {
          // ignore
        }
      }
      try {
        workletNode.disconnect();
      } catch {
        // ignore
      }
      workletNode = null;
      workletReady = false;
    }
    if (workletBlobUrl && typeof URL !== "undefined" && typeof URL.revokeObjectURL === "function") {
      URL.revokeObjectURL(workletBlobUrl);
      workletBlobUrl = null;
    }
    nextStartTime = 0;
    if (ctx) {
      const targetCtx = ctx;
      ctx = null;
      if (targetCtx.state !== "closed" && typeof targetCtx.close === "function") {
        try {
          Promise.resolve(targetCtx.close()).catch(() => {});
        } catch {
          // ignore sync close errors
        }
      }
    }
  }

  return {
    enqueuePcm,
    setPaused,
    closeStream,
    getStats,
    close,
  };
}
