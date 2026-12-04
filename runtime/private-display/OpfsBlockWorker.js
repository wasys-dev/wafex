// SPDX-License-Identifier: MIT
// Sparse-extent & clean-flush hygiene adapted from pithings/unkernel (js/core/opfs-disk.ts, MIT);
// see THIRD_PARTY_NOTICES.md.

let fileHandle = null;
let syncHandle = null;
let dirtySinceFlush = false;
let scratchBuffer = null;
let cachedScratchLen = 0;
let cachedScratchView = null;
const EMPTY_U8 = new Uint8Array(0);
const readOpts = { at: 0 };
const writeOpts = { at: 0 };
const transferList = [null];
const pendingQueue = [];
let pendingHead = 0;
let rpcActive = false;

function getScratchView(byteLength) {
  const len = byteLength >>> 0;
  if (len === 0) {
    return EMPTY_U8;
  }
  if (!scratchBuffer || scratchBuffer.byteLength < len) {
    let nextCap = scratchBuffer ? scratchBuffer.byteLength : 65536;
    while (nextCap < len) nextCap *= 2;
    scratchBuffer = new Uint8Array(nextCap);
    cachedScratchLen = 0;
    cachedScratchView = null;
  }
  if (len === scratchBuffer.byteLength) {
    return scratchBuffer;
  }
  if (cachedScratchLen === len && cachedScratchView) {
    return cachedScratchView;
  }
  cachedScratchLen = len;
  cachedScratchView = scratchBuffer.subarray(0, len);
  return cachedScratchView;
}

const FILE_ERROR_NAMES = {
  [-1]: "FILE_ERROR_FAILED",
  [-2]: "FILE_ERROR_IN_USE",
  [-3]: "FILE_ERROR_EXISTS",
  [-4]: "FILE_ERROR_NOT_FOUND",
  [-5]: "FILE_ERROR_ACCESS_DENIED",
  [-6]: "FILE_ERROR_TOO_MANY_OPENED",
  [-7]: "FILE_ERROR_NO_MEMORY",
  [-8]: "FILE_ERROR_NO_SPACE",
  [-9]: "FILE_ERROR_NOT_A_DIRECTORY",
  [-10]: "FILE_ERROR_INVALID_OPERATION",
  [-11]: "FILE_ERROR_SECURITY",
  [-12]: "FILE_ERROR_ABORT",
  [-13]: "FILE_ERROR_NOT_A_FILE",
  [-14]: "FILE_ERROR_NOT_EMPTY",
  [-15]: "FILE_ERROR_INVALID_URL",
  [-16]: "FILE_ERROR_IO",
};

function isTransientLockError(err) {
  const name = err?.name || "";
  const msg = err?.message || String(err || "");
  return (
    name === "NoModificationAllowedError" ||
    msg.includes("NoModificationAllowedError") ||
    msg.includes("Access Handles cannot be created")
  );
}

async function createSyncAccessHandleWithRetry(handle, maxAttempts = 6) {
  let delayMs = 10;
  for (let attempt = 1; ; attempt++) {
    try {
      return await handle.createSyncAccessHandle();
    } catch (err) {
      if (attempt >= maxAttempts || !isTransientLockError(err)) {
        throw err;
      }
      await new Promise((resolve) => setTimeout(resolve, delayMs));
      delayMs = Math.min(delayMs * 2, 160);
    }
  }
}

function clearWorkerState() {
  syncHandle = null;
  fileHandle = null;
  dirtySinceFlush = false;
  scratchBuffer = null;
  cachedScratchLen = 0;
  cachedScratchView = null;
}

export async function handleOpfsWorkerMessage(msg) {
  if (!msg || typeof msg !== "object") return;
  const { id, op } = msg;

  try {
    if (op === "open") {
      const { name = "fex-disk.img", totalBytes, reset = false, deferFinalize = false, sparse = false } = msg;
      if (!Number.isSafeInteger(totalBytes) || totalBytes <= 0) {
        throw new RangeError("OpfsBlockWorker open requires a positive totalBytes");
      }
      if (syncHandle) {
        try {
          if (dirtySinceFlush) {
            syncHandle.flush?.();
            dirtySinceFlush = false;
          }
        } catch {
          // ignore flush error before reopen
        } finally {
          try {
            syncHandle.close?.();
          } catch {
            // ignore close error before reopen
          }
          syncHandle = null;
          fileHandle = null;
          dirtySinceFlush = false;
        }
      }
      const root = await navigator.storage.getDirectory();
      fileHandle = await root.getFileHandle(name, { create: true });
      syncHandle = await createSyncAccessHandleWithRetry(fileHandle);
      dirtySinceFlush = false;
      try {
        const existingSize = syncHandle.getSize();
        const needsSeed = Boolean(reset) || (!sparse && existingSize !== totalBytes) || existingSize > totalBytes;
        if (needsSeed) {
          if (deferFinalize) {
            if (existingSize > 0) {
              syncHandle.truncate(0);
              syncHandle.flush();
            }
          } else {
            if (reset && existingSize > 0) {
              syncHandle.truncate(0);
            }
            if (!sparse) {
              syncHandle.truncate(totalBytes);
            } else if (existingSize > totalBytes) {
              syncHandle.truncate(totalBytes);
            }
            syncHandle.flush();
          }
        }
        self.postMessage({ id, ok: true, existingSize, needsSeed });
      } catch (openErr) {
        try {
          syncHandle.close();
        } catch {
          // ignore
        }
        syncHandle = null;
        fileHandle = null;
        throw openErr;
      }
      return;
    }

    if (op === "close") {
      if (syncHandle) {
        try {
          if (dirtySinceFlush) {
            syncHandle.flush();
            dirtySinceFlush = false;
          }
        } finally {
          try {
            syncHandle.close();
          } finally {
            clearWorkerState();
          }
        }
      } else {
        clearWorkerState();
      }
      self.postMessage({ id, ok: true });
      return;
    }

    if (!syncHandle) {
      throw new Error("OpfsBlockWorker handle is not open");
    }

    if (op === "read") {
      const { offset, length } = msg;
      if (!Number.isSafeInteger(offset) || offset < 0 || !Number.isSafeInteger(length) || length < 0) {
        throw new RangeError("OpfsBlockWorker read requires non-negative safe integer offset and length");
      }
      if (length === 0) {
        const empty = new ArrayBuffer(0);
        transferList[0] = empty;
        try {
          self.postMessage({ id, ok: true, buffer: empty, bytesRead: 0 }, transferList);
        } finally {
          transferList[0] = null;
        }
        return;
      }
      const fileSize = syncHandle.getSize();
      if (offset >= fileSize) {
        const zeroOut = new ArrayBuffer(length);
        transferList[0] = zeroOut;
        try {
          self.postMessage({ id, ok: true, buffer: zeroOut, bytesRead: 0 }, transferList);
        } finally {
          transferList[0] = null;
        }
        return;
      }
      const scratchView = getScratchView(length);
      readOpts.at = offset;
      const bytesRead = syncHandle.read(scratchView, readOpts);
      if (bytesRead < length) {
        scratchView.fill(0, Math.max(0, bytesRead), length);
      }
      const out = scratchView.slice(0, length);
      transferList[0] = out.buffer;
      try {
        self.postMessage({ id, ok: true, buffer: out.buffer, bytesRead }, transferList);
      } finally {
        transferList[0] = null;
      }
      return;
    }

    if (op === "write") {
      const { offset, buffer } = msg;
      if (!Number.isSafeInteger(offset) || offset < 0 || !buffer) {
        throw new RangeError("OpfsBlockWorker write requires non-negative safe integer offset and buffer");
      }
      const view = buffer instanceof Uint8Array ? buffer : new Uint8Array(buffer);
      writeOpts.at = offset;
      const bytesWritten = syncHandle.write(view, writeOpts);
      if (bytesWritten !== view.byteLength) {
        if (bytesWritten > view.byteLength || bytesWritten < 0) {
          const signed = bytesWritten | 0;
          const errName = FILE_ERROR_NAMES[signed] ?? "FILE_ERROR_UNKNOWN";
          throw new Error(
            `OpfsBlockWorker write failed at ${offset}: ${errName} (${signed}, raw=${bytesWritten}, expected=${view.byteLength})`,
          );
        }
        throw new Error(
          `OpfsBlockWorker short write at ${offset}: wrote ${bytesWritten} of ${view.byteLength} bytes`,
        );
      }
      if (bytesWritten > 0) {
        dirtySinceFlush = true;
      }
      self.postMessage({ id, ok: true, bytesWritten });
      return;
    }

    if (op === "flush") {
      let didTruncate = false;
      if (Number.isSafeInteger(msg.finalizeTotalBytes) && msg.finalizeTotalBytes > 0 &&
          syncHandle.getSize() !== msg.finalizeTotalBytes) {
        syncHandle.truncate(msg.finalizeTotalBytes);
        didTruncate = true;
      }
      const didFlush = dirtySinceFlush || didTruncate;
      if (didFlush) {
        syncHandle.flush();
        dirtySinceFlush = false;
      }
      self.postMessage({ id, ok: true, skipped: !didFlush });
      return;
    }

    if (op === "finalizeSeed") {
      const { totalBytes } = msg;
      if (!Number.isSafeInteger(totalBytes) || totalBytes <= 0) {
        throw new RangeError("OpfsBlockWorker finalizeSeed requires a positive totalBytes");
      }
      let didTruncate = false;
      if (syncHandle.getSize() !== totalBytes) {
        syncHandle.truncate(totalBytes);
        didTruncate = true;
      }
      if (dirtySinceFlush || didTruncate) {
        syncHandle.flush();
        dirtySinceFlush = false;
      }
      self.postMessage({ id, ok: true, size: syncHandle.getSize() });
      return;
    }

    if (op === "abortSeed") {
      try {
        if (syncHandle.getSize() > 0) {
          syncHandle.truncate(0);
        }
        syncHandle.flush();
      } finally {
        try {
          syncHandle.close();
        } finally {
          clearWorkerState();
        }
      }
      self.postMessage({ id, ok: true });
      return;
    }

    throw new Error(`Unsupported OpfsBlockWorker op: ${op}`);
  } catch (err) {
    try {
      self.postMessage({
        id,
        ok: false,
        error: err instanceof Error ? err.message : String(err),
      });
    } catch {
      // ignore postMessage failure during error reporting
    }
  }
}

function drainPendingQueue() {
  while (pendingHead < pendingQueue.length) {
    const nextMsg = pendingQueue[pendingHead];
    pendingQueue[pendingHead] = null;
    pendingHead += 1;
    if (pendingHead >= 32 && pendingHead * 2 >= pendingQueue.length) {
      pendingQueue.splice(0, pendingHead);
      pendingHead = 0;
    }
    const done = handleOpfsWorkerMessage(nextMsg);
    if (done && typeof done.then === "function") {
      done.then(drainPendingQueue, drainPendingQueue);
      return;
    }
  }
  rpcActive = false;
}

const workerScope = typeof self !== "undefined" ? self : globalThis;
workerScope.onmessage = (event) => {
  const msg = event?.data;
  if (!msg || typeof msg !== "object") return;
  if (rpcActive) {
    pendingQueue.push(msg);
    return;
  }
  rpcActive = true;
  const done = handleOpfsWorkerMessage(msg);
  if (done && typeof done.then === "function") {
    done.then(drainPendingQueue, drainPendingQueue);
  } else {
    drainPendingQueue();
  }
};
