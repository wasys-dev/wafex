// SPDX-License-Identifier: MIT

import type { SnapshotEncodeMeta } from "./snapshot-codec.js";
import type { SnapshotStore } from "./snapshot-store.js";

export interface SnapshotBlockDeviceState {
  uid: string;
  writeGeneration: number;
  capacity?: number;
  totalBytes?: number;
}

export interface SaveMemorySnapshotOptions {
  store: SnapshotStore;
  diskId: string;
  blockDeviceState: SnapshotBlockDeviceState;
  memoryView: Uint8Array;
  extraMeta?: SnapshotEncodeMeta;
  compress?: boolean;
}

export interface SaveMemorySnapshotResult {
  saved: true;
  diskId: string;
  uid: string;
  writeGeneration: number;
  totalBytes: number;
  snapshotBytes: number;
  updatedAtMs: number;
}

export interface RestoreMemorySnapshotOptions {
  store: SnapshotStore;
  diskId: string;
  blockDeviceState: SnapshotBlockDeviceState;
  memoryView: Uint8Array;
  expectedFingerprint?: string | null;
}

export interface RestoreMemorySnapshotStats {
  diskId: string;
  uid: string;
  writeGeneration: number;
  totalBytes: number;
  memoryBytes: number;
  nonZeroPages: number;
  snapshotBytes: number;
}

export type RestoreMemorySnapshotResult =
  | {
      restored: true;
      stats: RestoreMemorySnapshotStats;
    }
  | {
      restored: false;
      reason:
        | "not-found"
        | "uid-mismatch"
        | "write-generation-mismatch"
        | "total-bytes-mismatch"
        | "incompatible"
        | "fingerprint-mismatch"
        | "decode-error";
      error?: string;
    };

export interface SnapshotSummary {
  diskId: string;
  uid: string;
  writeGeneration: number;
  totalBytes: number;
  snapshotByteLength: number;
  updatedAtMs: number;
}

export function saveMemorySnapshot(options: SaveMemorySnapshotOptions): Promise<SaveMemorySnapshotResult>;

export function restoreMemorySnapshot(
  options: RestoreMemorySnapshotOptions,
): Promise<RestoreMemorySnapshotResult>;

export function getSnapshotSummary(options: {
  store: SnapshotStore;
  diskId: string;
}): Promise<SnapshotSummary | null>;

export function invalidateMemorySnapshot(options: {
  store: SnapshotStore;
  diskId: string;
}): Promise<boolean>;
