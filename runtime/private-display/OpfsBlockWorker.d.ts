// SPDX-License-Identifier: MIT

export type OpfsWorkerRequest =
  | {
      id: number;
      op: "open";
      name: string;
      totalBytes: number;
      reset?: boolean;
      deferFinalize?: boolean;
      sparse?: boolean;
      uid?: string;
      writeGeneration?: number;
    }
  | {
      id: number;
      op: "read";
      offset: number;
      length: number;
    }
  | {
      id: number;
      op: "write";
      offset: number;
      buffer: ArrayBuffer | Uint8Array;
    }
  | {
      id: number;
      op: "flush";
      finalizeTotalBytes?: number;
    }
  | {
      id: number;
      op: "get_snapshot_state";
    }
  | {
      id: number;
      op: "seal_snapshot";
    }
  | {
      id: number;
      op: "finalizeSeed";
      totalBytes: number;
    }
  | {
      id: number;
      op: "abortSeed";
    }
  | {
      id: number;
      op: "close";
    };

export interface OpfsWorkerReadReply {
  id: number;
  ok: true;
  buffer: ArrayBuffer;
  bytesRead: number;
  skippedZeroRead?: boolean;
}

export interface OpfsWorkerWriteReply {
  id: number;
  ok: true;
  bytesWritten: number;
  writeGeneration: number;
  skippedZeroWrite?: boolean;
}

export interface OpfsWorkerSnapshotStateReply {
  id: number;
  ok: true;
  uid: string;
  writeGeneration: number;
  totalBytes: number;
  dirtySinceFlush: boolean;
  sealed: boolean;
  skippedZeroWrites: number;
}

export function handleOpfsWorkerMessage(msg: OpfsWorkerRequest): Promise<void>;
