// SPDX-License-Identifier: MIT
// Check the non-authority part of linked PC reuse. Keep sourceBytes privately
// owned from the original compile request, and obtain candidateBytes from a
// freshly authorized code snapshot. The caller must separately authorize the
// new page and invalidate on code or execution-mode changes before dispatch.
// A successful check does not grant access to any guest page.
export function canReuseLinkedGuestPC(proof, sourceBytes, candidatePC, candidateBytes,
                                      {memoryPages, mem32Table32, tailChaining = false, multiblock = false,
                                       hoistFastMem = false, elideStraightlineBudgetCheck = false,
                                       inlineTlb = false, branchPage = false} = {}) {
  const limit = 1n << 47n;
  const ownedBytes = b => b instanceof Uint8Array &&
    (typeof SharedArrayBuffer === 'undefined' || !(b.buffer instanceof SharedArrayBuffer));
  if (!proof || typeof proof.entryPC !== 'bigint' || typeof proof.exitOffset !== 'bigint' ||
      typeof candidatePC !== 'bigint' || !ownedBytes(sourceBytes) || !ownedBytes(candidateBytes) ||
      !Number.isSafeInteger(memoryPages) || memoryPages !== proof.memoryPages ||
      typeof mem32Table32 !== 'boolean' || mem32Table32 !== proof.mem32Table32 ||
      !proof.options || Object.entries({tailChaining, multiblock, hoistFastMem, elideStraightlineBudgetCheck,
        inlineTlb, branchPage}).some(([key, value]) => typeof value !== 'boolean' || proof.options[key] !== value) ||
      (proof.entryPC & 4095n) !== (candidatePC & 4095n) ||
      !sourceBytes.length || sourceBytes.length !== candidateBytes.length ||
      proof.exitOffset === 0n || proof.exitOffset < -4095n || proof.exitOffset > 4095n) return false;
  const minExit = proof.multiExit === true ? proof.exitMinOffset : proof.exitOffset;
  const maxExit = proof.multiExit === true ? proof.exitMaxOffset : proof.exitOffset;
  if ((proof.multiExit !== undefined && proof.multiExit !== true) ||
      typeof minExit !== 'bigint' || typeof maxExit !== 'bigint' ||
      minExit < -4095n || minExit > proof.exitOffset || maxExit < proof.exitOffset || maxExit > 4095n ||
      (proof.multiExit === true && minExit === maxExit)) return false;
  const inPage = pc => pc > 0n && pc < limit &&
    (pc & 4095n) + BigInt(sourceBytes.length) <= 4096n &&
    (pc & 4095n) + minExit >= 0n && (pc & 4095n) + maxExit < 4096n &&
    pc + BigInt(sourceBytes.length) <= limit;
  if (!inPage(proof.entryPC) || !inPage(candidatePC)) return false;
  for (let i = 0; i < sourceBytes.length; ++i) if (sourceBytes[i] !== candidateBytes[i]) return false;
  return true;
}
