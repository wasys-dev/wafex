// SPDX-License-Identifier: MIT

export type OpfsBlockDeviceBackend = "sync-access-handle" | "writable-stream";

export interface OpfsBlockDeviceStats {
  name: string;
  capacity: number;
  sectorSize: number;
  pageSize: number;
  maxCachedBytes: number;
  backend: OpfsBlockDeviceBackend;
  seededFromInitial: boolean;
  closed: boolean;
  cachedPages: number;
  dirtyPageCount: number;
  dirtySectorCount: number;
  evictions: number;
  cacheHits: number;
  cacheMisses: number;
  reads: number;
  writes: number;
  flushes: number;
  bytesRead: number;
  bytesWritten: number;
}

export interface OpfsBlockDevice {
  readonly capacity: number;
  read(offset: number, target: Uint8Array): number | Promise<number>;
  write(offset: number, source: Uint8Array): number | Promise<number>;
  writeZeroes(offset: number, length: number): number | Promise<number>;
  flush(): Promise<void>;
  close(): Promise<void>;
  getStats(): OpfsBlockDeviceStats;
}

export interface OpfsFileHandleLike {
  getFile(): Promise<{
    size: number;
    arrayBuffer(): Promise<ArrayBuffer>;
    slice?: (start?: number, end?: number) => { arrayBuffer(): Promise<ArrayBuffer> };
  }>;
  createWritable(options?: { keepExistingData?: boolean }): Promise<{
    truncate?: (size: number) => Promise<void>;
    write(data: Uint8Array | { type: "write"; position: number; data: Uint8Array }): Promise<void>;
    close(): Promise<void>;
  }>;
  createSyncAccessHandle?: () => Promise<{
    getSize(): number;
    truncate(newSize: number): void;
    read(buffer: Uint8Array, options?: { at?: number }): number;
    write(buffer: Uint8Array, options?: { at?: number }): number;
    flush(): void;
    close(): void;
  }>;
}

export interface OpfsStorageRootLike {
  getFileHandle(name: string, options?: { create?: boolean }): Promise<OpfsFileHandleLike>;
}

export function createOpfsBlockDevice(options?: {
  name?: string;
  capacity?: number;
  initialImage?: Uint8Array | ArrayBuffer | null;
  seedChunkReader?: ((offset: number, length: number) => Promise<Uint8Array> | Uint8Array) | null;
  storageRoot?: OpfsStorageRootLike | null;
  sectorSize?: number;
  pageSize?: number;
  maxCachedBytes?: number;
  reset?: boolean;
}): Promise<OpfsBlockDevice>;
