// SPDX-License-Identifier: MIT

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
  sharedInputRing?: SharedArrayBuffer | ArrayBuffer;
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
    };
  };
  sharedInputRing: SharedArrayBuffer | ArrayBuffer;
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
  retire(): void;
  close(): void;
};
