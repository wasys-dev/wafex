// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestFileReadSync.h"
#include "FEXWasm/GuestIOBounce.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <sys/stat.h>
#include <sys/uio.h>

int main() {
  // 1. GuestReadFileClassification defaults to unknown mode and DirectIO.
  FEX::HLE::GuestReadFileClassification Classification {};
  assert(!Classification.HasMode);
  assert(Classification.Mode == 0);
  assert(!Classification.HasDirectIO);
  assert(!Classification.IsDirectIO);

  // 2. DirectIO probing is only required for regular files and block devices.
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFREG | 0644));
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFBLK | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFIFO | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFSOCK | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFCHR | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFDIR | 0755));

  // 3. IPC mode classification covers sockets and FIFOs only.
  assert(FEX::HLE::IsGuestIpcMode(S_IFSOCK | 0600));
  assert(FEX::HLE::IsGuestIpcMode(S_IFIFO | 0600));
  assert(!FEX::HLE::IsGuestIpcMode(S_IFREG | 0644));
  assert(!FEX::HLE::IsGuestIpcMode(S_IFCHR | 0600));
  assert(!FEX::HLE::IsGuestIpcMode(S_IFBLK | 0600));

  // 4. Bounce buffer selection uses dummy for 0 bytes, stack for small transfers,
  //    and heap allocation above kGuestIOStackBounceSize.
  std::byte Dummy {};
  std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  FEX::HLE::GuestIOBounceBuffer HeapAlloc {nullptr};

  assert(FEX::HLE::SelectGuestIOBounceBuffer(0, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc) == &Dummy);
  assert(HeapAlloc == nullptr);

  static_assert(FEX::HLE::kGuestIOStackBounceSize >= 32768, "stack bounce buffer should cover <=32KiB I/O");
  assert(FEX::HLE::SelectGuestIOBounceBuffer(16384, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc) ==
         StackBuffer);
  assert(HeapAlloc == nullptr);

  assert(FEX::HLE::SelectGuestIOBounceBuffer(FEX::HLE::kGuestIOStackBounceSize, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc) ==
         StackBuffer);
  assert(HeapAlloc == nullptr);

  std::byte* LargeBuf =
    FEX::HLE::SelectGuestIOBounceBuffer(FEX::HLE::kGuestIOStackBounceSize + 1, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc);
  assert(LargeBuf != nullptr);
  assert(LargeBuf != StackBuffer);
  assert(HeapAlloc.get() == LargeBuf);

  // 5. Vector buffer selection uses stack for <= kGuestIOVectorStackCount.
  struct iovec StackVec[FEX::HLE::kGuestIOVectorStackCount] {};
  FEX::HLE::GuestIOHeapAlloc<struct iovec> VecHeapAlloc {nullptr};
  assert(FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount, StackVec, FEX::HLE::kGuestIOVectorStackCount, VecHeapAlloc) ==
         StackVec);
  assert(VecHeapAlloc == nullptr);

  struct iovec* LargeVec =
    FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount + 1, StackVec, FEX::HLE::kGuestIOVectorStackCount, VecHeapAlloc);
  assert(LargeVec != nullptr);
  assert(LargeVec != StackVec);
  assert(VecHeapAlloc.get() == LargeVec);

  // 6. Coalesced writev selection collapses contiguous non-direct multi-iovec writes to 1 iovec.
  std::byte CoalescedBuf[64] {};
  struct iovec Coalesced { CoalescedBuf, 64 };
  struct iovec DirectVec[3] {};
  struct iovec HostVec[3] {};
  struct iovec* SelectedVec = nullptr;
  int SelectedCount = 0;

  FEX::HLE::SelectCoalescedWriteVectors(false, 64, DirectVec, HostVec, 3, &Coalesced, SelectedVec, SelectedCount);
  assert(SelectedVec == &Coalesced && SelectedCount == 1);

  FEX::HLE::SelectCoalescedWriteVectors(true, 64, DirectVec, HostVec, 3, &Coalesced, SelectedVec, SelectedCount);
  assert(SelectedVec == DirectVec && SelectedCount == 3);

  FEX::HLE::SelectCoalescedWriteVectors(false, 0, DirectVec, HostVec, 3, &Coalesced, SelectedVec, SelectedCount);
  assert(SelectedVec == HostVec && SelectedCount == 3);

  // 7. Non-regular/non-block modes (pipes, sockets, chardevs) skip O_DIRECT fcntl probing.
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFIFO | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFSOCK | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFCHR | 0600));
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFREG | 0600));
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFBLK | 0600));

  return 0;
}
