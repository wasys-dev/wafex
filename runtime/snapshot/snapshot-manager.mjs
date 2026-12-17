// SPDX-License-Identifier: MIT
// Adapted in part from MIT pithings/unkernel (js/core/snapshot.ts,
// Copyright (C) 2026 Pooya Parsa <pooya@pi0.io>); see THIRD_PARTY_NOTICES.md.

import {
  decodeMemorySnapshotCompressed,
  encodeMemorySnapshot,
  encodeMemorySnapshotCompressed,
} from "./snapshot-codec.mjs";
import { deleteSnapshot, getSnapshot, isSnapshotCompatible, putSnapshot } from "./snapshot-store.mjs";

function resolveDiskTotalBytes(blockDeviceState) {
  if (!blockDeviceState || typeof blockDeviceState !== "object") {
    throw new TypeError("SnapshotManager requires blockDeviceState");
  }
  const totalBytes = blockDeviceState.capacity ?? blockDeviceState.totalBytes;
  if (!Number.isSafeInteger(totalBytes) || totalBytes < 0) {
    throw new RangeError("SnapshotManager blockDeviceState requires valid capacity or totalBytes");
  }
  return totalBytes;
}

/**
 * Encode `memoryView` sparsely and persist it in `store` bound to
 * `blockDeviceState` (`uid`, `writeGeneration`, `capacity`/`totalBytes`).
 */
export async function saveMemorySnapshot({
  store,
  diskId,
  blockDeviceState,
  memoryView,
  extraMeta = {},
  compress = false,
}) {
  if (!store) throw new TypeError("saveMemorySnapshot requires a SnapshotStore");
  if (typeof diskId !== "string" || diskId.length === 0) {
    throw new TypeError("saveMemorySnapshot requires a non-empty diskId");
  }
  if (!(memoryView instanceof Uint8Array)) {
    throw new TypeError("saveMemorySnapshot requires a Uint8Array memoryView");
  }
  const totalBytes = resolveDiskTotalBytes(blockDeviceState);
  if (typeof blockDeviceState.uid !== "string" || blockDeviceState.uid.length === 0) {
    throw new RangeError("saveMemorySnapshot requires a non-empty blockDeviceState.uid");
  }
  if (!Number.isSafeInteger(blockDeviceState.writeGeneration) || blockDeviceState.writeGeneration < 0) {
    throw new RangeError("saveMemorySnapshot requires a non-negative safe integer blockDeviceState.writeGeneration");
  }
  const shouldCompress = Boolean(compress || extraMeta?.compress);
  const encodeMeta = {
    ...extraMeta,
    diskUid: blockDeviceState.uid,
    diskWriteGeneration: blockDeviceState.writeGeneration,
  };
  if (shouldCompress) {
    encodeMeta.compress = true;
  }
  const snapshotBytes = shouldCompress
    ? await encodeMemorySnapshotCompressed(memoryView, encodeMeta)
    : encodeMemorySnapshot(memoryView, encodeMeta);
  const record = await putSnapshot(store, {
    diskId,
    uid: blockDeviceState.uid,
    writeGeneration: blockDeviceState.writeGeneration,
    totalBytes,
    snapshotBytes,
    takeOwnership: true,
  });
  return {
    saved: true,
    diskId: record.diskId,
    uid: record.uid,
    writeGeneration: record.writeGeneration,
    totalBytes: record.totalBytes,
    snapshotBytes: record.snapshotBytes.byteLength,
    updatedAtMs: record.updatedAtMs,
  };
}

/**
 * Load and validate a snapshot from `store` against `blockDeviceState`,
 * restoring directly into `memoryView` when compatible.
 */
export async function restoreMemorySnapshot({
  store,
  diskId,
  blockDeviceState,
  memoryView,
  expectedFingerprint = null,
}) {
  if (!store) throw new TypeError("restoreMemorySnapshot requires a SnapshotStore");
  if (typeof diskId !== "string" || diskId.length === 0) {
    throw new TypeError("restoreMemorySnapshot requires a non-empty diskId");
  }
  if (!(memoryView instanceof Uint8Array)) {
    throw new TypeError("restoreMemorySnapshot requires a Uint8Array memoryView");
  }
  const totalBytes = resolveDiskTotalBytes(blockDeviceState);
  if (typeof blockDeviceState.uid !== "string" || blockDeviceState.uid.length === 0) {
    throw new RangeError("saveMemorySnapshot requires a non-empty blockDeviceState.uid");
  }
  if (!Number.isSafeInteger(blockDeviceState.writeGeneration) || blockDeviceState.writeGeneration < 0) {
    throw new RangeError("saveMemorySnapshot requires a non-negative safe integer blockDeviceState.writeGeneration");
  }
  const record = await getSnapshot(store, diskId);
  if (!record) {
    return { restored: false, reason: "not-found" };
  }
  if (record.uid !== blockDeviceState.uid) {
    return { restored: false, reason: "uid-mismatch" };
  }
  if (record.writeGeneration !== blockDeviceState.writeGeneration) {
    return { restored: false, reason: "write-generation-mismatch" };
  }
  if (record.totalBytes !== totalBytes) {
    return { restored: false, reason: "total-bytes-mismatch" };
  }
  if (
    !isSnapshotCompatible(record, {
      uid: blockDeviceState.uid,
      writeGeneration: blockDeviceState.writeGeneration,
      totalBytes,
    })
  ) {
    return { restored: false, reason: "incompatible" };
  }

  if (!(record.snapshotBytes instanceof Uint8Array) || record.snapshotBytes.byteLength === 0) {
    return { restored: false, reason: "decode-error", error: "missing or empty snapshotBytes" };
  }

  try {
    const decoded = await decodeMemorySnapshotCompressed(record.snapshotBytes, {
      expectedFingerprint,
      expectedDiskUid: blockDeviceState.uid,
      expectedDiskWriteGeneration: blockDeviceState.writeGeneration,
      target: memoryView,
    });
    return {
      restored: true,
      stats: {
        diskId: record.diskId,
        uid: record.uid,
        writeGeneration: record.writeGeneration,
        totalBytes: record.totalBytes,
        memoryBytes: decoded.meta.memoryBytes,
        nonZeroPages: decoded.meta.nonZeroPages,
        snapshotBytes: record.snapshotBytes.byteLength,
      },
    };
  } catch (err) {
    const msg = err?.message ?? String(err);
    const reason = /fingerprint mismatch/i.test(msg) ? "fingerprint-mismatch" : "decode-error";
    return { restored: false, reason, error: msg };
  }
}

/**
 * Return metadata summary for a stored snapshot without exposing raw payload bytes.
 */
export async function getSnapshotSummary({ store, diskId }) {
  if (!store) throw new TypeError("getSnapshotSummary requires a SnapshotStore");
  if (typeof diskId !== "string" || diskId.length === 0) {
    throw new TypeError("getSnapshotSummary requires a non-empty diskId");
  }
  const record = await getSnapshot(store, diskId);
  if (!record) return null;
  return {
    diskId: record.diskId,
    uid: record.uid,
    writeGeneration: record.writeGeneration,
    totalBytes: record.totalBytes,
    snapshotByteLength: record.snapshotBytes?.byteLength ?? 0,
    updatedAtMs: record.updatedAtMs,
  };
}

/**
 * Delete any stored snapshot for `diskId`.
 */
export async function invalidateMemorySnapshot({ store, diskId }) {
  if (!store) throw new TypeError("invalidateMemorySnapshot requires a SnapshotStore");
  if (typeof diskId !== "string" || diskId.length === 0) {
    throw new TypeError("invalidateMemorySnapshot requires a non-empty diskId");
  }
  return deleteSnapshot(store, diskId);
}
