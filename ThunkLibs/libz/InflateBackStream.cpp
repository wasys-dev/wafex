// SPDX-License-Identifier: MIT
#include "InflateBackPackets.h"
#include "StreamRegistry.h"

#include <FEXWasm/CallbackPacket.h>
#include <FEXWasm/ThunkArguments.h>

#include <memory>

#if defined(FEXWASM_LIBZ_LOCAL_STREAM_ENGINE)
#define FEXWASM_LIBZ_BACK_INTERNAL static
#else
#define FEXWASM_LIBZ_BACK_INTERNAL [[gnu::visibility("hidden")]]
#endif

namespace FEXWasm::LibZInternal {
namespace {

constexpr uint64_t BackStreamError = PackInflateResult(Z_STREAM_ERROR, InflateMessagePreserve);

template<typename T>
bool ReadBackField(uint64_t Stream, std::size_t Member, T& Value) noexcept {
  const uint64_t Address = Member <= UINT64_MAX - Stream ? Stream + Member : UINT64_MAX;
  return FEXWasmReadThunkArguments(&Value, Address, sizeof(Value));
}

template<typename T>
bool WriteBackField(uint64_t Stream, std::size_t Member, const T& Value) noexcept {
  const uint64_t Address = Member <= UINT64_MAX - Stream ? Stream + Member : UINT64_MAX;
  return FEXWasmWriteThunkResult(Address, &Value, sizeof(Value));
}

SessionReference AcquireBackSession(uint64_t Stream) noexcept {
  uint64_t Token {};
  if (!Stream || !ReadBackField(Stream, offsetof(GuestZStream64, State), Token) || !Token) {
    return {};
  }
  return AcquireSession(Stream, Token, StreamFamily::InflateBack);
}

// An I/O callback can synchronously enter another thunk. Refuse reentry into
// this stream without attempting to lock a mutex it already owns.
class BackOperation final {
public:
  explicit BackOperation(StreamSession& Session) noexcept
    : Busy {Session.BackBusy}
    , Acquired {!Busy.test_and_set(std::memory_order_acquire)} {}
  ~BackOperation() {
    if (Acquired) {
      Busy.clear(std::memory_order_release);
    }
  }
  BackOperation(const BackOperation&) = delete;
  BackOperation& operator=(const BackOperation&) = delete;
  explicit operator bool() const noexcept { return Acquired; }

private:
  std::atomic_flag& Busy;
  bool Acquired;
};

struct FreeBackInput {
  void operator()(Bytef* Bytes) const noexcept { std::free(Bytes); }
};

struct BackCallbacks {
  StreamSession& Session;
  uint64_t InputTarget;
  uint64_t InputDescriptor;
  uint64_t OutputTarget;
  uint64_t OutputDescriptor;
  uint64_t InputUnpacker;
  uint64_t OutputUnpacker;
  std::unique_ptr<Bytef, FreeBackInput> Input;
  uint64_t GuestInput {};
  unsigned InputSize {};
  unsigned InputCapacity {};
  int BridgeError {Z_OK};
};

bool LoadBackInput(BackCallbacks& Run, uint64_t GuestAddress, unsigned Length) noexcept {
  if (GuestAddress == 0 || static_cast<uint64_t>(Length) > UINT64_MAX - GuestAddress) {
    Run.BridgeError = Z_BUF_ERROR;
    return false;
  }
  // zlib has consumed the previous chunk before it requests another. The
  // sole surviving snapshot is also the origin for returned unused input.
  if (Length > Run.InputCapacity) {
    auto* Storage = static_cast<Bytef*>(std::malloc(Length));
    if (!Storage) {
      Run.BridgeError = Z_MEM_ERROR;
      return false;
    }
    Run.Input.reset(Storage);
    Run.InputCapacity = Length;
  }
  if (!FEXWasmReadThunkArguments(Run.Input.get(), GuestAddress, Length)) {
    Run.BridgeError = Z_BUF_ERROR;
    return false;
  }
  Run.GuestInput = GuestAddress;
  Run.InputSize = Length;
  return true;
}

unsigned BackInput(void* Descriptor, z_const unsigned char** Input) {
  auto& Run = *static_cast<BackCallbacks*>(Descriptor);
  if (Run.BridgeError != Z_OK) {
    return 0;
  }
  BackInputPacket Packet {Run.InputDescriptor, 0, 0, 0};
  if (!FEXWasmInvokeGuestCallbackPacket64(Run.InputUnpacker, Run.InputTarget, &Packet, sizeof(Packet), alignof(BackInputPacket))) {
    Run.BridgeError = Z_BUF_ERROR;
    return 0;
  }
  if (!Packet.Length || !LoadBackInput(Run, Packet.Address, Packet.Length)) {
    return 0;
  }
  *Input = Run.Input.get();
  return Packet.Length;
}

int BackOutput(void* Descriptor, Bytef* Data, unsigned Length) {
  auto& Run = *static_cast<BackCallbacks*>(Descriptor);
  if (Run.BridgeError != Z_OK) {
    return 1;
  }
  if (Data != Run.Session.BackWindow || Length > Run.Session.BackWindowSize ||
      !FEXWasmWriteThunkResult(Run.Session.GuestBackWindow, Data, Length)) {
    Run.BridgeError = Z_BUF_ERROR;
    return 1;
  }
  BackOutputPacket Packet {Run.OutputDescriptor, Run.Session.GuestBackWindow, Length, 0};
  if (!FEXWasmInvokeGuestCallbackPacket64(Run.OutputUnpacker, Run.OutputTarget, &Packet, sizeof(Packet), alignof(BackOutputPacket))) {
    Run.BridgeError = Z_BUF_ERROR;
    return 1;
  }
  return Packet.Result;
}

int EndBackNative(StreamSession& Session) noexcept {
  Session.EndCalled = true;
  return ::inflateBackEnd(&Session.Stream);
}

} // namespace

FEXWASM_LIBZ_BACK_INTERNAL uint64_t InflateBackInitResult(
  uint64_t Stream, int WindowBits, uint64_t Window, uint64_t Version, int StreamSize,
  uint64_t DefaultAllocate, uint64_t DefaultFree, uint64_t AllocateUnpacker, uint64_t FreeUnpacker) noexcept {
  Bytef Major {};
  if (!Version || !FEXWasmReadThunkArguments(&Major, Version, 1) || Major != ZLIB_VERSION[0] ||
      StreamSize != static_cast<int>(sizeof(GuestZStream64))) {
    return PackInflateResult(Z_VERSION_ERROR, InflateMessagePreserve);
  }
  if (!Stream || !Window || WindowBits < 8 || WindowBits > 15) {
    return BackStreamError;
  }

  SessionReference Session {AllocateSession(Stream, StreamFamily::InflateBack)};
  if (!Session) {
    return PackInflateResult(Z_MEM_ERROR, InflateMessageNull);
  }
  if (!InsertInitializingSession(Session.get())) {
    return BackStreamError;
  }
  const auto Fail = [&](int Code) {
    if (Session->Initialized) {
      (void)EndBackNative(*Session);
    }
    UnregisterSession(Session.get());
    return PackInflateResult(Code, InflateMessageNull);
  };

  const uint64_t Null {};
  uint64_t Allocate {};
  uint64_t Free {};
  uint64_t Opaque {};
  uint64_t StateAddress {};
  if (!WriteBackField(Stream, offsetof(GuestZStream64, Message), Null) ||
      !FEXWasmValidateThunkResultRange(Stream, offsetof(GuestZStream64, State), sizeof(Session->Token), &StateAddress) ||
      !ReadBackField(Stream, offsetof(GuestZStream64, Allocate), Allocate)) {
    return Fail(Z_STREAM_ERROR);
  }
  if (Allocate == 0) {
    Allocate = DefaultAllocate;
    if (!WriteBackField(Stream, offsetof(GuestZStream64, Allocate), Allocate) ||
        !WriteBackField(Stream, offsetof(GuestZStream64, Opaque), Null)) {
      return Fail(Z_STREAM_ERROR);
    }
  } else if (!ReadBackField(Stream, offsetof(GuestZStream64, Opaque), Opaque)) {
    return Fail(Z_STREAM_ERROR);
  }
  if (!ReadBackField(Stream, offsetof(GuestZStream64, Free), Free)) {
    return Fail(Z_STREAM_ERROR);
  }
  if (Free == 0) {
    Free = DefaultFree;
    if (!WriteBackField(Stream, offsetof(GuestZStream64, Free), Free)) {
      return Fail(Z_STREAM_ERROR);
    }
  }
  if (!ConfigureGuestStreamAllocator(*Session, Allocate, Free, DefaultAllocate, DefaultFree, Opaque,
                                     AllocateUnpacker, FreeUnpacker)) {
    return Fail(Z_MEM_ERROR);
  }

  Session->BackWindowSize = 1u << WindowBits;
  Session->GuestBackWindow = Window;
  Session->BackWindow = static_cast<Bytef*>(std::malloc(Session->BackWindowSize));
  if (!Session->BackWindow) {
    return Fail(Z_MEM_ERROR);
  }
  const int Result = ::inflateBackInit_(&Session->Stream, WindowBits, Session->BackWindow,
                                        ZLIB_VERSION, sizeof(z_stream));
  if (Result != Z_OK) {
    return Fail(Result);
  }
  Session->Initialized = true;
  if (!AssignSessionToken(Session.get()) ||
      !FEXWasmWriteThunkResult(StateAddress, &Session->Token, sizeof(Session->Token)) ||
      !ActivateSession(Session.get())) {
    return Fail(Z_STREAM_ERROR);
  }
  return PackInflateResult(Z_OK, InflateMessageNull);
}

FEXWASM_LIBZ_BACK_INTERNAL uint64_t InflateBackRunResult(
  uint64_t Stream, uint64_t In, uint64_t InDesc, uint64_t Out, uint64_t OutDesc,
  uint64_t InputUnpacker, uint64_t OutputUnpacker) noexcept {
  auto Session = AcquireBackSession(Stream);
  if (!Session || !In || !Out || !InputUnpacker || !OutputUnpacker) {
    return BackStreamError;
  }
  const BackOperation Operation {*Session};
  if (!Operation || Session->EndCalled) {
    return BackStreamError;
  }

  uint64_t Next {};
  unsigned Available {};
  if (!ReadBackField(Stream, offsetof(GuestZStream64, NextIn), Next) ||
      !ReadBackField(Stream, offsetof(GuestZStream64, AvailableIn), Available)) {
    return BackStreamError;
  }
  BackCallbacks Run {*Session, In, InDesc, Out, OutDesc, InputUnpacker, OutputUnpacker, {}};
  if (Next && Available && !LoadBackInput(Run, Next, Available)) {
    return PackInflateResult(Run.BridgeError, InflateMessageNull);
  }
  auto& Host = Session->Stream;
  Host.next_in = Run.Input.get();
  Host.avail_in = Run.InputSize;
  const int Result = ::inflateBack(&Host, BackInput, &Run, BackOutput, &Run);
  const bool HasInput = Host.next_in != nullptr;
  const unsigned Left = Host.avail_in;
  const Bytef* const InputPosition = Host.next_in;
  Host.next_in = nullptr;
  Host.next_out = nullptr;
  const uint32_t Message = CaptureInflateStreamMessage(*Session);

  uint64_t GuestNext {};
  if (HasInput) {
    if (!Run.Input || Left > Run.InputSize || InputPosition != Run.Input.get() + (Run.InputSize - Left) ||
        Run.InputSize - Left > UINT64_MAX - Run.GuestInput) {
      return BackStreamError;
    }
    GuestNext = Run.GuestInput + (Run.InputSize - Left);
  }
  if (!WriteBackField(Stream, offsetof(GuestZStream64, NextIn), GuestNext) ||
      !WriteBackField(Stream, offsetof(GuestZStream64, AvailableIn), Left)) {
    return PackInflateResult(Z_STREAM_ERROR, Message);
  }
  return PackInflateResult(Run.BridgeError != Z_OK ? Run.BridgeError : Result, Message);
}

FEXWASM_LIBZ_BACK_INTERNAL uint64_t InflateBackEndResult(uint64_t Stream) noexcept {
  auto Session = AcquireBackSession(Stream);
  if (!Session) {
    return BackStreamError;
  }
  const BackOperation Operation {*Session};
  uint64_t Free {};
  if (!Operation || Session->EndCalled || !ReadBackField(Stream, offsetof(GuestZStream64, Free), Free) ||
      Free != Session->GuestDefaultFree) {
    return BackStreamError;
  }
  const int Result = EndBackNative(*Session);
  const uint64_t Null {};
  const bool Published = WriteBackField(Stream, offsetof(GuestZStream64, State), Null);
  UnregisterSession(Session.get());
  return PackInflateResult(Published ? Result : Z_STREAM_ERROR, InflateMessagePreserve);
}

} // namespace FEXWasm::LibZInternal

#undef FEXWASM_LIBZ_BACK_INTERNAL
