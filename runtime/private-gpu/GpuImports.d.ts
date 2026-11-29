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
  backend?: string;
  detail?: string;
  width?: number;
  height?: number;
}

export interface GpuBackendInfo {
  kind: "webgpu" | "webgl2" | "software" | "trace" | string;
  detail: string;
  shaderCompiler?: "naga" | "builtin";
  wgslCache?: string;
  wgslCacheEntries?: number;
}

export function createGpuImports(options: {
  memory: WebAssembly.Memory;
  display?: unknown;
  backend?: unknown;
  gpuDevice?: unknown;
  canvasContext?: unknown;
  canvas?: unknown;
  gl?: unknown;
  glCanvas?: unknown;
  glDetail?: string;
  format?: string;
  detail?: string;
  nagaCompile?: (bytes: Uint8Array, info: unknown) => string;
  persistentCache?: unknown;
  onResize?: (width: number, height: number) => void;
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
  backendInfo: GpuBackendInfo;
  retire(): void;
  close(): void;
};
