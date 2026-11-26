// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/ioctl.h>

namespace FEXCore::CPU {
// Fixed Linux UAPI shared by x86 and the Wasm host.
struct FsVerityDigestHeaderWire {
  std::uint16_t DigestAlgorithm;
  std::uint16_t DigestSize;
};
inline constexpr std::uint32_t IOC_FS_MEASURE_VERITY = _IOWR('f', 134, FsVerityDigestHeaderWire);
inline constexpr std::uint16_t FsVerityHashAlgSha256 = 1;
inline constexpr std::uint16_t FsVerityHashAlgSha512 = 2;
inline constexpr std::uint16_t FsVerityMaxDigestSize = 64;

struct FsVerityDigestBufferWire {
  FsVerityDigestHeaderWire Header;
  std::uint8_t Digest[FsVerityMaxDigestSize];
};
static_assert(IOC_FS_MEASURE_VERITY == 0xc0046686);
static_assert(sizeof(FsVerityDigestHeaderWire) == 4);
static_assert(offsetof(FsVerityDigestHeaderWire, DigestSize) == 2);
static_assert(offsetof(FsVerityDigestBufferWire, Digest) == sizeof(FsVerityDigestHeaderWire));
static_assert(sizeof(FsVerityDigestBufferWire) == sizeof(FsVerityDigestHeaderWire) + FsVerityMaxDigestSize);

// FD must remain open throughout the probe. Once enabled, Linux does not
// allow verity to be disabled or the file contents to be modified.
[[nodiscard]] inline bool HasWasmFileVerity(int FD) noexcept {
  FsVerityDigestBufferWire Digest {};
  Digest.Header.DigestSize = FsVerityMaxDigestSize;
  const int SavedErrno = errno;
  const int Result = ::ioctl(FD, IOC_FS_MEASURE_VERITY, &Digest);
  errno = SavedErrno;
  return Result == 0 &&
         ((Digest.Header.DigestAlgorithm == FsVerityHashAlgSha256 && Digest.Header.DigestSize == 32) ||
          (Digest.Header.DigestAlgorithm == FsVerityHashAlgSha512 && Digest.Header.DigestSize == 64));
}
} // namespace FEXCore::CPU
