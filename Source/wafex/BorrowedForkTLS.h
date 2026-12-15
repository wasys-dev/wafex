// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Zero-initialize this private caller-owned state. Treat pointers and sizes as
 * opaque bookkeeping, not as a pthread layout or application ABI. Do not copy
 * a prepared owner. The child and parent may share it only under vfork rules.
 */
typedef struct FEXWasmBorrowedForkTLS {
  void *NativeMapping;
  size_t NativeMappingSize;
  void *CompilerMapping;
  size_t CompilerMappingSize;
  void *ThreadPointer;
  void *CompilerTLS;
  int ChildTID;
  unsigned int Installed;
} FEXWasmBorrowedForkTLS;

/* Return zero or a positive errno, never a libc -1/errno convention.
 * Prepare rejects NULL with EINVAL and a nonempty owner with EBUSY.
 * Prepare runs in the parent. Block signals before shared clone, and keep them
 * blocked through Install. Release runs in the parent only after child exit or
 * successful exec has stopped using the borrowed storage; it preserves errno.
 * Failed cleanup keeps each remaining mapping for an explicit later retry.
 */
int FEXWasmPrepareBorrowedForkTLS(FEXWasmBorrowedForkTLS *State);
int FEXWasmInstallBorrowedForkTLS(FEXWasmBorrowedForkTLS *State);
int FEXWasmReleaseBorrowedForkTLS(FEXWasmBorrowedForkTLS *State);

#ifdef __cplusplus
}
#endif
