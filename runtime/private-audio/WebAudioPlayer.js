// SPDX-License-Identifier: MIT

const WORKLET_PROCESSOR_SOURCE = `
class FexPcmWorkletProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.queue = [];
    this.readIndex = 0;
    this.paused = false;
    this.port.onmessage = (ev) => {
      const msg = ev.data;
      if (!msg) return;
      if (msg.type === "pcm" && msg.samples) {
        this.queue.push(msg.samples);
      } else if (msg.type === "pause") {
        this.paused = Boolean(msg.paused);
      } else if (msg.type === "clear") {
        this.queue = [];
        this.readIndex = 0;
      }
    };
  }
  process(inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) return true;
    const chCount = out.length;
    const frameCount = out[0].length;
    if (this.paused) {
      for (let c = 0; c < chCount; c += 1) out[c].fill(0);
      return true;
    }
    for (let f = 0; f < frameCount; f += 1) {
      let sampleL = 0;
      let sampleR = 0;
      if (this.queue.length > 0) {
        const cur = this.queue[0];
        sampleL = cur[this.readIndex] || 0;
        sampleR = cur[this.readIndex + 1] !== undefined ? cur[this.readIndex + 1] : sampleL;
        this.readIndex += chCount >= 2 ? 2 : 1;
        if (this.readIndex >= cur.length) {
          this.queue.shift();
          this.readIndex = 0;
        }
      }
      if (chCount >= 1) out[0][f] = sampleL;
      if (chCount >= 2) out[1][f] = sampleR;
    }
    return true;
  }
}
registerProcessor("fex-pcm-worklet", FexPcmWorkletProcessor);
`;

function computeRms(samples) {
  if (!samples || samples.length === 0) {
    return 0;
  }
  let sumSq = 0;
  for (let i = 0; i < samples.length; i += 1) {
    const v = samples[i];
    sumSq += v * v;
  }
  return Math.sqrt(sumSq / samples.length);
}

export function createWebAudioPlayer(options = {}) {
  const { audioContextCtor, onStateChange } = options;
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
            if (!ctx) return;
            workletNode = new AudioWorkletNode(ctx, "fex-pcm-worklet", {
              numberOfInputs: 0,
              numberOfOutputs: 1,
              outputChannelCount: [2],
            });
            if (ctx.destination) {
              workletNode.connect(ctx.destination);
            }
            workletReady = true;
          })
          .catch(() => {
            backend = "buffersource";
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
  let chunksReceived = 0;
  let framesEnqueued = 0;
  let framesPlayed = 0;
  let peakRms = 0;
  let lastRms = 0;
  let closed = false;

  function emitState(ev) {
    if (typeof onStateChange === "function") {
      onStateChange(ev);
    }
  }

  function ensureStream(handle, sampleRate, channels) {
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
    }
    return s;
  }

  function scheduleBufferSource(samples, sampleRate, channels, frames) {
    if (!ctx || typeof ctx.createBuffer !== "function") {
      return;
    }
    const buf = ctx.createBuffer(channels, frames, sampleRate);
    for (let ch = 0; ch < channels; ch += 1) {
      const channelData = buf.getChannelData(ch);
      for (let f = 0; f < frames; f += 1) {
        channelData[f] = samples[f * channels + ch] || 0;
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

  function enqueuePcm({ handle = 1, sampleRate = 48000, channels = 2, samples } = {}) {
    if (closed || !samples || samples.length === 0 || channels <= 0 || sampleRate <= 0) {
      return 0;
    }
    const f32 = samples instanceof Float32Array ? samples : new Float32Array(samples);
    const frames = Math.floor(f32.length / channels);
    if (frames <= 0) {
      return 0;
    }

    const stream = ensureStream(handle, sampleRate, channels);
    lastRms = computeRms(f32);
    if (lastRms > peakRms) {
      peakRms = lastRms;
    }
    chunksReceived += 1;
    framesEnqueued += frames;
    stream.framesEnqueued += frames;

    if (!stream.paused) {
      if (backend === "audioworklet" && workletReady && workletNode && workletNode.port) {
        workletNode.port.postMessage({ type: "pcm", handle, sampleRate, channels, samples: f32 });
      } else if (backend === "buffersource" && ctx) {
        if (ctx.state === "suspended" && typeof ctx.resume === "function") {
          Promise.resolve(ctx.resume()).catch(() => {});
        }
        scheduleBufferSource(f32, sampleRate, channels, frames);
      }
      framesPlayed += frames;
      stream.framesPlayed += frames;
    }

    return frames;
  }

  function setPaused(handle, paused) {
    const stream = streams.get(handle);
    if (!stream) {
      return false;
    }
    stream.paused = Boolean(paused);
    if (workletReady && workletNode && workletNode.port) {
      workletNode.port.postMessage({ type: "pause", handle, paused: stream.paused });
    }
    emitState({ type: "pause", handle, paused: stream.paused, backend });
    return true;
  }

  function closeStream(handle) {
    const existed = streams.delete(handle);
    if (existed) {
      emitState({ type: "close", handle, backend });
    }
    return existed;
  }

  function getStats() {
    return {
      streams: streams.size,
      chunksReceived,
      framesEnqueued,
      framesPlayed,
      peakRms,
      lastRms,
      backend,
    };
  }

  function close() {
    if (closed) return;
    closed = true;
    for (const handle of Array.from(streams.keys())) {
      closeStream(handle);
    }
    if (workletNode) {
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
    if (ctx && typeof ctx.close === "function") {
      Promise.resolve(ctx.close()).catch(() => {});
      ctx = null;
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
