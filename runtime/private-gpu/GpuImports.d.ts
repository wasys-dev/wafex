// SPDX-License-Identifier: MIT

export interface GpuBatchEvent {
  ctxHandle: number;
  flags: number;
  commands: Array<Record<string, unknown>>;
}

export interface GpuSwapBuffersEvent {
  ctxHandle: number;
  dispHandle: number;
  swapInterval: number;
}

export function createGpuImports(options: {
  memory: WebAssembly.Memory;
  display?: unknown;
  backend?: unknown;
  gpuDevice?: unknown;
  canvasContext?: unknown;
  gl?: unknown;
  onBatch?: (event: GpuBatchEvent) => void;
  onSwapBuffers?: (event: GpuSwapBuffersEvent) => void;
  maxContexts?: number;
}): {
  imports: {
    fex_gpu_v1: {
      context_create(
        dispHandle: number,
        cmdRingPtr: bigint,
        cmdRingBytes: number,
        stagingPtr: bigint,
        stagingBytes: number,
      ): number;
      context_destroy(ctxHandle: number): number;
      submit(ctxHandle: number, writeOffset: number, flags: number): number;
    };
  };
  backend: unknown;
  retire(): void;
  close(): void;
};
