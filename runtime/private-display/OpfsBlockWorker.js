// SPDX-License-Identifier: MIT

let fileHandle = null;
let syncHandle = null;
let rpcChain = Promise.resolve();

async function handleMessage(msg) {
  const { id, op } = msg;

  try {
    if (op === "open") {
      const { name = "fex-disk.img", totalBytes, reset = false } = msg;
      if (!Number.isSafeInteger(totalBytes) || totalBytes <= 0) {
        throw new RangeError("OpfsBlockWorker open requires a positive totalBytes");
      }
      const root = await navigator.storage.getDirectory();
      fileHandle = await root.getFileHandle(name, { create: true });
      syncHandle = await fileHandle.createSyncAccessHandle();
      const existingSize = syncHandle.getSize();
      const needsSeed = Boolean(reset) || existingSize !== totalBytes;
      if (needsSeed || existingSize < totalBytes) {
        if (reset && existingSize > 0) {
          syncHandle.truncate(0);
        }
        syncHandle.truncate(totalBytes);
        syncHandle.flush();
      }
      self.postMessage({ id, ok: true, existingSize, needsSeed });
      return;
    }

    if (!syncHandle) {
      throw new Error("OpfsBlockWorker handle is not open");
    }

    if (op === "read") {
      const { offset, length } = msg;
      const buf = new Uint8Array(length);
      const bytesRead = syncHandle.read(buf, { at: offset });
      self.postMessage({ id, ok: true, buffer: buf.buffer, bytesRead }, [buf.buffer]);
      return;
    }

    if (op === "write") {
      const { offset, buffer } = msg;
      const view = new Uint8Array(buffer);
      const bytesWritten = syncHandle.write(view, { at: offset });
      if (bytesWritten !== view.byteLength) {
        throw new Error(
          `OpfsBlockWorker short write at ${offset}: wrote ${bytesWritten} of ${view.byteLength} bytes`,
        );
      }
      self.postMessage({ id, ok: true, bytesWritten });
      return;
    }

    if (op === "flush") {
      syncHandle.flush();
      self.postMessage({ id, ok: true });
      return;
    }

    if (op === "close") {
      try {
        syncHandle.flush();
      } finally {
        syncHandle.close();
        syncHandle = null;
        fileHandle = null;
      }
      self.postMessage({ id, ok: true });
      return;
    }

    throw new Error(`Unsupported OpfsBlockWorker op: ${op}`);
  } catch (err) {
    self.postMessage({
      id,
      ok: false,
      error: err instanceof Error ? err.message : String(err),
    });
  }
}

self.onmessage = (event) => {
  const msg = event?.data;
  if (!msg || typeof msg !== "object") return;
  rpcChain = rpcChain.then(() => handleMessage(msg), () => handleMessage(msg));
};
