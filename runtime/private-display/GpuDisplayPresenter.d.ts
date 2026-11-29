// SPDX-License-Identifier: MIT

import type {
  DisplayPresentEvent,
  DisplaySurfaceCreateEvent,
  DisplaySurfaceDestroyEvent,
} from "./DisplayImports.js";

export type DisplayPresenterBackend = "webgl2" | "canvas2d" | "none";

export interface GpuDisplayPresenterStats {
  backend: DisplayPresenterBackend;
  surfaceCount: number;
  presentCount: number;
  lastRect: { x: number; y: number; width: number; height: number } | null;
}

export interface GpuDisplayPresenter {
  readonly backend: DisplayPresenterBackend;
  disp_surface_create(handle: number, width: number, height: number): boolean;
  disp_surface_present(
    handle: number,
    x: number,
    y: number,
    width: number,
    height: number,
    pixels: Uint8Array | Uint8ClampedArray,
  ): boolean;
  disp_surface_destroy(handle: number): boolean;
  onSurfaceCreate(ev: Pick<DisplaySurfaceCreateEvent, "handle" | "width" | "height">): boolean;
  onPresent(ev: Pick<DisplayPresentEvent, "handle" | "x" | "y" | "width" | "height" | "pixels">): boolean;
  onSurfaceDestroy(ev: DisplaySurfaceDestroyEvent): boolean;
  getStats(): GpuDisplayPresenterStats;
  destroy(): void;
}

export function createGpuDisplayPresenter(options: {
  canvas: {
    width: number;
    height: number;
    getContext(contextId: string, options?: Record<string, unknown>): unknown;
  };
  preferWebGL2?: boolean;
  onError?: (err: unknown) => void;
}): GpuDisplayPresenter;
