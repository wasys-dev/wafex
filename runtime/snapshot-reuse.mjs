// SPDX-License-Identifier: MIT
// Optional policy factories. The embedding creates fresh state for every VM.
export {createBlockReuse as createReuse} from './block-reuse.mjs';
export {createCirMemo} from './cir-memo.mjs';
export {createLinkedMemo} from './linked-memo.mjs';
