// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/ColdFrontendReuseCache.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

namespace FEXCore::IR {
class IRListView;
}

namespace Wafex::GuestIR {

struct ColdFrontendSnapshotMeta {
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint64_t PageAuthFlags {0};
  bool HasTrailingPartialInsn {false};
  uint64_t CodePageEpoch {0};
  uint64_t SessionId {0};
};

// Deep-copy, arena-independent snapshot of a FEXCore::IR::IRListView.
// Owns 16-byte-aligned copies of both Data and ListData buffers so it remains
// valid even after the originating FEX thread's IREmitter is overwritten.
struct CapturedIRListSnapshot {
  static constexpr size_t kMaxDataBytes = 256U * 1024U;
  static constexpr size_t kMaxListBytes = 256U * 1024U;
  static constexpr size_t kBufferAlignment = 16U;
  static constexpr uint32_t kPayloadMagic = 0x53495243U; // "CRIS"
  static constexpr uint32_t kPayloadVersion = 1U;

  struct AlignedDeleter {
    void operator()(uint8_t* Ptr) const noexcept {
      if (Ptr) {
        ::operator delete[](Ptr, std::align_val_t{kBufferAlignment});
      }
    }
  };

  using AlignedBuffer = std::unique_ptr<uint8_t[], AlignedDeleter>;

  AlignedBuffer Data {};
  size_t DataSize {0};
  AlignedBuffer ListData {};
  size_t ListSize {0};

  bool WasPostRA {false};
  uint32_t DecodedInstructions {0};
  uint32_t DecodedBytes {0};
  uint64_t ExactExceptionBoundaryPC {0};
  uint64_t PageAuthFlags {0};
  bool HasTrailingPartialInsn {false};
  uint64_t CodePageEpoch {0};
  uint64_t SessionId {0};

  [[nodiscard]] bool IsValid() const noexcept;

  // Restore an IRListView backed strictly by this snapshot's owned buffers.
  // Caller must ensure IsValid() is true and keep *this alive while using the view.
  [[nodiscard]] FEXCore::IR::IRListView RestoreIRListView() const;

  // Serialize/deserialize into ColdFrontendArtifact::Payload with strict header,
  // alignment, bounds, and WasPostRA consistency checks.
  [[nodiscard]] bool SerializePayload(std::vector<uint8_t>& OutPayload) const;
  [[nodiscard]] static bool DeserializePayload(const std::vector<uint8_t>& Payload,
                                               CapturedIRListSnapshot& OutSnapshot);

  // Deep-copy an existing IRListView into OutSnapshot (reads WasPostRA directly
  // from IRView.PostRA() and never relabels Pre-RA as Post-RA or vice versa).
  [[nodiscard]] static bool CaptureIRListView(const FEXCore::IR::IRListView& IRView,
                                              const ColdFrontendSnapshotMeta& Meta,
                                              CapturedIRListSnapshot& OutSnapshot);

  // Convenience helpers bridging directly to ColdFrontendArtifact.
  [[nodiscard]] static bool CaptureToArtifact(const FEXCore::IR::IRListView& IRView,
                                              const ColdFrontendSnapshotMeta& Meta,
                                              ColdFrontendArtifact& OutArtifact);
  [[nodiscard]] static bool RestoreFromArtifact(const ColdFrontendArtifact& Artifact,
                                                CapturedIRListSnapshot& OutSnapshot);
};

} // namespace Wafex::GuestIR
