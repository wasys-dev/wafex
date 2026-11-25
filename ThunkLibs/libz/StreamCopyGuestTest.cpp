// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
constexpr std::size_t PlainSize = 4096;

class AllocatorTrace {
public:
  explicit AllocatorTrace(unsigned RefuseAttempt = 0)
    : RefuseAttempt {RefuseAttempt} {
    Active = this;
  }

  ~AllocatorTrace() {
    Active = nullptr;
  }

  AllocatorTrace(const AllocatorTrace&) = delete;
  AllocatorTrace& operator=(const AllocatorTrace&) = delete;

  void Attach(z_stream& Stream) {
    Stream.zalloc = Allocate;
    Stream.zfree = Free;
    Stream.opaque = this;
  }

  int CopyStream(int (*Copy)(z_streamp, z_streamp), z_stream& Destination, z_stream& Source) {
    // Verify that both streams own blocks after copying and that ending the
    // source releases only its blocks.
    Copying = true;
    const int Result = Copy(&Destination, &Source);
    Copying = false;
    return Result;
  }

  bool BothOwnBlocks() const {
    return !Invalid && HasBlocks(SourceBlocks) && HasBlocks(CopyBlocks);
  }

  bool OnlyCopyOwnsBlocks() const {
    return !Invalid && !HasBlocks(SourceBlocks) && HasBlocks(CopyBlocks);
  }

  bool Balanced() const {
    return !Invalid && Allocated > 0 && Freed == Allocated &&
           !HasBlocks(SourceBlocks) && !HasBlocks(CopyBlocks);
  }

  bool RefusedAfterAllocation() const {
    return Refused;
  }

private:
  using Blocks = std::array<voidpf, 16>;

  static bool HasBlocks(const Blocks& Records) {
    return std::any_of(Records.begin(), Records.end(), [](voidpf Address) { return Address != nullptr; });
  }

  static voidpf Allocate(voidpf Opaque, uInt Items, uInt Size) {
    if (Opaque != Active) {
      Active->Invalid = true;
      return Z_NULL;
    }
    if (++Active->Attempts == Active->RefuseAttempt) {
      Active->Refused = Active->Allocated > 0;
      return Z_NULL;
    }
    auto& Records = Active->Copying ? Active->CopyBlocks : Active->SourceBlocks;
    const auto Slot = std::find(Records.begin(), Records.end(), nullptr);
    if (Slot == Records.end()) {
      Active->Invalid = true;
      return Z_NULL;
    }
    *Slot = std::calloc(Items, Size);
    if (!*Slot) {
      Active->Invalid = true;
      return Z_NULL;
    }
    ++Active->Allocated;
    return *Slot;
  }

  static void Free(voidpf Opaque, voidpf Address) {
    if (Opaque != Active) {
      Active->Invalid = true;
      return;
    }
    if (Address == Z_NULL) {
      return;
    }
    for (auto* Records : {&Active->SourceBlocks, &Active->CopyBlocks}) {
      const auto Slot = std::find(Records->begin(), Records->end(), Address);
      if (Slot != Records->end()) {
        *Slot = nullptr;
        ++Active->Freed;
        std::free(Address);
        return;
      }
    }
    Active->Invalid = true;
  }

  inline static AllocatorTrace* Active {};
  Blocks SourceBlocks {};
  Blocks CopyBlocks {};
  unsigned RefuseAttempt {};
  unsigned Attempts {};
  unsigned Allocated {};
  unsigned Freed {};
  bool Copying {};
  bool Invalid {};
  bool Refused {};
};

std::vector<Bytef> MakePlain() {
  std::vector<Bytef> Plain(PlainSize);
  for (std::size_t Index = 0; Index < Plain.size(); ++Index) {
    Plain[Index] = static_cast<Bytef>((Index * 73 + (Index >> 3) * 19) & 0xff);
  }
  return Plain;
}

bool CompressReference(const std::vector<Bytef>& Plain, std::vector<Bytef>* Compressed) {
  Compressed->resize(compressBound(Plain.size()));
  uLongf Size = static_cast<uLongf>(Compressed->size());
  if (::compress2(Compressed->data(), &Size, Plain.data(), Plain.size(), Z_BEST_COMPRESSION) != Z_OK) {
    return false;
  }
  Compressed->resize(static_cast<std::size_t>(Size));
  return true;
}

bool InflateRemainder(z_streamp Stream, const std::vector<Bytef>& Plain,
                      std::vector<Bytef>* Output) {
  Output->resize(Plain.size());
  Stream->next_out = Output->data();
  Stream->avail_out = static_cast<uInt>(Output->size());
  const int Result = ::inflate(Stream, Z_FINISH);
  const std::size_t Produced = Output->size() - Stream->avail_out;
  Output->resize(Produced);
  return Result == Z_STREAM_END && Stream->total_out == Plain.size();
}

bool TestInflateCopy(const std::vector<Bytef>& Plain,
                     const std::vector<Bytef>& Compressed, AllocatorTrace* Allocator = nullptr) {
  z_stream Source {};
  z_stream Copy {};
  if (Allocator) {
    Allocator->Attach(Source);
  }
  if (::inflateInit(&Source) != Z_OK) {
    return false;
  }

  std::vector<Bytef> Prefix(19);
  Source.next_in = const_cast<Bytef*>(Compressed.data());
  Source.avail_in = static_cast<uInt>(Compressed.size());
  Source.next_out = Prefix.data();
  Source.avail_out = static_cast<uInt>(Prefix.size());
  const int PrefixResult = ::inflate(&Source, Z_NO_FLUSH);
  const std::size_t PrefixSize = Prefix.size() - Source.avail_out;
  if (PrefixResult != Z_OK || PrefixSize == 0 || PrefixSize >= Plain.size() ||
      (!Allocator && ::inflateCopy(&Source, &Source) != Z_OK) ||
      ::deflateCopy(&Copy, &Source) != Z_STREAM_ERROR) {
    (void)::inflateEnd(&Source);
    return false;
  }
  const int CopyResult = Allocator ? Allocator->CopyStream(::inflateCopy, Copy, Source) : ::inflateCopy(&Copy, &Source);
  if (CopyResult != Z_OK || Copy.state == Source.state) {
    (void)::inflateEnd(&Source);
    return false;
  }
  if (Allocator && !Allocator->BothOwnBlocks()) {
    (void)::inflateEnd(&Copy);
    (void)::inflateEnd(&Source);
    return false;
  }

#if defined(FEXWASM_LIBZ_COPY_GUEST)
  z_stream Occupied {};
  z_stream Invalid {};
  if (::inflateInit(&Occupied) != Z_OK) {
    (void)::inflateEnd(&Copy);
    (void)::inflateEnd(&Source);
    return false;
  }
  Invalid.state = reinterpret_cast<struct internal_state*>(static_cast<uintptr_t>(1));
  const bool InvalidRejected = ::inflateCopy(&Copy, &Invalid) == Z_STREAM_ERROR;
  const bool OccupiedRejected = ::inflateCopy(&Occupied, &Source) == Z_STREAM_ERROR;
  const bool OccupiedSurvived = ::inflateEnd(&Occupied) == Z_OK;
  if (!InvalidRejected || !OccupiedRejected || !OccupiedSurvived) {
    (void)::inflateEnd(&Copy);
    (void)::inflateEnd(&Source);
    return false;
  }
#endif

  std::vector<Bytef> SourceTail;
  if (!InflateRemainder(&Source, Plain, &SourceTail) || ::inflateEnd(&Source) != Z_OK ||
      (Allocator && !Allocator->OnlyCopyOwnsBlocks())) {
    (void)::inflateEnd(&Copy);
    return false;
  }

  std::vector<Bytef> CopyTail;
  const bool CopyFinished = InflateRemainder(&Copy, Plain, &CopyTail);
  const bool CopyEnded = ::inflateEnd(&Copy) == Z_OK;
  if (!CopyFinished || !CopyEnded || SourceTail != CopyTail ||
      PrefixSize + SourceTail.size() != Plain.size() ||
      std::memcmp(Prefix.data(), Plain.data(), PrefixSize) != 0 ||
      std::memcmp(SourceTail.data(), Plain.data() + PrefixSize, SourceTail.size()) != 0) {
    return false;
  }
  return true;
}

bool FinishDeflate(z_streamp Stream) {
  unsigned Calls {};
  int Result {Z_OK};
  while (Calls++ < 32) {
    Result = ::deflate(Stream, Z_FINISH);
    if (Result == Z_STREAM_END) {
      return true;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      return false;
    }
    if (Stream->avail_out == 0) {
      return false;
    }
  }
  return false;
}

bool TestDeflateCopy(const std::vector<Bytef>& Plain, AllocatorTrace* Allocator = nullptr) {
  z_stream Source {};
  z_stream Copy {};
  if (Allocator) {
    Allocator->Attach(Source);
  }
  if (::deflateInit(&Source, Z_BEST_COMPRESSION) != Z_OK) {
    return false;
  }

  std::vector<Bytef> Prefix(7);
  Source.next_in = const_cast<Bytef*>(Plain.data());
  Source.avail_in = static_cast<uInt>(Plain.size());
  Source.next_out = Prefix.data();
  Source.avail_out = static_cast<uInt>(Prefix.size());
  const int PrefixResult = ::deflate(&Source, Z_NO_FLUSH);
  const std::size_t PrefixSize = Prefix.size() - Source.avail_out;
  if (PrefixResult != Z_OK || PrefixSize == 0 || Source.total_in == 0 ||
      (!Allocator && ::deflateCopy(&Source, &Source) != Z_OK) ||
      ::inflateCopy(&Copy, &Source) != Z_STREAM_ERROR) {
    (void)::deflateEnd(&Source);
    return false;
  }
  const int CopyResult = Allocator ? Allocator->CopyStream(::deflateCopy, Copy, Source) : ::deflateCopy(&Copy, &Source);
  if (CopyResult != Z_OK || Copy.state == Source.state) {
    (void)::deflateEnd(&Source);
    return false;
  }
  if (Allocator && !Allocator->BothOwnBlocks()) {
    (void)::deflateEnd(&Copy);
    (void)::deflateEnd(&Source);
    return false;
  }

#if defined(FEXWASM_LIBZ_COPY_GUEST)
  z_stream Occupied {};
  if (::deflateInit(&Occupied, Z_DEFAULT_COMPRESSION) != Z_OK) {
    (void)::deflateEnd(&Copy);
    (void)::deflateEnd(&Source);
    return false;
  }
  const bool OccupiedRejected = ::deflateCopy(&Occupied, &Source) == Z_STREAM_ERROR;
  const bool OccupiedSurvived = ::deflateEnd(&Occupied) == Z_OK;
  if (!OccupiedRejected || !OccupiedSurvived) {
    (void)::deflateEnd(&Copy);
    (void)::deflateEnd(&Source);
    return false;
  }
#endif

  constexpr std::size_t OutputCapacity = PlainSize + 512;
  std::vector<Bytef> SourceBytes(OutputCapacity);
  std::copy_n(Prefix.data(), PrefixSize, SourceBytes.data());
  Source.next_out = SourceBytes.data() + PrefixSize;
  Source.avail_out = static_cast<uInt>(SourceBytes.size() - PrefixSize);
  const bool SourceFinished = FinishDeflate(&Source);
  const std::size_t SourceSize = static_cast<std::size_t>(Source.total_out);
  const bool SourceEnded = ::deflateEnd(&Source) == Z_OK;
  const bool CopySurvived = !Allocator || Allocator->OnlyCopyOwnsBlocks();

  std::vector<Bytef> CopyBytes(OutputCapacity);
  std::copy_n(Prefix.data(), PrefixSize, CopyBytes.data());
  Copy.next_out = CopyBytes.data() + PrefixSize;
  Copy.avail_out = static_cast<uInt>(CopyBytes.size() - PrefixSize);
  const bool CopyFinished = FinishDeflate(&Copy);
  const std::size_t CopySize = static_cast<std::size_t>(Copy.total_out);
  const bool CopyEnded = ::deflateEnd(&Copy) == Z_OK;

  if (!SourceFinished || !SourceEnded || !CopySurvived || !CopyFinished || !CopyEnded ||
      SourceSize != CopySize ||
      !std::equal(SourceBytes.begin(), SourceBytes.begin() + SourceSize, CopyBytes.begin())) {
    return false;
  }

  std::vector<Bytef> Restored(Plain.size());
  uLongf RestoredSize = static_cast<uLongf>(Restored.size());
  return ::uncompress(Restored.data(), &RestoredSize, SourceBytes.data(), SourceSize) == Z_OK &&
         RestoredSize == Plain.size() && Restored == Plain;
}

bool TestDeflateInitRefusal() {
  AllocatorTrace Allocator {2};
  z_stream Stream {};
  Allocator.Attach(Stream);
  const int Result = ::deflateInit(&Stream, Z_BEST_COMPRESSION);
  if (Result == Z_OK) {
    (void)::deflateEnd(&Stream);
    return false;
  }
  return Result == Z_MEM_ERROR && Stream.state == Z_NULL &&
         Allocator.RefusedAfterAllocation() && Allocator.Balanced();
}
} // namespace

int main() {
  const std::vector<Bytef> Plain = MakePlain();
  std::vector<Bytef> Compressed;
  if (!CompressReference(Plain, &Compressed) ||
      !TestInflateCopy(Plain, Compressed) ||
      !TestDeflateCopy(Plain)) {
    std::fprintf(stderr, "libz stream-copy consumer failed\n");
    return 1;
  }
  {
    AllocatorTrace Allocator;
    if (!TestInflateCopy(Plain, Compressed, &Allocator) || !Allocator.Balanced()) {
      std::fprintf(stderr, "libz stream-copy custom inflate allocator failed\n");
      return 1;
    }
  }
  {
    AllocatorTrace Allocator;
    if (!TestDeflateCopy(Plain, &Allocator) || !Allocator.Balanced()) {
      std::fprintf(stderr, "libz stream-copy custom deflate allocator failed\n");
      return 1;
    }
  }
  if (!TestDeflateInitRefusal()) {
    std::fprintf(stderr, "libz stream-copy allocation refusal cleanup failed\n");
    return 1;
  }
  std::puts("LIBZ_STREAM_COPY_OK");
  return 0;
}
