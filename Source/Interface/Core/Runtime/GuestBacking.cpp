// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestBacking.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <pthread.h>
#include <stdexcept>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace FEXCore::CPU {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;
  constexpr std::size_t kMaxPooledPages = 16;
  constexpr std::size_t kMaxEntriesPerBucket = 64;
  constexpr std::size_t kMaxTotalPoolBytes = 2 * 1024 * 1024;

  struct SmallAnonymousPagePool final {
    std::mutex Mutex;
    std::array<std::vector<void*>, kMaxPooledPages> Buckets {};
    std::size_t TotalBytes {};
    std::size_t CachedPageSize {};
  };

  SmallAnonymousPagePool& GetSmallAnonymousPagePool() noexcept {
    static SmallAnonymousPagePool Pool {};
    static std::once_flag ForkHookOnce {};
    std::call_once(ForkHookOnce, []() noexcept {
      (void)::pthread_atfork(
        []() noexcept { GetSmallAnonymousPagePool().Mutex.lock(); },
        []() noexcept { GetSmallAnonymousPagePool().Mutex.unlock(); },
        []() noexcept { GetSmallAnonymousPagePool().Mutex.unlock(); });
    });
    return Pool;
  }

  std::size_t GetHostPageSizeCached() noexcept {
    static const long CachedPageSize = []() noexcept -> long {
      const long Value = ::sysconf(_SC_PAGESIZE);
      return Value > 0 ? Value : 0;
    }();
    const long RawPageSize = CachedPageSize > 0 ? CachedPageSize : ::sysconf(_SC_PAGESIZE);
    return RawPageSize > 0 ? static_cast<std::size_t>(RawPageSize) : 0;
  }

  void* TryPopPooledAnonymousMapping(std::size_t MappingLength, std::size_t PageSize) noexcept {
    if (PageSize == 0 || MappingLength == 0 || (MappingLength % PageSize) != 0) {
      return nullptr;
    }
    const std::size_t PageCount = MappingLength / PageSize;
    if (PageCount == 0 || PageCount > kMaxPooledPages) {
      return nullptr;
    }
    auto& Pool = GetSmallAnonymousPagePool();
    std::lock_guard<std::mutex> Lock {Pool.Mutex};
    if (Pool.CachedPageSize == 0) {
      Pool.CachedPageSize = PageSize;
    } else if (Pool.CachedPageSize != PageSize) {
      return nullptr;
    }
    auto& Bucket = Pool.Buckets[PageCount - 1];
    if (Bucket.empty()) {
      return nullptr;
    }
    void* Mapping = Bucket.back();
    Bucket.pop_back();
    Pool.TotalBytes -= MappingLength;
    return Mapping;
  }

  bool TryPushPooledAnonymousMapping(void* Base, std::size_t MappingLength) noexcept {
    const std::size_t PageSize = GetHostPageSizeCached();
    if (Base == nullptr || PageSize == 0 || MappingLength == 0 || (MappingLength % PageSize) != 0) {
      return false;
    }
    const std::size_t PageCount = MappingLength / PageSize;
    if (PageCount == 0 || PageCount > kMaxPooledPages) {
      return false;
    }
    auto& Pool = GetSmallAnonymousPagePool();
    std::lock_guard<std::mutex> Lock {Pool.Mutex};
    if (Pool.CachedPageSize == 0) {
      Pool.CachedPageSize = PageSize;
    } else if (Pool.CachedPageSize != PageSize) {
      return false;
    }
    auto& Bucket = Pool.Buckets[PageCount - 1];
    if (Bucket.size() >= kMaxEntriesPerBucket || MappingLength > kMaxTotalPoolBytes ||
        Pool.TotalBytes > kMaxTotalPoolBytes - MappingLength) {
      return false;
    }
    try {
      Bucket.push_back(Base);
      Pool.TotalBytes += MappingLength;
      return true;
    } catch (const std::bad_alloc&) {
      return false;
    }
  }

  class ScopedFileDescriptor final {
  public:
    explicit ScopedFileDescriptor(int FD) noexcept
      : FD {FD} {}

    ~ScopedFileDescriptor() noexcept {
      const int SavedErrno = errno;
      if (FD >= 0) {
        (void)::close(FD);
      }
      errno = SavedErrno;
    }

    ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
    ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;

    [[nodiscard]] int Get() const noexcept {
      return FD;
    }

    [[nodiscard]] int Release() noexcept {
      return std::exchange(FD, -1);
    }

  private:
    int FD;
  };

  std::optional<WasmGuestFileBacking> FileMappingFailure(int Error) noexcept {
    errno = Error;
    return std::nullopt;
  }

  int TryOpenBufferedRegularFileDescriptor(int FD, int FileFlags, const struct stat& OriginalStatus) noexcept {
#ifdef O_DIRECT
    if ((FileFlags & O_DIRECT) == 0) {
      return -1;
    }

    const int SavedErrno = errno;
    char ProcFDPath[64] {};
    const int PathLength = std::snprintf(ProcFDPath, sizeof(ProcFDPath), "/proc/self/fd/%d", FD);
    if (PathLength <= 0 || static_cast<std::size_t>(PathLength) >= sizeof(ProcFDPath)) {
      errno = SavedErrno;
      return -1;
    }

    const int OpenFlags = (FileFlags & O_ACCMODE) | O_CLOEXEC;
    const int ReopenedFD = ::open(ProcFDPath, OpenFlags);
    if (ReopenedFD < 0) {
      errno = SavedErrno;
      return -1;
    }

    struct stat ReopenedStatus {};
    const int ReopenedFlags = ::fcntl(ReopenedFD, F_GETFL);
    const bool SameRegularFile = ::fstat(ReopenedFD, &ReopenedStatus) == 0 && S_ISREG(ReopenedStatus.st_mode) &&
                                 ReopenedStatus.st_dev == OriginalStatus.st_dev && ReopenedStatus.st_ino == OriginalStatus.st_ino;
    const bool BufferedWithSameAccess = ReopenedFlags >= 0 && (ReopenedFlags & O_DIRECT) == 0 &&
                                        (ReopenedFlags & O_ACCMODE) == (FileFlags & O_ACCMODE);
    if (SameRegularFile && BufferedWithSameAccess) {
      errno = SavedErrno;
      return ReopenedFD;
    }

    (void)::close(ReopenedFD);
    errno = SavedErrno;
#else
    (void)FD;
    (void)FileFlags;
    (void)OriginalStatus;
#endif
    return -1;
  }
} // namespace

WasmGuestFileSource::WasmGuestFileSource(int FD, std::uint64_t Device, std::uint64_t Inode, bool RegularFile, bool ZeroDevice,
                                         bool Writable) noexcept
  : FD {FD}
  , Device {Device}
  , Inode {Inode}
  , RegularFile {RegularFile}
  , ZeroDevice {ZeroDevice}
  , Writable {Writable} {}

WasmGuestFileSource::~WasmGuestFileSource() noexcept {
  const int SavedErrno = errno;
  if (FD >= 0) {
    (void)::close(FD);
  }
  errno = SavedErrno;
}

WasmGuestPrivateFileState::WasmGuestPrivateFileState(std::uint64_t ImageLength, std::uint64_t ObservedFileSize)
  : ImageLength {ImageLength}
  , FileSizeAtLastSync {ObservedFileSize}
  , CowPages(static_cast<std::size_t>((ImageLength / GuestPageSize) / 64 + ((ImageLength / GuestPageSize) % 64 != 0))) {}

std::shared_ptr<WasmGuestPrivateFileState> WasmGuestPrivateFileState::Create(std::uint64_t ImageLength, std::uint64_t ObservedFileSize) noexcept {
  if (ImageLength == 0 || (ImageLength & (GuestPageSize - 1)) != 0) {
    errno = EINVAL;
    return {};
  }

  const std::uint64_t PageCount = ImageLength / GuestPageSize;
  const std::uint64_t WordCount = PageCount / 64 + (PageCount % 64 != 0);
  if (WordCount > std::numeric_limits<std::size_t>::max()) {
    errno = ENOMEM;
    return {};
  }

  try {
    return std::shared_ptr<WasmGuestPrivateFileState> {new WasmGuestPrivateFileState {ImageLength, ObservedFileSize}};
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return {};
  } catch (const std::length_error&) {
    errno = ENOMEM;
    return {};
  }
}

void WasmGuestPrivateFileState::MarkCowRange(std::uint64_t ImageOffset, std::uint64_t Length) noexcept {
  if (Length == 0 || ImageOffset > ImageLength || Length > ImageLength - ImageOffset) {
    return;
  }

  const std::uint64_t FirstPage = ImageOffset / GuestPageSize;
  const std::uint64_t LastPage = (ImageOffset + Length - 1) / GuestPageSize;
  for (std::uint64_t Page = FirstPage; Page <= LastPage; ++Page) {
    CowPages[static_cast<std::size_t>(Page / 64)] |= std::uint64_t {1} << (Page % 64);
  }
}

bool WasmGuestPrivateFileState::IsCowPage(std::uint64_t ImagePageOffset) const noexcept {
  if (ImagePageOffset >= ImageLength) {
    return false;
  }
  const std::uint64_t Page = ImagePageOffset / GuestPageSize;
  return (CowPages[static_cast<std::size_t>(Page / 64)] & (std::uint64_t {1} << (Page % 64))) != 0;
}

void WasmGuestPrivateFileState::ClearCowRange(std::uint64_t ImageOffset, std::uint64_t Length) noexcept {
  if (Length == 0 || ImageOffset > ImageLength || Length > ImageLength - ImageOffset) {
    return;
  }

  const std::uint64_t FirstPage = ImageOffset / GuestPageSize;
  const std::uint64_t LastPage = (ImageOffset + Length - 1) / GuestPageSize;
  for (std::uint64_t Page = FirstPage; Page <= LastPage; ++Page) {
    CowPages[static_cast<std::size_t>(Page / 64)] &= ~(std::uint64_t {1} << (Page % 64));
  }
}

WasmGuestBacking::WasmGuestBacking(void* Base, std::size_t Length, std::shared_ptr<const WasmGuestFileSource> FileSource, bool Pooled) noexcept
  : Base {Base}
  , MappingLength {Length}
  , FileSource {std::move(FileSource)}
  , Pooled {Pooled} {}

WasmGuestBacking::~WasmGuestBacking() noexcept {
  const int SavedErrno = errno;
  if (MappingLength != 0) {
    if (!(Pooled && FileSource == nullptr && TryPushPooledAnonymousMapping(Base, MappingLength))) {
      (void)::munmap(Base, MappingLength);
    }
  }
  errno = SavedErrno;
}

std::shared_ptr<WasmGuestBacking> WasmGuestBacking::Allocate(std::uint64_t Length, bool Shared) noexcept {
  if (Length == 0) {
    errno = EINVAL;
    return {};
  }

  static_assert(sizeof(std::size_t) <= sizeof(std::uint64_t));
  if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
    if (Length > std::numeric_limits<std::size_t>::max()) {
      errno = ENOMEM;
      return {};
    }
  }

  errno = 0;
  static const long CachedPageSize = []() noexcept -> long {
    const long Value = ::sysconf(_SC_PAGESIZE);
    return Value > 0 ? Value : 0;
  }();
  const long RawPageSize = CachedPageSize > 0 ? CachedPageSize : ::sysconf(_SC_PAGESIZE);
  if (RawPageSize <= 0) {
    const int Error = errno;
    errno = Error != 0 ? Error : EINVAL;
    return {};
  }

  const std::uint64_t PageSize = static_cast<std::uint64_t>(RawPageSize);
  const std::uint64_t Remainder = Length % PageSize;
  std::uint64_t RoundedLength = Length;
  if (Remainder != 0) {
    const std::uint64_t Padding = PageSize - Remainder;
    if (RoundedLength > std::numeric_limits<std::uint64_t>::max() - Padding) {
      errno = ENOMEM;
      return {};
    }
    RoundedLength += Padding;
  }

  if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
    if (RoundedLength > std::numeric_limits<std::size_t>::max()) {
      errno = ENOMEM;
      return {};
    }
  }

  const std::size_t MappingLength = static_cast<std::size_t>(RoundedLength);
  const bool CanPool = !Shared && MappingLength <= kMaxPooledPages * static_cast<std::size_t>(PageSize);
  void* Mapping = CanPool ? TryPopPooledAnonymousMapping(MappingLength, static_cast<std::size_t>(PageSize)) : nullptr;
  if (Mapping != nullptr) {
    std::memset(Mapping, 0, MappingLength);
  } else {
    // Keep the requested host mapping type. In particular, do not emulate
    // MAP_SHARED with a copied/private buffer. NOMMU kernels may themselves
    // downgrade anonymous sharing because they do not support fork; this
    // backing only promises the host kernel's behavior and same-AS aliases.
    const int MappingFlags = MAP_ANONYMOUS | (Shared ? MAP_SHARED : MAP_PRIVATE);
    errno = 0;
    Mapping = ::mmap(nullptr, MappingLength, PROT_READ | PROT_WRITE, MappingFlags, -1, 0);
    if (Mapping == MAP_FAILED) {
      const int Error = errno;
      errno = Error != 0 ? Error : ENOMEM;
      return {};
    }
  }

  WasmGuestBacking* Object = new (std::nothrow) WasmGuestBacking {Mapping, MappingLength, {}, CanPool};
  if (Object == nullptr) {
    (void)::munmap(Mapping, MappingLength);
    errno = ENOMEM;
    return {};
  }

  try {
    return std::shared_ptr<WasmGuestBacking> {Object};
  } catch (const std::bad_alloc&) {
    // The shared_ptr raw-pointer constructor deletes Object when allocating
    // its control block fails; Object's destructor releases the mapping.
    errno = ENOMEM;
    return {};
  }
}

std::optional<WasmGuestFileBacking> WasmGuestBacking::MapFile(std::int32_t FD, std::uint64_t FileOffset, std::uint64_t GuestLength,
                                                              bool Shared, bool GuestRequestsWrite) noexcept {
  if (GuestLength == 0 || (GuestLength & (GuestPageSize - 1)) != 0 || (FileOffset & (GuestPageSize - 1)) != 0) {
    return FileMappingFailure(EINVAL);
  }
  const std::uint64_t MaximumOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
  if (FileOffset > MaximumOffset || GuestLength > MaximumOffset - FileOffset) {
    return FileMappingFailure(EOVERFLOW);
  }

  auto FileInfo = OpenFileSource(FD, Shared, GuestRequestsWrite);
  if (!FileInfo) {
    return std::nullopt;
  }
  return MapFile(std::move(FileInfo->FileSource), FileOffset, GuestLength, Shared, GuestRequestsWrite);
}

std::optional<WasmGuestFileSourceInfo> WasmGuestBacking::OpenFileSource(std::int32_t FD, bool Shared, bool GuestRequestsWrite) noexcept {
  if (FD < 0) {
    errno = EBADF;
    return std::nullopt;
  }
  errno = 0;
  const int DuplicatedFD = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
  if (DuplicatedFD < 0) {
    const int Error = errno;
    errno = Error != 0 ? Error : EIO;
    return std::nullopt;
  }
  ScopedFileDescriptor StableFD {DuplicatedFD};

  struct stat FileStatus {};
  errno = 0;
  if (::fstat(StableFD.Get(), &FileStatus) != 0) {
    const int Error = errno;
    errno = Error != 0 ? Error : EIO;
    return std::nullopt;
  }
  static_assert(sizeof(FileStatus.st_dev) <= sizeof(std::uint64_t));
  static_assert(sizeof(FileStatus.st_ino) <= sizeof(std::uint64_t));
  const bool RegularFile = S_ISREG(FileStatus.st_mode);
  const bool ZeroDevice = S_ISCHR(FileStatus.st_mode) && FileStatus.st_rdev == makedev(1, 5);
  if (!RegularFile && !Shared) {
    errno = EOPNOTSUPP;
    return std::nullopt;
  }

  errno = 0;
  const int FileFlags = ::fcntl(StableFD.Get(), F_GETFL);
  if (FileFlags < 0) {
    const int Error = errno;
    errno = Error != 0 ? Error : EIO;
    return std::nullopt;
  }
  bool PathOnly {};
#ifdef O_PATH
  PathOnly = (FileFlags & O_PATH) != 0;
#endif
  if (Shared && PathOnly) {
    errno = EBADF;
    return std::nullopt;
  }
  if (!PathOnly && (FileFlags & O_ACCMODE) == O_WRONLY) {
    errno = EACCES;
    return std::nullopt;
  }
  const bool Writable = !PathOnly && (FileFlags & O_ACCMODE) == O_RDWR;
  if (Shared && GuestRequestsWrite && !Writable && !PathOnly) {
    errno = EACCES;
    return std::nullopt;
  }
  if (RegularFile && FileStatus.st_size < 0) {
    errno = EIO;
    return std::nullopt;
  }

  // Direct I/O alignment rules do not apply to native mmap accesses. The
  // software-backed guest mapping reads and writes arbitrary byte ranges, so
  // retain a separate buffered descriptor when procfs can safely reopen the
  // same regular file. If that optional reopen is unavailable, keep the
  // original duplicate and its existing behavior.
  int BufferedMappingFD = -1;
  if (RegularFile && !PathOnly) {
    BufferedMappingFD = TryOpenBufferedRegularFileDescriptor(StableFD.Get(), FileFlags, FileStatus);
  }
  ScopedFileDescriptor BufferedFD {BufferedMappingFD};
  const int SourceFD = BufferedFD.Get() >= 0 ? BufferedFD.Get() : StableFD.Get();

  auto* RawFileSource = new (std::nothrow) WasmGuestFileSource {SourceFD, static_cast<std::uint64_t>(FileStatus.st_dev),
                                                                static_cast<std::uint64_t>(FileStatus.st_ino), RegularFile, ZeroDevice,
                                                                Writable};
  if (RawFileSource == nullptr) {
    errno = ENOMEM;
    return std::nullopt;
  }
  if (SourceFD == StableFD.Get()) {
    (void)StableFD.Release();
  } else {
    (void)BufferedFD.Release();
  }

  try {
    std::shared_ptr<const WasmGuestFileSource> FileSource {RawFileSource};
    return WasmGuestFileSourceInfo {std::move(FileSource), RegularFile ? static_cast<std::uint64_t>(FileStatus.st_size) : 0};
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return std::nullopt;
  }
}

std::optional<WasmGuestFileSourceInfo> WasmGuestBacking::InspectBrokeredWritableFile(std::int32_t FD) noexcept {
  if (FD < 0) {
    errno = EBADF;
    return std::nullopt;
  }

  struct stat FileStatus {};
  errno = 0;
  if (::fstat(FD, &FileStatus) != 0) {
    const int Error = errno;
    errno = Error != 0 ? Error : EIO;
    return std::nullopt;
  }
  if (!S_ISREG(FileStatus.st_mode)) {
    errno = EOPNOTSUPP;
    return std::nullopt;
  }
  if (FileStatus.st_size < 0) {
    errno = EIO;
    return std::nullopt;
  }

  errno = 0;
  const int FileFlags = ::fcntl(FD, F_GETFL);
  if (FileFlags < 0) {
    const int Error = errno;
    errno = Error != 0 ? Error : EIO;
    return std::nullopt;
  }
  bool PathOnly {};
#ifdef O_PATH
  PathOnly = (FileFlags & O_PATH) != 0;
#endif
  if (PathOnly) {
    errno = EBADF;
    return std::nullopt;
  }
  if ((FileFlags & O_ACCMODE) != O_RDWR) {
    errno = EACCES;
    return std::nullopt;
  }

  static_assert(sizeof(FileStatus.st_dev) <= sizeof(std::uint64_t));
  static_assert(sizeof(FileStatus.st_ino) <= sizeof(std::uint64_t));
  auto* RawFileSource = new (std::nothrow) WasmGuestFileSource {-1, static_cast<std::uint64_t>(FileStatus.st_dev),
                                                                static_cast<std::uint64_t>(FileStatus.st_ino), true, false, true};
  if (RawFileSource == nullptr) {
    errno = ENOMEM;
    return std::nullopt;
  }

  try {
    std::shared_ptr<const WasmGuestFileSource> FileSource {RawFileSource};
    return WasmGuestFileSourceInfo {std::move(FileSource), static_cast<std::uint64_t>(FileStatus.st_size)};
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return std::nullopt;
  }
}

std::optional<WasmGuestFileBacking> WasmGuestBacking::MapFile(std::shared_ptr<const WasmGuestFileSource> FileSource, std::uint64_t FileOffset,
                                                              std::uint64_t GuestLength, bool Shared, bool GuestRequestsWrite) noexcept {
  static_assert(sizeof(off_t) == sizeof(std::int64_t));
  static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

  if (!FileSource || FileSource->GetFileDescriptor() < 0 || GuestLength == 0 || (GuestLength & (GuestPageSize - 1)) != 0 ||
      (FileOffset & (GuestPageSize - 1)) != 0) {
    return FileMappingFailure(EINVAL);
  }
  const std::uint64_t MaximumOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
  if (FileOffset > MaximumOffset || GuestLength > MaximumOffset - FileOffset) {
    return FileMappingFailure(EOVERFLOW);
  }

  struct stat FileStatus {};
  errno = 0;
  if (::fstat(FileSource->GetFileDescriptor(), &FileStatus) != 0) {
    const int Error = errno;
    return FileMappingFailure(Error != 0 ? Error : EIO);
  }
  const bool RegularFile = S_ISREG(FileStatus.st_mode);
  if (!RegularFile && !Shared) {
    return FileMappingFailure(EOPNOTSUPP);
  }
  errno = 0;
  const int FileFlags = ::fcntl(FileSource->GetFileDescriptor(), F_GETFL);
  if (FileFlags < 0) {
    const int Error = errno;
    return FileMappingFailure(Error != 0 ? Error : EIO);
  }
  bool PathOnly {};
#ifdef O_PATH
  PathOnly = (FileFlags & O_PATH) != 0;
#endif
  const int FileAccessMode = FileFlags & O_ACCMODE;
  if (!PathOnly && FileAccessMode == O_WRONLY) {
    return FileMappingFailure(EACCES);
  }
  const bool ReadableRegularPrivate = RegularFile && !Shared && !PathOnly &&
                                     (FileAccessMode == O_RDONLY || FileAccessMode == O_RDWR);
  const bool WritableFD = !PathOnly && FileAccessMode == O_RDWR;
  if (Shared && GuestRequestsWrite && !WritableFD && !PathOnly) {
    return FileMappingFailure(EACCES);
  }

  std::uint64_t FileAccessibleLength = GuestLength;
  std::uint64_t ObservedFileSize {};
  if (RegularFile) {
    if (FileStatus.st_size < 0) {
      return FileMappingFailure(EIO);
    }
    const std::uint64_t FileSize = static_cast<std::uint64_t>(FileStatus.st_size);
    ObservedFileSize = FileSize;
    if (FileSize > std::numeric_limits<std::uint64_t>::max() - (GuestPageSize - 1)) {
      return FileMappingFailure(EOVERFLOW);
    }
    const std::uint64_t RoundedEOF = (FileSize + GuestPageSize - 1) & ~(GuestPageSize - 1);
    FileAccessibleLength = FileOffset < RoundedEOF ? std::min(GuestLength, RoundedEOF - FileOffset) : 0;
  }

  errno = 0;
  static const long CachedHostPageSize = []() noexcept -> long {
    const long Value = ::sysconf(_SC_PAGESIZE);
    return Value > 0 ? Value : 0;
  }();
  const long RawHostPageSize = CachedHostPageSize > 0 ? CachedHostPageSize : ::sysconf(_SC_PAGESIZE);
  if (RawHostPageSize <= 0) {
    const int Error = errno;
    return FileMappingFailure(Error != 0 ? Error : EINVAL);
  }
  const std::uint64_t HostPageSize = static_cast<std::uint64_t>(RawHostPageSize);
  if (HostPageSize < GuestPageSize || (HostPageSize % GuestPageSize) != 0) {
    return FileMappingFailure(EOPNOTSUPP);
  }
  const std::uint64_t DataOffset = FileOffset % HostPageSize;
  const std::uint64_t AlignedFileOffset = FileOffset - DataOffset;
  const std::uint64_t Maximum = std::numeric_limits<std::uint64_t>::max();
  // On NOMMU, direct MAP_SHARED file mappings cannot extend past the file's
  // last resident page. Map only the real file-backed prefix; the guest
  // address-space layer represents the remaining guest pages as BusError.
  // An all-bus-error range still asks the host to map the requested span so a
  // host rejection (for example NOMMU's beyond-EOF ENODEV) remains visible.
  const std::uint64_t HostGuestLength = Shared && RegularFile && FileAccessibleLength != 0 ? FileAccessibleLength : GuestLength;
  if (HostGuestLength > Maximum - DataOffset) {
    return FileMappingFailure(EOVERFLOW);
  }
  const std::uint64_t WindowLength = DataOffset + HostGuestLength;
  const std::uint64_t Remainder = WindowLength % HostPageSize;
  std::uint64_t RoundedMappingLength = WindowLength;
  if (Remainder != 0) {
    const std::uint64_t Padding = HostPageSize - Remainder;
    if (RoundedMappingLength > Maximum - Padding) {
      return FileMappingFailure(EOVERFLOW);
    }
    RoundedMappingLength += Padding;
  }
  if (AlignedFileOffset > MaximumOffset || RoundedMappingLength > MaximumOffset - AlignedFileOffset) {
    return FileMappingFailure(EOVERFLOW);
  }
  if (RoundedMappingLength > std::numeric_limits<std::size_t>::max()) {
    return FileMappingFailure(ENOMEM);
  }

  const int MappingFlags = Shared ? MAP_SHARED : MAP_PRIVATE;
  bool HostWritable = !Shared || WritableFD;
  int HostProtection = Shared ? (PROT_READ | (HostWritable ? PROT_WRITE : 0)) : (PROT_READ | PROT_WRITE);
  errno = 0;
  void* Mapping = ::mmap(nullptr, static_cast<std::size_t>(RoundedMappingLength), HostProtection, MappingFlags,
                         FileSource->GetFileDescriptor(), static_cast<off_t>(AlignedFileOffset));
  if (Mapping == MAP_FAILED && Shared && HostWritable && !GuestRequestsWrite) {
    // Some shared files (notably sealed memfds) permit a read-only mapping but
    // reject an additional writable view. Retrying read-only preserves the
    // requested mapping while correctly disallowing later guest mprotect to
    // write on this backing. Never downgrade a guest request that includes W.
    HostWritable = false;
    HostProtection = PROT_READ;
    errno = 0;
    Mapping = ::mmap(nullptr, static_cast<std::size_t>(RoundedMappingLength), HostProtection, MappingFlags, FileSource->GetFileDescriptor(),
                     static_cast<off_t>(AlignedFileOffset));
  }
  if (Mapping == MAP_FAILED) {
    const int MapError = errno != 0 ? errno : EIO;
    const bool RetryWithPrivateCopy = ReadableRegularPrivate && MapError == EINVAL;
    if (!RetryWithPrivateCopy) {
      return FileMappingFailure(MapError);
    }

    // The default Wasm Linux profile omits CONFIG_WASM_FILE_MMAP, so its kernel
    // can reject otherwise valid private regular-file mappings with EINVAL,
    // including ranges entirely within EOF. Recreate the MAP_PRIVATE image in
    // zero-filled anonymous memory; the guest mapping layer still reports the
    // original beyond-EOF bus-error range.
    errno = 0;
    Mapping = ::mmap(nullptr, static_cast<std::size_t>(RoundedMappingLength), HostProtection, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Mapping == MAP_FAILED) {
      const int Error = errno;
      errno = Error != 0 ? Error : ENOMEM;
      return std::nullopt;
    }

    std::uint64_t BytesToRead {};
    if (AlignedFileOffset < ObservedFileSize) {
      BytesToRead = std::min(RoundedMappingLength, ObservedFileSize - AlignedFileOffset);
    }
    std::uint64_t BytesRead = 0;
    const std::uint64_t MaxReadSize = static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max());
    while (BytesRead < BytesToRead) {
      const std::uint64_t ChunkLength = std::min(BytesToRead - BytesRead, MaxReadSize);
      const auto ReadOffset = static_cast<off_t>(AlignedFileOffset + BytesRead);
      errno = 0;
      const ssize_t ReadResult = ::pread(FileSource->GetFileDescriptor(), static_cast<char*>(Mapping) + BytesRead,
                                         static_cast<std::size_t>(ChunkLength), ReadOffset);
      if (ReadResult < 0) {
        if (errno == EINTR) {
          continue;
        }
        const int ReadError = errno != 0 ? errno : EIO;
        (void)::munmap(Mapping, static_cast<std::size_t>(RoundedMappingLength));
        return FileMappingFailure(ReadError);
      }
      if (static_cast<std::uint64_t>(ReadResult) > ChunkLength) {
        (void)::munmap(Mapping, static_cast<std::size_t>(RoundedMappingLength));
        return FileMappingFailure(EIO);
      }
      if (ReadResult == 0) {
        // The file may have shrunk since fstat; the anonymous mapping remains
        // zero-filled after the bytes that were successfully read.
        break;
      }
      BytesRead += static_cast<std::uint64_t>(ReadResult);
    }
  }

  std::shared_ptr<WasmGuestPrivateFileState> PrivateFileState;
  if (!Shared && RegularFile) {
    PrivateFileState = WasmGuestPrivateFileState::Create(GuestLength, ObservedFileSize);
    if (!PrivateFileState) {
      const int Error = errno != 0 ? errno : ENOMEM;
      (void)::munmap(Mapping, static_cast<std::size_t>(RoundedMappingLength));
      return FileMappingFailure(Error);
    }
  }

  const std::uint32_t MaximumProtection = FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Execute |
                                          (HostWritable ? FEXCore::CPU::WasmGuestAddressSpace::Write : 0);

  const std::size_t MappingLength = static_cast<std::size_t>(RoundedMappingLength);
  WasmGuestBacking* Object = new (std::nothrow) WasmGuestBacking {Mapping, MappingLength, FileSource};
  if (Object == nullptr) {
    const int Error = ENOMEM;
    (void)::munmap(Mapping, MappingLength);
    return FileMappingFailure(Error);
  }

  try {
    std::shared_ptr<WasmGuestBacking> Backing {Object};
    return WasmGuestFileBacking {std::move(Backing),    DataOffset, FileAccessibleLength,       MaximumProtection,
                                 std::move(FileSource), FileOffset, std::move(PrivateFileState)};
  } catch (const std::bad_alloc&) {
    // shared_ptr deletes Object on control-block allocation failure; its
    // destructor unmaps the full host-page-aligned file mapping.
    return FileMappingFailure(ENOMEM);
  }
}

std::uint64_t WasmGuestBacking::HostBase() const noexcept {
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Base));
}

std::uint64_t WasmGuestBacking::Length() const noexcept {
  return static_cast<std::uint64_t>(MappingLength);
}
} // namespace FEXCore::CPU
