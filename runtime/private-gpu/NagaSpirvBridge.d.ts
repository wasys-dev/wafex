export type NagaSpirvCompiler = (
  spvBytes: Uint8Array | ArrayBufferView | ArrayBuffer,
  info?: unknown
) => string;

export function createNagaSpirvCompiler(
  wasmBytes: Uint8Array | ArrayBuffer
): NagaSpirvCompiler;
