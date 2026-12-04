// SPDX-License-Identifier: MIT

export const FEX_DISP_CLIPBOARD_BUFFER_BYTES: number;
export function createSharedClipboardBuffer(byteLength?: number): SharedArrayBuffer | ArrayBuffer;
export function writeClipboardToSharedBuffer(sab: SharedArrayBuffer | ArrayBuffer, text: string): number;
export function readClipboardFromSharedBuffer(sab: SharedArrayBuffer | ArrayBuffer): string;

export interface DisplaySurfaceCreateEvent {
  handle: number;
  width: number;
  height: number;
  format: number;
  strideBytes: number;
  sharedInputRing: SharedArrayBuffer | ArrayBuffer;
}

export interface DisplaySurfaceDestroyEvent {
  handle: number;
}

export interface DisplayPresentEvent {
  handle: number;
  x: number;
  y: number;
  width: number;
  height: number;
  flags: number;
  pixels: Uint8Array<ArrayBuffer>;
}

export interface DisplayInputEvent {
  type: number;
  timestampMs?: number;
  keyOrButton?: number;
  modifiers?: number;
  x?: number;
  y?: number;
  dx?: number;
  dy?: number;
}

export function createDisplayImports(options: {
  memory: WebAssembly.Memory;
  onSurfaceCreate?: (event: DisplaySurfaceCreateEvent) => void;
  onSurfaceDestroy?: (event: DisplaySurfaceDestroyEvent) => void;
  onPresent?: (event: DisplayPresentEvent) => void;
  onClipboardSet?: (text: string) => void;
  sharedInputRing?: SharedArrayBuffer | ArrayBuffer;
  sharedClipboardBuffer?: SharedArrayBuffer | ArrayBuffer;
  maxSurfaces?: number;
  maxWidth?: number;
  maxHeight?: number;
  maxQueuedEvents?: number;
}): {
  imports: {
    fex_disp_v1: {
      surface_create(
        width: number,
        height: number,
        format: number,
        shmGuestPtr: bigint,
        strideBytes: number,
      ): number;
      surface_destroy(handle: number): number;
      surface_present(
        handle: number,
        x: number,
        y: number,
        w: number,
        h: number,
        flags: number,
      ): number;
      poll_events(handle: number, ringPtr: bigint, maxEvents: number): number;
      clipboard_set(utf8Ptr: bigint | number, utf8Len: number): number;
      clipboard_get(outPtr: bigint | number, outCap: number): number;
    };
  };
  sharedInputRing: SharedArrayBuffer | ArrayBuffer;
  sharedClipboardBuffer: SharedArrayBuffer | ArrayBuffer;
  getSurface(handle: number): {
    handle: number;
    width: number;
    height: number;
    format: number;
    strideBytes: number;
    byteLength: number;
  } | undefined;
  writeSurfaceRgba(
    handle: number,
    rgbaPixels: Uint8Array,
    x?: number,
    y?: number,
    w?: number,
    h?: number,
  ): number;
  pushEvent(event: DisplayInputEvent): boolean;
  getInputStats(): {
    pollEventsCalls: number;
    sharedRingPopped: number;
    eventsDelivered: number;
    queuedEvents: number;
  };
  retire(): void;
  close(): void;
};
