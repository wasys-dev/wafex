export type NagaSpirvCompiler = (
  spvBytes: Uint8Array | ArrayBufferView | ArrayBuffer,
  info?: unknown
) => string;

export function createNagaSpirvCompiler(
  wasmBytes: Uint8Array | ArrayBuffer
): NagaSpirvCompiler;

export function lowerPushConstantsWgsl(wgsl: string): {
  wgsl: string;
  pushConstantGroup: number | null;
  lowered: boolean;
};

export function createIndexedDbWgslCache(dbName?: string): {
  backend: string;
  get(hash: string): Promise<string | undefined>;
  set(hash: string, wgsl: string): Promise<void>;
  loadAll(targetMap?: Map<string, string>): Promise<number>;
  size(): number;
  flush(): Promise<void>;
};
