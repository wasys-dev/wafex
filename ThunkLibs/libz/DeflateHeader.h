// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>
#include <zlib.h>

namespace FEXWasm::LibZInternal {

// zlib retains gz_header* and shallow-copies it in deflateCopy().
class [[gnu::visibility("hidden")]] OwnedDeflateHeader final {
public:
  static OwnedDeflateHeader* Create() noexcept {
    void* Memory = std::malloc(sizeof(OwnedDeflateHeader));
    return Memory ? new (Memory) OwnedDeflateHeader : nullptr;
  }

  void Retain() noexcept {
    References.fetch_add(1, std::memory_order_relaxed);
  }

  void Release() noexcept {
    if (References.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      this->~OwnedDeflateHeader();
      std::free(this);
    }
  }

  gz_header Value {};

private:
  OwnedDeflateHeader() = default;
  ~OwnedDeflateHeader() {
    std::free(Value.extra);
    std::free(Value.name);
    std::free(Value.comment);
  }

  std::atomic<std::size_t> References {1};
};

struct [[gnu::visibility("hidden")]] DeflateHeaderDeleter {
  void operator()(OwnedDeflateHeader* Header) const noexcept {
    if (Header != nullptr) {
      Header->Release();
    }
  }
};

using DeflateHeaderReference = std::unique_ptr<OwnedDeflateHeader, DeflateHeaderDeleter>;

} // namespace FEXWasm::LibZInternal
