// SPDX-License-Identifier: MIT

export type SnapshotStoreBackend = "indexeddb" | "memory";

export interface SnapshotRecord {
  diskId: string;
  uid: string;
  writeGeneration: number;
  totalBytes: number;
  snapshotBytes: Uint8Array;
  updatedAtMs: number;
}

export interface SnapshotRecordInput {
  diskId: string;
  uid: string;
  writeGeneration: number;
  totalBytes: number;
  snapshotBytes: Uint8Array | ArrayBuffer;
  updatedAtMs?: number;
}

export interface SnapshotExpectedIdentity {
  uid: string;
  writeGeneration: number;
  totalBytes: number;
}

export interface SnapshotStoreOptions {
  dbName?: string;
  storeName?: string;
  maxSnapshots?: number;
  maxTotalBytes?: number;
  indexedDB?: unknown;
  now?: () => number;
}

export interface SnapshotStore {
  readonly backend: SnapshotStoreBackend;
  readonly ready: Promise<void>;
  putSnapshot(record: SnapshotRecordInput): Promise<SnapshotRecord>;
  getSnapshot(diskId: string): Promise<SnapshotRecord | null>;
  deleteSnapshot(diskId: string): Promise<boolean>;
  listSnapshots(): Promise<SnapshotRecord[]>;
  close(): Promise<void>;
  isSnapshotCompatible: typeof isSnapshotCompatible;
}

export function isSnapshotCompatible(
  record: Partial<SnapshotRecord> | null | undefined,
  expected: SnapshotExpectedIdentity | null | undefined,
): boolean;

export function createSnapshotStore(options?: SnapshotStoreOptions): SnapshotStore;

export function putSnapshot(store: SnapshotStore, record: SnapshotRecordInput): Promise<SnapshotRecord>;

export function getSnapshot(store: SnapshotStore, diskId: string): Promise<SnapshotRecord | null>;

export function deleteSnapshot(store: SnapshotStore, diskId: string): Promise<boolean>;

export function listSnapshots(store: SnapshotStore): Promise<SnapshotRecord[]>;
