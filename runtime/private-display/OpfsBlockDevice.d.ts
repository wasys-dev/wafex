// SPDX-License-Identifier: MIT

export type OpfsBlockDeviceBackend = "sync-access-handle" | "writable-stream";

export interface OpfsBlockDeviceStats {
  name: string;
  capacity: number;
  sectorSize: number;
  backend: OpfsBlockDeviceBackend;
  seededFromInitial: boolean;
  closed: boolean;
  dirtySectorCount: number;
  reads: number;
  writes: number;
  flushes: number;
  bytesRead: number;
  bytesWritten: number;
}

export interface OpfsBlockDevice {
  readonly capacity: number;
  read(offset: number, target: Uint8Array): number;
  write(offset: number, source: Uint8Array): number;
  writeZeroes(offset: number, length: number): number;
  flush(): Promise<void>;
  close(): Promise<void>;
  getStats(): OpfsBlockDeviceStats;
}

export interface OpfsFileHandleLike {
  getFile(): Promise<{ size: number; arrayBuffer(): Promise<ArrayBuffer> }>;
  createWritable(options?: { keepExistingData?: boolean }): Promise<{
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
  storageRoot?: OpfsStorageRootLike | null;
  sectorSize?: number;
  reset?: boolean;
}): Promise<OpfsBlockDevice>;
