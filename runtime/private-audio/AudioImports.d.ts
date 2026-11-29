// SPDX-License-Identifier: MIT

export const FEX_AUDIO_ABI_VERSION: number;
export const FEX_AUDIO_RING_HEADER_BYTES: number;

export const FexAudioFormat: {
  readonly S16LE: 1;
  readonly F32LE: 2;
  readonly S32LE: 3;
};

export const FexAudioStreamFlags: {
  readonly NONE: 0;
  readonly PAUSED: 1;
};

export interface AudioStreamOpenEvent {
  handle: number;
  sampleRate: number;
  channels: number;
  format: number;
  frameBytes: number;
  capacityBytes: number;
}

export interface AudioStreamWriteEvent {
  handle: number;
  bytesWritten: number;
  queuedBytes: number;
}

export interface AudioPcmChunkEvent {
  handle: number;
  sampleRate: number;
  channels: number;
  samples: Float32Array;
}

export interface AudioStreamPauseEvent {
  handle: number;
  paused: boolean;
}

export interface AudioStreamCloseEvent {
  handle: number;
}

export interface AudioStreamInfo {
  handle: number;
  sampleRate: number;
  channels: number;
  format: number;
  frameBytes: number;
  capacityBytes: number;
  paused: boolean;
  totalBytesWritten: number;
  totalBytesConsumed: number;
  underrunCount: number;
}

export interface AudioConsumeResult {
  framesRead: number;
  bytesRead: number;
  underrun: boolean;
  pcm: Uint8Array;
}

export function createAudioImports(options: {
  memory: WebAssembly.Memory;
  onStreamOpen?: (event: AudioStreamOpenEvent) => void;
  onStreamWrite?: (event: AudioStreamWriteEvent) => void;
  onPcmChunk?: (chunk: AudioPcmChunkEvent) => void;
  onStreamPause?: (event: AudioStreamPauseEvent) => void;
  onStreamClose?: (event: AudioStreamCloseEvent) => void;
  maxStreams?: number;
}): {
  imports: {
    fex_audio_v1: {
      stream_open(
        sampleRate: number,
        channels: number,
        format: number,
        ringGuestPtr: bigint,
        capacityBytes: number,
      ): number;
      stream_write_notify(handle: number, bytesWritten: number): number;
      stream_pause(handle: number, paused: number): number;
      stream_close(handle: number): number;
    };
  };
  getStream(handle: number): AudioStreamInfo | undefined;
  consumeFrames(handle: number, maxFrames: number): AudioConsumeResult | null;
  retire(): void;
  close(): void;
};
