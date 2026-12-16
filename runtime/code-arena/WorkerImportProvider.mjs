// SPDX-License-Identifier: MIT
import {
  createWorkerImportProvider as create,
  workerImportFunctions as publicFunctions,
} from "./WorkerImports.js";
import { createWorkerImportProviderOptions } from "./WorkerImportProviderOptions.js";

export const workerImportFunctions = publicFunctions;

export function createWorkerImportProvider(_options, emit) {
  return create(createWorkerImportProviderOptions(), emit);
}
