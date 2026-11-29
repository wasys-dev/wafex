// SPDX-License-Identifier: MIT

export function inspectSpirvHeader(bytes: Uint8Array): {
  valid: boolean;
  reason?: string;
  versionMajor?: number;
  versionMinor?: number;
  generator?: number;
  bound?: number;
  capabilities?: number[];
  executionModel?: number | null;
};

export function compileSpirvToWgsl(
  bytes: Uint8Array,
  options?: {
    stageHint?: number;
    cache?: Map<string, string>;
    precompiledWgsl?: Map<string, string>;
    persistentCache?: unknown;
    nagaCompile?: (bytes: Uint8Array, info: unknown) => string;
  },
): { hash: string; wgsl: string; cached: boolean; info?: unknown };

export function vkFormatToWebGpu(vkFormat: number, device?: unknown): string | null;

export function createVulkanWebGPUExecutor(options: {
  device?: unknown;
  canvasContext?: unknown;
  canvas?: unknown;
  display?: unknown;
  format?: string;
  nagaCompile?: (bytes: Uint8Array, info: unknown) => string;
  precompiledWgsl?: Map<string, string>;
  persistentCache?: unknown;
  onPresent?: (ev: { swapchainId: number; imageIndex: number; dispHandle?: number; width?: number; height?: number }) => void;
}): {
  state: unknown;
  wgslCache: Map<string, string>;
  shaderCompiler: "naga" | "builtin";
  executeBatch(commands: Array<Record<string, unknown>>): void;
  destroy(): void;
};
