// SPDX-License-Identifier: MIT

export interface SnapshotEncodeMeta {
  pageSize?: number;
  fingerprint?: string | null;
  diskUid?: string | null;
  diskWriteGeneration?: number | null;
  compress?: boolean;
  [key: string]: unknown;
}

export interface SnapshotDecodeOptions {
  expectedFingerprint?: string | null;
  expectedDiskUid?: string | null;
  expectedDiskWriteGeneration?: number | null;
  target?: Uint8Array | null;
}

export interface SnapshotDecodedMeta {
  version: number;
  pageSize: number;
  memoryBytes: number;
  nonZeroPages: number;
  fingerprint: string | null;
  diskUid: string | null;
  diskWriteGeneration: number | null;
  [key: string]: unknown;
}

export interface SnapshotDecodeResult {
  meta: SnapshotDecodedMeta;
  memory: Uint8Array;
  pages: Uint32Array;
}

export function computeCrc32(bytes: Uint8Array, start?: number, end?: number): number;

export function isZeroPage(bytes: Uint8Array, offset?: number, len?: number): boolean;

export function encodeMemorySnapshot(
  memoryBytes: Uint8Array | ArrayBuffer,
  meta?: SnapshotEncodeMeta,
): Uint8Array;

export function encodeMemorySnapshotCompressed(
  memoryBytes: Uint8Array | ArrayBuffer,
  meta?: SnapshotEncodeMeta,
): Promise<Uint8Array>;

export function decodeMemorySnapshot(
  encoded: Uint8Array | ArrayBuffer,
  opts?: SnapshotDecodeOptions,
): SnapshotDecodeResult;

export function decodeMemorySnapshotCompressed(
  encoded: Uint8Array | ArrayBuffer,
  opts?: SnapshotDecodeOptions,
): Promise<SnapshotDecodeResult>;
