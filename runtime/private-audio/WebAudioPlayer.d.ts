// SPDX-License-Identifier: MIT

export type WebAudioBackend = "audioworklet" | "buffersource" | "headless";

export interface WebAudioPcmChunk {
  handle?: number;
  sampleRate?: number;
  channels?: number;
  samples: Float32Array | ArrayLike<number>;
}

export interface WebAudioPlayerStats {
  streams: number;
  chunksReceived: number;
  framesEnqueued: number;
  framesPlayed: number;
  queuedFrames: number;
  underruns: number;
  underrunFrames: number;
  peakRms: number;
  lastRms: number;
  backend: WebAudioBackend;
}

export interface WebAudioPlayerStateEvent {
  type: "open" | "pause" | "close";
  handle: number;
  sampleRate?: number;
  channels?: number;
  paused?: boolean;
  backend: WebAudioBackend;
}

export interface WebAudioPlayer {
  enqueuePcm(chunk: WebAudioPcmChunk): number;
  setPaused(handle: number, paused: boolean): boolean;
  closeStream(handle: number): boolean;
  getStats(): WebAudioPlayerStats;
  close(): void;
}

export function createWebAudioPlayer(options?: {
  audioContextCtor?: new () => unknown;
  onStateChange?: (event: WebAudioPlayerStateEvent) => void;
}): WebAudioPlayer;
