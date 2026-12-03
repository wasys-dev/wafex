// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

inline constexpr size_t kVulkanGuestDirtyPageSize = 4096;

template <typename UploadFn>
inline uint64_t FlushDirtyPageRuns4K(const uint8_t* guest_ptr,
                                     uint8_t* shadow_ptr,
                                     size_t size,
                                     UploadFn&& upload_fn,
                                     uint32_t* out_dirty_pages = nullptr,
                                     uint32_t* out_upload_calls = nullptr) {
  if (!guest_ptr || !shadow_ptr || size == 0) {
    if (out_dirty_pages) {
      *out_dirty_pages = 0;
    }
    if (out_upload_calls) {
      *out_upload_calls = 0;
    }
    return 0;
  }

  uint64_t uploaded_bytes = 0;
  uint32_t dirty_pages = 0;
  uint32_t upload_calls = 0;
  size_t run_start = 0;
  bool in_run = false;

  for (size_t off = 0; off < size; off += kVulkanGuestDirtyPageSize) {
    const size_t chunk = (size - off < kVulkanGuestDirtyPageSize)
                             ? (size - off)
                             : kVulkanGuestDirtyPageSize;
    if (std::memcmp(guest_ptr + off, shadow_ptr + off, chunk) != 0) {
      ++dirty_pages;
      if (!in_run) {
        run_start = off;
        in_run = true;
      }
    } else if (in_run) {
      const size_t run_sz = off - run_start;
      if (upload_fn(run_start, run_sz)) {
        std::memcpy(shadow_ptr + run_start, guest_ptr + run_start, run_sz);
        uploaded_bytes += static_cast<uint64_t>(run_sz);
      }
      ++upload_calls;
      in_run = false;
    }
  }

  if (in_run) {
    const size_t run_sz = size - run_start;
    if (upload_fn(run_start, run_sz)) {
      std::memcpy(shadow_ptr + run_start, guest_ptr + run_start, run_sz);
      uploaded_bytes += static_cast<uint64_t>(run_sz);
    }
    ++upload_calls;
  }

  if (out_dirty_pages) {
    *out_dirty_pages = dirty_pages;
  }
  if (out_upload_calls) {
    *out_upload_calls = upload_calls;
  }
  return uploaded_bytes;
}
