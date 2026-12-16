// SPDX-License-Identifier: MIT
import {
  createWorkerImportProvider as create,
  workerImportFunctions as publicFunctions,
} from "./WorkerImports.js";
import { createWorkerImportProviderOptions } from "./WorkerImportProviderOptions.js";

const legacyNamespace = "fex_jit_v1";

export const workerImportFunctions = [
  ...publicFunctions,
  ...publicFunctions.map((signature) => ({ ...signature, module: legacyNamespace })),
];

export function createWorkerImportProvider(_options, emit) {
  return create(createWorkerImportProviderOptions(), emit);
}
