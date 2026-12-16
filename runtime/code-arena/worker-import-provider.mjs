// SPDX-License-Identifier: MIT
import {
  createWorkerImportProvider as create,
  workerImportFunctions as publicFunctions,
} from "./worker-imports.js";
import { createWorkerImportProviderOptions } from "./worker-import-provider-options.js";

export const workerImportFunctions = publicFunctions;

export function createWorkerImportProvider(_options, emit) {
  return create(createWorkerImportProviderOptions(), emit);
}
