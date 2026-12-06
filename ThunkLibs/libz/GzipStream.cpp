// SPDX-License-Identifier: MIT

#include "GzipStream.h"

#include <FEXWasm/ThunkArguments.h>

#pragma push_macro("GZIP")
#undef GZIP
#include <gzguts.h>
#pragma pop_macro("GZIP")
#include <zlib.h>
#ifdef gzgetc
#undef gzgetc
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

// gzguts.h can redeclare this public function outside zlib.h's extern "C"
// block when the target lacks _LFS64_LARGEFILE. Give the C symbol a distinct
// C++ identifier so this translation unit still links to zlib's C entrypoint.
#define FEXWASM_LIBZ_STRINGIFY_INNER(Value) #Value
#define FEXWASM_LIBZ_STRINGIFY(Value) FEXWASM_LIBZ_STRINGIFY_INNER(Value)
extern "C" z_off64_t ZEXPORT FEXWasmGzipTell64(gzFile File)
  __asm__(FEXWASM_LIBZ_STRINGIFY(gztell64));
extern "C" z_off64_t ZEXPORT FEXWasmGzipSeek64(gzFile File, z_off64_t Offset, int Whence)
  __asm__(FEXWASM_LIBZ_STRINGIFY(gzseek64));
extern "C" z_off64_t ZEXPORT FEXWasmGzipOffset64(gzFile File)
  __asm__(FEXWASM_LIBZ_STRINGIFY(gzoffset64));
extern "C" void FEXWasmGzipSetError(gz_statep State, int Error, const char* Message)
  __asm__(FEXWASM_LIBZ_STRINGIFY(gz_error));
#undef FEXWASM_LIBZ_STRINGIFY
#undef FEXWASM_LIBZ_STRINGIFY_INNER

namespace FEXWasm::LibZInternal {
namespace {

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned) == sizeof(uint32_t));
static_assert(sizeof(std::size_t) == sizeof(uint64_t));
static_assert(sizeof(z_size_t) == sizeof(uint64_t));
static_assert(sizeof(va_list) == sizeof(void*));
static_assert(std::is_pointer_v<va_list>);
static_assert(sizeof(z_off_t) == sizeof(int64_t));
static_assert(sizeof(z_off64_t) == sizeof(int64_t));
static_assert(offsetof(gz_state, x) == 0);
static_assert(sizeof(gzFile_s) == 24);
static_assert(offsetof(gzFile_s, have) == 0);
static_assert(offsetof(gzFile_s, next) == 8);
static_assert(offsetof(gzFile_s, pos) == 16);

struct GzipSession {
  explicit GzipSession(uint64_t Address) noexcept
    : GuestAddress {Address} {}

  ~GzipSession() {
    if (HostFile && !CloseCalled) {
      gzFile File = std::exchange(HostFile, nullptr);
      CloseCalled = true;
      (void)::gzclose(File);
    }
    std::free(ErrorSnapshot);
  }

  uint64_t GuestAddress {};
  uint64_t Token {};
  GzipSession* Next {};
  std::atomic<uint32_t> References {1};
  gzFile HostFile {};
  std::mutex Mutex;
  bool Active {};
  bool CloseCalled {};
  char* ErrorSnapshot {};
  uint64_t ErrorSnapshotLength {};
  uint64_t ErrorSnapshotToken {};
  uint64_t NextErrorSnapshotToken {1};
};

std::mutex RegistryMutex;
GzipSession* RegistryHead {};
uint64_t NextToken {1};

// A public gzip bridge may perform guest copies, position queries, and session
// cleanup after the zlib call that owns errno. Keep that call's errno until the
// generated propagate_errno wrapper has copied it back to the guest.
class PreserveErrno final {
public:
  PreserveErrno() noexcept : Original {errno}, Value {Original} {}
  ~PreserveErrno() { errno = Value; }
  void Capture() noexcept { Value = errno; }
  void Restore() const noexcept { errno = Value; }

private:
  int Original;
  int Value;
};

void ReleaseSession(GzipSession* Session) noexcept {
  if (Session->References.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    Session->~GzipSession();
    std::free(Session);
  }
}

class GzipSessionReference final {
public:
  GzipSessionReference() noexcept = default;
  explicit GzipSessionReference(GzipSession* Value) noexcept
    : Value {Value} {}
  ~GzipSessionReference() {
    if (Value) {
      ReleaseSession(Value);
    }
  }
  GzipSessionReference(const GzipSessionReference&) = delete;
  GzipSessionReference& operator=(const GzipSessionReference&) = delete;
  GzipSessionReference(GzipSessionReference&& Other) noexcept
    : Value {std::exchange(Other.Value, nullptr)} {}
  GzipSessionReference& operator=(GzipSessionReference&&) = delete;

  GzipSession* get() const noexcept { return Value; }
  GzipSession* operator->() const noexcept { return Value; }
  explicit operator bool() const noexcept { return Value != nullptr; }

private:
  GzipSession* Value {};
};

GzipSession* AllocateSession(uint64_t GuestAddress) noexcept {
  void* Memory = std::malloc(sizeof(GzipSession));
  if (!Memory) {
    return nullptr;
  }
  return new (Memory) GzipSession {GuestAddress};
}

bool InsertInitializingSession(GzipSession* Session) noexcept {
  std::lock_guard Lock {RegistryMutex};
  for (GzipSession* Existing = RegistryHead; Existing; Existing = Existing->Next) {
    if (Existing->GuestAddress == Session->GuestAddress) {
      return false;
    }
  }
  if (NextToken == 0) {
    return false;
  }

  Session->Token = NextToken;
  NextToken = NextToken == std::numeric_limits<uint64_t>::max() ? 0 : NextToken + 1;
  Session->References.fetch_add(1, std::memory_order_relaxed); // Registry reference.
  Session->Next = RegistryHead;
  RegistryHead = Session;
  return true;
}

void ActivateSession(GzipSession* Session) noexcept {
  std::lock_guard Lock {RegistryMutex};
  // Only the creator can see this reserved session until it becomes active.
  Session->Active = true;
}

void UnregisterSession(GzipSession* Session) noexcept {
  bool Removed {};
  {
    std::lock_guard Lock {RegistryMutex};
    GzipSession** Link = &RegistryHead;
    while (*Link) {
      if (*Link == Session) {
        *Link = Session->Next;
        Session->Next = nullptr;
        Session->Active = false;
        Removed = true;
        break;
      }
      Link = &(*Link)->Next;
    }
  }
  if (Removed) {
    ReleaseSession(Session); // Drop the registry reference outside the lock.
  }
}

GzipSessionReference AcquireSession(uint64_t GuestAddress, uint64_t Token) noexcept {
  std::lock_guard Lock {RegistryMutex};
  for (GzipSession* Session = RegistryHead; Session; Session = Session->Next) {
    if (Session->Active && Session->GuestAddress == GuestAddress && Session->Token == Token) {
      Session->References.fetch_add(1, std::memory_order_relaxed);
      return GzipSessionReference {Session};
    }
  }
  return {};
}

void TriggerReadFault() noexcept {
  uint8_t Byte {};
  (void)FEXWasmReadThunkArguments(&Byte, std::numeric_limits<uint64_t>::max(), sizeof(Byte));
}

void TriggerWriteFault() noexcept {
  const uint8_t Byte {};
  (void)FEXWasmWriteThunkResult(std::numeric_limits<uint64_t>::max(), &Byte, sizeof(Byte));
}

bool AddGuestOffset(uint64_t Base, uint64_t Offset, uint64_t* Result) noexcept {
  if (Offset > std::numeric_limits<uint64_t>::max() - Base) {
    return false;
  }
  *Result = Base + Offset;
  return true;
}

struct OwnedGuestString {
  ~OwnedGuestString() { std::free(Data); }
  char* Data {};
};

bool ReadGuestString(uint64_t GuestString, OwnedGuestString* String) noexcept {
  constexpr std::size_t InitialCapacity = 32;
  std::size_t Capacity = InitialCapacity;
  std::size_t Length {};
  char* Data = static_cast<char*>(std::malloc(Capacity));
  if (!Data) {
    return false;
  }

  for (;;) {
    uint64_t Address {};
    if (!AddGuestOffset(GuestString, Length, &Address)) {
      TriggerReadFault();
      std::free(Data);
      return false;
    }

    uint8_t Byte {};
    if (!FEXWasmReadThunkArguments(&Byte, Address, sizeof(Byte))) {
      std::free(Data);
      return false;
    }

    if (Length == Capacity) {
      if (Capacity > std::numeric_limits<std::size_t>::max() / 2) {
        std::free(Data);
        return false;
      }
      const std::size_t NewCapacity = Capacity * 2;
      void* NewData = std::realloc(Data, NewCapacity);
      if (!NewData) {
        std::free(Data);
        return false;
      }
      Data = static_cast<char*>(NewData);
      Capacity = NewCapacity;
    }

    Data[Length++] = static_cast<char>(Byte);
    if (Byte == 0) {
      String->Data = Data;
      return true;
    }
  }
}

bool ReadGuestToken(uint64_t GuestFile, uint64_t* Token) noexcept {
  uint64_t TokenAddress {};
  if (!AddGuestOffset(GuestFile, offsetof(GuestGzFile64, Token), &TokenAddress)) {
    TriggerReadFault();
    return false;
  }
  return FEXWasmReadThunkArguments(Token, TokenAddress, sizeof(*Token));
}

gz_statep GetHostState(gzFile File) noexcept {
  return reinterpret_cast<gz_statep>(File);
}

bool IsReadable(gzFile File) noexcept {
  const gz_statep State = GetHostState(File);
  return State->mode == GZ_READ && (State->err == Z_OK || State->err == Z_BUF_ERROR);
}

bool IsWritable(gzFile File) noexcept {
  const gz_statep State = GetHostState(File);
  return State->mode == GZ_WRITE && State->err == Z_OK;
}

bool WriteGuestPositionValue(uint64_t GuestFile, z_off64_t Position) noexcept {
  if (Position < 0) {
    return true;
  }

  uint64_t PositionAddress {};
  if (!AddGuestOffset(GuestFile, offsetof(GuestGzFile64, Position), &PositionAddress)) {
    TriggerWriteFault();
    return false;
  }
  const int64_t GuestPosition = static_cast<int64_t>(Position);
  return FEXWasmWriteThunkResult(PositionAddress, &GuestPosition, sizeof(GuestPosition));
}

bool WriteGuestPosition(uint64_t GuestFile, gzFile HostFile) noexcept {
  return WriteGuestPositionValue(GuestFile, FEXWasmGzipTell64(HostFile));
}

bool CopyGzipItemChunk(bool ToGuest, uint64_t GuestBuffer, uint64_t Offset,
                       Bytef* Buffer, z_size_t Count) noexcept {
  uint64_t GuestAddress {};
  if (!AddGuestOffset(GuestBuffer, Offset, &GuestAddress)) {
    if (ToGuest) {
      TriggerWriteFault();
    } else {
      TriggerReadFault();
    }
    return false;
  }
  return ToGuest ? FEXWasmWriteThunkResult(GuestAddress, Buffer, Count) :
                   FEXWasmReadThunkArguments(Buffer, GuestAddress, Count);
}

uint64_t TransferGzipItems(bool Read, uint64_t GuestFile, uint64_t GuestBuffer,
                           z_size_t Size, z_size_t Items) noexcept {
  PreserveErrno Errno;
  uint64_t Token {};
  if (GuestFile == 0 || !ReadGuestToken(GuestFile, &Token)) {
    return 0;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return 0;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return 0;
  }

  const gzFile HostFile = Session->HostFile;
  // zlib checks the mode and prior error before checking multiplication.
  // All of these paths return without inspecting the buffer or moving the
  // logical position. Let the real entry point set the overflow error state.
  if (!(Read ? IsReadable(HostFile) : IsWritable(HostFile)) || Size == 0 ||
      Items == 0 || Items > std::numeric_limits<z_size_t>::max() / Size) {
    Errno.Restore();
    const auto Result = Read ? ::gzfread(nullptr, Size, Items, HostFile) :
                               ::gzfwrite(nullptr, Size, Items, HostFile);
    Errno.Capture();
    return Result;
  }

  constexpr z_size_t MaxChunk = 64 * 1024;
  const z_size_t Length = Size * Items;
  const z_size_t Capacity = std::min(Length, MaxChunk);
  std::unique_ptr<Bytef, decltype(&std::free)> Buffer {
    static_cast<Bytef*>(std::malloc(Capacity)), std::free};
  if (!Buffer) {
    Errno.Capture();
    return 0;
  }

  // Transfer bytes so an item can cross a bounce-buffer boundary. zlib
  // delivers the incomplete last item at EOF without counting it.
  z_size_t Transferred = 0;
  bool Succeeded = true;
  while (Transferred < Length) {
    const z_size_t Count = std::min(Length - Transferred, Capacity);
    if (!Read && !CopyGzipItemChunk(false, GuestBuffer, Transferred, Buffer.get(), Count)) {
      if (Transferred == 0) {
        return 0;
      }
      Succeeded = false;
      break;
    }
    Errno.Restore();
    const z_size_t Bytes = Read ? ::gzfread(Buffer.get(), 1, Count, HostFile) :
                                  ::gzfwrite(Buffer.get(), 1, Count, HostFile);
    Errno.Capture();
    if (Read) {
      Succeeded = IsReadable(HostFile) &&
                  (Bytes == 0 || CopyGzipItemChunk(true, GuestBuffer, Transferred, Buffer.get(), Bytes));
    } else {
      // The pinned gz_write returns zero if it fails after consuming input.
      Succeeded = Bytes == Count;
    }
    Transferred += Bytes;
    if (!Succeeded || Bytes != Count) {
      break;
    }
  }
  const bool PositionSucceeded = WriteGuestPosition(GuestFile, HostFile);
  return Succeeded && PositionSucceeded ? Transferred / Size : 0;
}

} // namespace

int GzipStreamOpenResult(uint64_t GuestFile, int FD, uint64_t GuestMode) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0 || FD < 0) {
    return 0;
  }

  OwnedGuestString Mode;
  if (!ReadGuestString(GuestMode, &Mode)) {
    Errno.Capture();
    return 0;
  }

  uint64_t ValidatedGuestFile {};
  if (!FEXWasmValidateThunkResultRange(GuestFile, 0, sizeof(GuestGzFile64),
                                      &ValidatedGuestFile)) {
    return 0;
  }

  GzipSession* Session = AllocateSession(GuestFile);
  if (!Session) {
    Errno.Capture();
    return 0;
  }
  if (!InsertInitializingSession(Session)) {
    ReleaseSession(Session);
    return 0;
  }

  // New zlib streams start at logical position zero even with O_APPEND.
  // Complete fallible guest setup before gzdopen takes ownership of FD.
  GuestGzFile64 GuestState {};
  GuestState.Token = Session->Token;
  if (!FEXWasmWriteThunkResult(GuestFile, &GuestState, sizeof(GuestState))) {
    UnregisterSession(Session);
    ReleaseSession(Session);
    return 0;
  }

  Errno.Restore();
  Session->HostFile = ::gzdopen(FD, Mode.Data);
  Errno.Capture();
  if (!Session->HostFile) {
    UnregisterSession(Session);
    ReleaseSession(Session);
    return 0;
  }

  ActivateSession(Session);
  ReleaseSession(Session); // Registry now owns the live session.
  return 1;
}

int GzipStreamReadResult(uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  if (!IsReadable(Session->HostFile) || Length > static_cast<unsigned>(INT_MAX)) {
    uint8_t Dummy {};
    const int Result = ::gzread(Session->HostFile, &Dummy, Length);
    Errno.Capture();
    return Result;
  }
  if (Length == 0) {
    const int Result = ::gzread(Session->HostFile, nullptr, 0);
    Errno.Capture();
    return Result;
  }

  uint64_t ValidatedGuestBuffer {};
  if (GuestBuffer == 0 ||
      !FEXWasmValidateThunkResultRange(GuestBuffer, 0, Length, &ValidatedGuestBuffer)) {
    TriggerWriteFault();
    return -1;
  }

  auto* Output = static_cast<Bytef*>(std::malloc(Length));
  if (!Output) {
    Errno.Capture();
    return -1;
  }

  const int Result = ::gzread(Session->HostFile, Output, Length);
  Errno.Capture();
  bool CopySucceeded = true;
  if (Result > 0) {
    CopySucceeded = FEXWasmWriteThunkResult(GuestBuffer, Output, static_cast<std::size_t>(Result));
  }
  std::free(Output);

  const bool PositionSucceeded = WriteGuestPosition(GuestFile, Session->HostFile);
  if (!CopySucceeded || !PositionSucceeded) {
    return -1;
  }
  return Result;
}

int GzipStreamWriteResult(uint64_t GuestFile, uint64_t GuestBuffer, unsigned Length) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return 0;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return 0;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return 0;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return 0;
  }

  if (!IsWritable(Session->HostFile) || Length > static_cast<unsigned>(INT_MAX)) {
    uint8_t Dummy {};
    const int Result = ::gzwrite(Session->HostFile, &Dummy, Length);
    Errno.Capture();
    return Result;
  }
  if (Length == 0) {
    const int Result = ::gzwrite(Session->HostFile, nullptr, 0);
    Errno.Capture();
    return Result;
  }

  uint64_t EndAddress {};
  if (GuestBuffer == 0 || !AddGuestOffset(GuestBuffer, Length - 1, &EndAddress)) {
    TriggerReadFault();
    return 0;
  }

  auto* Input = static_cast<Bytef*>(std::malloc(Length));
  if (!Input) {
    Errno.Capture();
    return 0;
  }
  if (!FEXWasmReadThunkArguments(Input, GuestBuffer, Length)) {
    std::free(Input);
    return 0;
  }

  const int Result = ::gzwrite(Session->HostFile, Input, Length);
  Errno.Capture();
  std::free(Input);

  if (!WriteGuestPosition(GuestFile, Session->HostFile)) {
    return 0;
  }
  return Result;
}

uint64_t GzipStreamReadItemsResult(uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items) noexcept {
  return TransferGzipItems(true, GuestFile, GuestBuffer, Size, Items);
}

uint64_t GzipStreamWriteItemsResult(uint64_t GuestFile, uint64_t GuestBuffer, uint64_t Size, uint64_t Items) noexcept {
  return TransferGzipItems(false, GuestFile, GuestBuffer, Size, Items);
}

int GzipStreamPutSResult(uint64_t GuestFile, uint64_t GuestString) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  // gzputs checks the stream mode/error before strlen. Preserve that order so
  // a bad guest string is not read when zlib would already reject the stream.
  if (!IsWritable(Session->HostFile)) {
    static constexpr char EmptyString[] = "";
    const int Result = ::gzputs(Session->HostFile, EmptyString);
    Errno.Capture();
    return Result;
  }

  OwnedGuestString String;
  if (!ReadGuestString(GuestString, &String)) {
    return -1;
  }

  const int Result = ::gzputs(Session->HostFile, String.Data);
  Errno.Capture();
  if (!WriteGuestPosition(GuestFile, Session->HostFile)) {
    return -1;
  }
  return Result;
}

int GzipStreamGetSResult(
  uint64_t GuestFile, uint64_t GuestBuffer, int Length) noexcept {
  PreserveErrno Errno;
  // The pinned gzgets checks only these values before consulting the stream.
  // In particular, len <= 0 and a null buffer must not touch guest memory.
  if (GuestFile == 0 || GuestBuffer == 0 || Length < 1) {
    return 0;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return 0;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return 0;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return 0;
  }

  // gzgets(len == 1) performs the host stream checks and any pending skip, but
  // the pinned implementation returns NULL without writing even a terminator.
  char SingleByte {};
  char* Output = &SingleByte;
  if (Length > 1) {
    Output = static_cast<char*>(std::malloc(static_cast<std::size_t>(Length)));
    if (!Output) {
      Errno.Capture();
      return 0;
    }
  }

  gz_statep State = GetHostState(Session->HostFile);
  const z_off64_t PositionBefore = State->x.pos;
  const bool HadPendingSeek = State->seek != 0;
  const z_off64_t PendingSkip = HadPendingSeek ? State->skip : 0;
  char* const HostResult = ::gzgets(Session->HostFile, Output, Length);
  Errno.Capture();

  std::size_t Produced {};
  bool PositionDeltaValid = PositionBefore >= 0 && State->x.pos >= PositionBefore;
  if (PositionDeltaValid) {
    uint64_t Delta = static_cast<uint64_t>(State->x.pos) -
      static_cast<uint64_t>(PositionBefore);
    if (HadPendingSeek) {
      if (PendingSkip < 0) {
        PositionDeltaValid = false;
      } else if (State->seek != 0 || Delta < static_cast<uint64_t>(PendingSkip)) {
        // The seek was rejected or reached EOF before its requested distance;
        // no gzgets output bytes were copied in either case.
        Delta = 0;
      } else {
        Delta -= static_cast<uint64_t>(PendingSkip);
      }
    }
    if (PositionDeltaValid && Delta <= static_cast<uint64_t>(Length - 1)) {
      Produced = static_cast<std::size_t>(Delta);
    } else {
      PositionDeltaValid = false;
    }
  }

  std::size_t CopyLength {};
  if (PositionDeltaValid) {
    CopyLength = Produced + (HostResult != nullptr ? 1 : 0);
  }

  bool CopySucceeded = true;
  if (CopyLength != 0) {
    CopySucceeded = FEXWasmWriteThunkResult(GuestBuffer, Output, CopyLength);
  }
  if (Length > 1) {
    std::free(Output);
  }

  // gzgets may consume a pending skip even when it returns NULL (including
  // len == 1), so keep the guest-visible tell position synchronized.
  const bool PositionSucceeded = WriteGuestPosition(GuestFile, Session->HostFile);
  if (!PositionDeltaValid || !CopySucceeded || !PositionSucceeded) {
    return 0;
  }
  return HostResult != nullptr ? 1 : 0;
}

int GzipStreamBufferResult(uint64_t GuestFile, unsigned Size) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  const int Result = ::gzbuffer(Session->HostFile, Size);
  Errno.Capture();
  return Result;
}

int GzipStreamSetParamsResult(
  uint64_t GuestFile, int Level, int Strategy) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return Z_STREAM_ERROR;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return Z_STREAM_ERROR;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return Z_STREAM_ERROR;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return Z_STREAM_ERROR;
  }

  const int Result = ::gzsetparams(Session->HostFile, Level, Strategy);
  Errno.Capture();
  if (Result == Z_OK && !WriteGuestPosition(GuestFile, Session->HostFile)) {
    return Z_STREAM_ERROR;
  }
  return Result;
}

int GzipStreamDirectResult(uint64_t GuestFile) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return 0;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return 0;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return 0;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return 0;
  }

  const int Result = ::gzdirect(Session->HostFile);
  Errno.Capture();
  return Result;
}

int64_t GzipStreamPrintfPrepareResult(
  uint64_t GuestFile, uint64_t GuestSessionToken) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return Z_STREAM_ERROR;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return Z_STREAM_ERROR;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return Z_STREAM_ERROR;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return Z_STREAM_ERROR;
  }

  // Calling the real zlib entry with an empty format performs its stream-mode,
  // initialization, and pending-seek work before the guest formatter touches
  // any format or variadic pointers. It produces no input bytes.
  const int Result = ::gzprintf(Session->HostFile, "");
  Errno.Capture();
  if (!WriteGuestPosition(GuestFile, Session->HostFile)) {
    return Z_STREAM_ERROR;
  }
  if (Result != 0) {
    return Result;
  }

  const gz_statep State = GetHostState(Session->HostFile);
  if (State->size == 0) {
    return Z_STREAM_ERROR;
  }
  if (!FEXWasmWriteThunkResult(GuestSessionToken, &Session->Token, sizeof(Session->Token))) {
    return Z_STREAM_ERROR;
  }
  return static_cast<int64_t>(State->size);
}

int GzipStreamPrintfOutOfMemoryResult(
  uint64_t GuestFile, uint64_t Token) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return Z_STREAM_ERROR;
  }

  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return Z_STREAM_ERROR;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return Z_STREAM_ERROR;
  }

  // Preserve gzvprintf's stream check order: it reports Z_STREAM_ERROR before
  // attempting its internal work when the stream is not writable.
  if (!IsWritable(Session->HostFile)) {
    const int Result = ::gzprintf(Session->HostFile, "");
    Errno.Capture();
    (void)WriteGuestPosition(GuestFile, Session->HostFile);
    return Result;
  }

  FEXWasmGzipSetError(GetHostState(Session->HostFile), Z_MEM_ERROR, "out of memory");
  Errno.Capture();
  return GetHostState(Session->HostFile)->err;
}

int GzipStreamPrintfFinishResult(
  uint64_t GuestFile, uint64_t Token, uint64_t GuestBytes, uint32_t Length) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return Z_STREAM_ERROR;
  }

  // %n may write anywhere in guest memory, including the opaque gzFile prefix.
  // Use the token saved by Prepare so formatting cannot redirect this call to a
  // different session if that guest prefix is modified or its address reused.
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return Z_STREAM_ERROR;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return Z_STREAM_ERROR;
  }

  if (!IsWritable(Session->HostFile)) {
    const int Result = ::gzprintf(Session->HostFile, "");
    Errno.Capture();
    if (!WriteGuestPosition(GuestFile, Session->HostFile)) {
      return Z_STREAM_ERROR;
    }
    return Result;
  }
  if (Length == 0) {
    return 0;
  }

  const gz_statep State = GetHostState(Session->HostFile);
  if (Length >= State->size || Length > static_cast<uint32_t>(INT_MAX)) {
    return 0;
  }

  const std::size_t Count = Length;
  if (Count > std::numeric_limits<std::size_t>::max() / sizeof(uint64_t) ||
      Count > (std::numeric_limits<std::size_t>::max() - 1) / 2) {
    FEXWasmGzipSetError(State, Z_MEM_ERROR, "out of memory");
    Errno.Capture();
    return State->err;
  }
  const std::size_t ArgumentsSize = Count * sizeof(uint64_t);
  const std::size_t FormatSize = Count * 2 + 1;
  if (ArgumentsSize > std::numeric_limits<std::size_t>::max() - FormatSize) {
    FEXWasmGzipSetError(State, Z_MEM_ERROR, "out of memory");
    Errno.Capture();
    return State->err;
  }

  const std::size_t StorageSize = ArgumentsSize + FormatSize;
  auto* Storage = static_cast<uint8_t*>(std::malloc(StorageSize));
  if (!Storage) {
    FEXWasmGzipSetError(State, Z_MEM_ERROR, "out of memory");
    Errno.Capture();
    return State->err;
  }

  auto* Arguments = reinterpret_cast<uint64_t*>(Storage);
  if (!FEXWasmReadThunkArguments(Storage, GuestBytes, Count)) {
    std::free(Storage);
    return Z_STREAM_ERROR;
  }

  // Expand bytes backwards so the first Count bytes can be copied directly
  // into the beginning of the aligned slot array before constructing the
  // Linux64 variadic argument slots.
  for (std::size_t Index = Count; Index-- > 0;) {
    const uint8_t Byte = Storage[Index];
    Arguments[Index] = static_cast<uint64_t>(Byte);
  }

  auto* Format = reinterpret_cast<char*>(Arguments + Count);
  for (std::size_t Index = 0; Index < Count; ++Index) {
    Format[Index * 2] = '%';
    Format[Index * 2 + 1] = 'c';
  }
  Format[FormatSize - 1] = '\0';

  // This is the wasm64 Linux variadic ABI: va_list is a pointer and each
  // promoted int occupies an eight-byte slot. It is not the x86 SysV va_list
  // structure received by the guest entrypoint.
  va_list HostArguments = reinterpret_cast<va_list>(Arguments);
  const int Result = ::gzvprintf(Session->HostFile, Format, HostArguments);
  Errno.Capture();
  std::free(Storage);

  if (!WriteGuestPosition(GuestFile, Session->HostFile)) {
    return Z_STREAM_ERROR;
  }
  return Result;
}

int GzipStreamFlushResult(uint64_t GuestFile, int Flush) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return Z_STREAM_ERROR;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return Z_STREAM_ERROR;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return Z_STREAM_ERROR;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return Z_STREAM_ERROR;
  }

  const int Result = ::gzflush(Session->HostFile, Flush);
  Errno.Capture();
  if (Result == Z_OK && !WriteGuestPosition(GuestFile, Session->HostFile)) {
    return Z_STREAM_ERROR;
  }
  return Result;
}

int GzipStreamGetCResult(uint64_t GuestFile) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  const bool CanRead = IsReadable(Session->HostFile);
  const int Result = ::gzgetc(Session->HostFile);
  Errno.Capture();
  if (!CanRead || !WriteGuestPosition(GuestFile, Session->HostFile)) {
    return CanRead ? -1 : Result;
  }
  return Result;
}

int GzipStreamUngetCResult(uint64_t GuestFile, int Character) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  // Let zlib perform its read-mode/error checks and EOF pushback handling.
  // It can also consume a pending seek before rejecting a negative character,
  // so preserve the host call's position even when it returns -1.
  const bool CanRead = IsReadable(Session->HostFile);
  const int Result = ::gzungetc(Character, Session->HostFile);
  Errno.Capture();
  if (!CanRead || !WriteGuestPosition(GuestFile, Session->HostFile)) {
    return CanRead ? -1 : Result;
  }
  return Result;
}

int GzipStreamPutCResult(uint64_t GuestFile, int Character) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  const bool CanWrite = IsWritable(Session->HostFile);
  const int Result = ::gzputc(Session->HostFile, Character);
  Errno.Capture();
  if (!CanWrite || !WriteGuestPosition(GuestFile, Session->HostFile)) {
    return CanWrite ? -1 : Result;
  }
  return Result;
}

int64_t GzipStreamSeekResult(uint64_t GuestFile, int64_t Offset, int Whence) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  const z_off64_t Result = FEXWasmGzipSeek64(Session->HostFile, Offset, Whence);
  Errno.Capture();
  if (Result < 0 || !WriteGuestPositionValue(GuestFile, Result)) {
    return -1;
  }
  return static_cast<int64_t>(Result);
}

static int64_t QueryGzipPosition(uint64_t GuestFile, z_off64_t (*Query)(gzFile)) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  const auto Result = Query(Session->HostFile);
  Errno.Capture();
  return static_cast<int64_t>(Result);
}

int64_t GzipStreamTellResult(uint64_t GuestFile) noexcept {
  return QueryGzipPosition(GuestFile, FEXWasmGzipTell64);
}

int64_t GzipStreamOffsetResult(uint64_t GuestFile) noexcept {
  return QueryGzipPosition(GuestFile, FEXWasmGzipOffset64);
}

int GzipStreamEofResult(uint64_t GuestFile) noexcept {
  PreserveErrno Errno;
  // Match zlib's NULL behavior without trying to read a guest token.
  if (GuestFile == 0) {
    return 0;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return 0;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return 0;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return 0;
  }

  const int Result = ::gzeof(Session->HostFile);
  Errno.Capture();
  return Result;
}

void GzipStreamClearErrorResult(uint64_t GuestFile) noexcept {
  PreserveErrno Errno;
  // gzclearerr(NULL) is a no-op in zlib.
  if (GuestFile == 0) {
    return;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return;
  }

  ::gzclearerr(Session->HostFile);
  Errno.Capture();
}

int GzipStreamRewindResult(uint64_t GuestFile) noexcept {
  PreserveErrno Errno;
  // gzrewind(NULL) returns -1 in zlib.
  if (GuestFile == 0) {
    return -1;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return -1;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return -1;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return -1;
  }

  const int Result = ::gzrewind(Session->HostFile);
  Errno.Capture();
  if (Result != 0 || !WriteGuestPosition(GuestFile, Session->HostFile)) {
    return -1;
  }
  return Result;
}

int GzipStreamErrorBeginResult(uint64_t GuestFile, uint64_t GuestErrnum,
                               uint64_t GuestQueryResult) noexcept {
  if (GuestFile == 0) {
    return GzipErrorBeginFailed;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return GzipErrorBeginFailed;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return GzipErrorBeginFailed;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return GzipErrorBeginFailed;
  }

  int ErrorCode {};
  const char* Message = ::gzerror(Session->HostFile, &ErrorCode);
  if (!Message) {
    return GzipErrorBeginFailed;
  }

  // zlib writes errnum before returning its message pointer. Keep this copyout
  // ahead of any snapshot allocation so a bad errnum retains precedence.
  if (GuestErrnum != 0 &&
      !FEXWasmWriteThunkResult(GuestErrnum, &ErrorCode, sizeof(ErrorCode))) {
    return GzipErrorBeginFailed;
  }

  if (Session->NextErrorSnapshotToken == 0) {
    return GzipErrorBeginFailed;
  }

  const std::size_t MessageBytes = std::strlen(Message);
  if (MessageBytes == std::numeric_limits<std::size_t>::max()) {
    return GzipErrorBeginOutOfMemory;
  }
  const std::size_t MessageLength = MessageBytes + 1;
  char* Snapshot = static_cast<char*>(std::malloc(MessageLength));
  if (!Snapshot) {
    return GzipErrorBeginOutOfMemory;
  }
  std::memcpy(Snapshot, Message, MessageLength);

  const uint64_t SnapshotToken = Session->NextErrorSnapshotToken;
  GuestGzipErrorQueryResult Result {
    .ErrorCode = ErrorCode,
    .Reserved = 0,
    .MessageLength = static_cast<uint64_t>(MessageLength),
    .SnapshotToken = SnapshotToken,
  };
  if (!FEXWasmWriteThunkResult(GuestQueryResult, &Result, sizeof(Result))) {
    std::free(Snapshot);
    return GzipErrorBeginFailed;
  }

  char* PreviousSnapshot = Session->ErrorSnapshot;
  Session->ErrorSnapshot = Snapshot;
  Session->ErrorSnapshotLength = static_cast<uint64_t>(MessageLength);
  Session->ErrorSnapshotToken = SnapshotToken;
  Session->NextErrorSnapshotToken = SnapshotToken == std::numeric_limits<uint64_t>::max()
    ? 0
    : SnapshotToken + 1;
  std::free(PreviousSnapshot);
  return GzipErrorBeginReady;
}

int GzipStreamErrorCopyResult(uint64_t GuestFile, uint64_t SnapshotToken,
                              uint64_t GuestMessage, uint64_t MessageLength) noexcept {
  if (GuestFile == 0) {
    return GzipErrorCopyFailed;
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return GzipErrorCopyFailed;
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return GzipErrorCopyFailed;
  }
  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return GzipErrorCopyFailed;
  }
  if (SnapshotToken == 0 || SnapshotToken != Session->ErrorSnapshotToken ||
      !Session->ErrorSnapshot) {
    return GzipErrorCopyStaleSnapshot;
  }
  if (MessageLength != Session->ErrorSnapshotLength) {
    return GzipErrorCopyFailed;
  }
  if (!FEXWasmWriteThunkResult(GuestMessage, Session->ErrorSnapshot,
                               static_cast<std::size_t>(Session->ErrorSnapshotLength))) {
    return GzipErrorCopyFailed;
  }
  return GzipErrorCopySucceeded;
}

uint64_t GzipStreamCloseResult(uint64_t GuestFile) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }

  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }

  gzFile HostFile = Session->HostFile;
  Session->HostFile = nullptr;
  Session->CloseCalled = true;
  UnregisterSession(Session.get());
  const int Status = ::gzclose(HostFile);
  Errno.Capture();
  return PackGzipCloseResult(Status, true);
}

namespace {
uint64_t GzipStreamCloseModeResult(uint64_t GuestFile, bool WriteMode) noexcept {
  PreserveErrno Errno;
  if (GuestFile == 0) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }

  uint64_t Token {};
  if (!ReadGuestToken(GuestFile, &Token)) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }
  GzipSessionReference Session = AcquireSession(GuestFile, Token);
  if (!Session) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }

  std::lock_guard Lock {Session->Mutex};
  if (!Session->Active || !Session->HostFile) {
    return PackGzipCloseResult(Z_STREAM_ERROR, false);
  }

  gzFile HostFile = Session->HostFile;
  const gz_statep State = GetHostState(HostFile);
  const bool Consumed = State->mode == (WriteMode ? GZ_WRITE : GZ_READ);
  if (Consumed) {
    Session->HostFile = nullptr;
    Session->CloseCalled = true;
    UnregisterSession(Session.get());
  }

  const int Status = WriteMode ? ::gzclose_w(HostFile) : ::gzclose_r(HostFile);
  Errno.Capture();
  return PackGzipCloseResult(Status, Consumed);
}
} // namespace

uint64_t GzipStreamCloseReadResult(uint64_t GuestFile) noexcept {
  return GzipStreamCloseModeResult(GuestFile, false);
}

uint64_t GzipStreamCloseWriteResult(uint64_t GuestFile) noexcept {
  return GzipStreamCloseModeResult(GuestFile, true);
}

} // namespace FEXWasm::LibZInternal
