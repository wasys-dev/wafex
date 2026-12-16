// SPDX-License-Identifier: MIT
// Staged next to dist/index.js so the standard runner can also resolve
// ./immutable-image.js relative to the entry point for disk-backed runs.
import { bootMachine as bootKernel } from "./index.js";
import { handleCodeCacheHostMessage } from "./private-code-arena/CodeCacheHost.js";

export * from "./index.js";

const provider = {
  id: "code-arena",
  module: new URL("./private-code-arena/WorkerImportProvider.js", import.meta.url).href,
};

export async function bootMachine(options) {
  const providers = options.workerImportProviders ?? [];
  if (providers.some(({ id }) => id === provider.id)) return bootKernel(options);

  // A runner may boot multiple machines. Share compiled modules among sibling
  // Workers only, and release the cache even if shutdown rejects.
  let host = Object.create(null);
  const release = () => { host = null; };
  const machine = await bootKernel({
    ...options,
    workerImportProviders: [...providers, provider],
    onWorkerMessage(id, message) {
      if (id === provider.id) {
        if (host) handleCodeCacheHostMessage(message, { host });
        return;
      }
      options.onWorkerMessage?.(id, message);
    },
  });
  void machine.closed.then(release, release);
  return machine;
}
