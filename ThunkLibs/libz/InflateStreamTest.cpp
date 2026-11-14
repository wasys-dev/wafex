// SPDX-License-Identifier: MIT

#include "InflateStream.h"

#include <FEXWasm/ThunkArguments.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>
#include <zlib.h>

namespace {
constexpr uint64_t GuestMemoryBase = UINT64_C(0x10000);
constexpr std::size_t GuestMemorySize = 2 * 1024 * 1024;
std::array<uint8_t, GuestMemorySize> GuestMemory {};
std::mutex GuestMemoryMutex;

struct Fault {
  bool Active {};
  bool Write {};
  uint64_t Address {};
} LastFault;

struct DeniedRange {
  bool Active {};
  bool Write {};
  uint64_t Address {};
  uint64_t Size {};
} Denied;

bool RangeValid(uint64_t Address, std::size_t Size) {
  if (Address < GuestMemoryBase) {
    return false;
  }
  const uint64_t Offset = Address - GuestMemoryBase;
  return Offset <= GuestMemory.size() && Size <= GuestMemory.size() - static_cast<std::size_t>(Offset);
}

bool DeniedAccess(uint64_t Address, std::size_t Size, bool Write) {
  if (!Denied.Active || Denied.Write != Write || Size == 0) {
    return false;
  }
  if (Address > std::numeric_limits<uint64_t>::max() - Size) {
    return true;
  }
  const uint64_t End = Address + Size;
  const uint64_t DeniedEnd = Denied.Address + Denied.Size;
  return Address < DeniedEnd && Denied.Address < End;
}

uint8_t* GuestPointer(uint64_t Address) {
  return GuestMemory.data() + static_cast<std::size_t>(Address - GuestMemoryBase);
}

void StoreGuest(uint64_t Address, const void* Data, std::size_t Size) {
  std::memcpy(GuestPointer(Address), Data, Size);
}

template<typename T>
void StoreGuestObject(uint64_t Address, const T& Object) {
  StoreGuest(Address, &Object, sizeof(Object));
}

template<typename T>
T LoadGuestObject(uint64_t Address) {
  T Object {};
  std::memcpy(&Object, GuestPointer(Address), sizeof(Object));
  return Object;
}

int Fail(int Code, const char* Message) {
  std::fprintf(stderr, "inflate engine test %d: %s\n", Code, Message);
  return Code;
}

bool InitStream(uint64_t StreamAddress, int WindowBits = MAX_WBITS) {
  FEXWasm::LibZInternal::GuestZStream64 Stream {};
  StoreGuestObject(StreamAddress, Stream);
  constexpr uint64_t VersionAddress = GuestMemoryBase + 64;
  StoreGuest(VersionAddress, ZLIB_VERSION, sizeof(ZLIB_VERSION));
  return FEXWasm::LibZInternal::InflateStreamInit2(
           StreamAddress, WindowBits, VersionAddress, sizeof(Stream)) == Z_OK;
}

bool InitDeflateStream(uint64_t StreamAddress) {
  FEXWasm::LibZInternal::GuestZStream64 Stream {};
  StoreGuestObject(StreamAddress, Stream);
  constexpr uint64_t VersionAddress = GuestMemoryBase + 64;
  StoreGuest(VersionAddress, ZLIB_VERSION, sizeof(ZLIB_VERSION));
  return FEXWasm::LibZInternal::DeflateStreamInit2(
           StreamAddress, Z_BEST_COMPRESSION, Z_DEFLATED, MAX_WBITS, 8,
           Z_DEFAULT_STRATEGY, VersionAddress, sizeof(Stream)) == Z_OK;
}

bool DeflateAllInChunks(uint64_t StreamAddress, uint64_t InputAddress,
                        const std::vector<uint8_t>& Plain,
                        uint64_t OutputAddress, std::vector<uint8_t>* Compressed,
                        uint64_t InitialTotalIn = 0) {
  std::size_t Submitted {};
  std::size_t ProducedTotal {};
  std::size_t Calls {};
  while (Calls++ < 10000) {
    auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    if (Stream.AvailableIn == 0 && Submitted < Plain.size()) {
      const std::size_t Chunk = std::min<std::size_t>(17, Plain.size() - Submitted);
      Stream.NextIn = InputAddress + Submitted;
      Stream.AvailableIn = static_cast<uint32_t>(Chunk);
      Submitted += Chunk;
    }
    if (Stream.AvailableOut == 0) {
      const std::size_t Capacity = std::min<std::size_t>(29, Compressed->size() - ProducedTotal);
      if (Capacity == 0) {
        return false;
      }
      Stream.NextOut = OutputAddress + ProducedTotal;
      Stream.AvailableOut = static_cast<uint32_t>(Capacity);
    }
    StoreGuestObject(StreamAddress, Stream);

    const uint32_t InputBefore = Stream.AvailableIn;
    const uint32_t OutputBefore = Stream.AvailableOut;
    const int Flush = Submitted == Plain.size() ? Z_FINISH : Z_NO_FLUSH;
    const int Result = FEXWasm::LibZInternal::DeflateStreamRun(StreamAddress, Flush);
    const auto Updated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    if (Updated.AvailableIn > InputBefore || Updated.AvailableOut > OutputBefore) {
      return false;
    }
    const std::size_t Produced = OutputBefore - Updated.AvailableOut;
    ProducedTotal += Produced;
    if (ProducedTotal > Compressed->size()) {
      return false;
    }
    if (Result == Z_STREAM_END) {
      if (Updated.TotalIn != InitialTotalIn + Plain.size() || Updated.TotalOut != ProducedTotal) {
        return false;
      }
      for (std::size_t Index = 0; Index < ProducedTotal; ++Index) {
        (*Compressed)[Index] = GuestPointer(OutputAddress)[Index];
      }
      Compressed->resize(ProducedTotal);
      return true;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      return false;
    }
    if (InputBefore == Updated.AvailableIn && OutputBefore == Updated.AvailableOut &&
        Updated.AvailableIn != 0 && Updated.AvailableOut != 0) {
      return false;
    }
  }
  return false;
}

bool CheckDeflateFamilyAndReset(const std::vector<uint8_t>& Plain) {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0xB0000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0xC0000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0xD0000;
  constexpr std::size_t OutputCapacity = 16384;
  if (!InitDeflateStream(StreamAddress)) {
    return false;
  }
  StoreGuest(InputAddress, Plain.data(), Plain.size());

  const auto Initialized = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (Initialized.State == 0 || FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) != Z_STREAM_ERROR ||
      FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH) != Z_STREAM_ERROR ||
      LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress).State != Initialized.State) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress);
    return false;
  }

  std::vector<uint8_t> Compressed(OutputCapacity);
  if (!DeflateAllInChunks(StreamAddress, InputAddress, Plain, OutputAddress, &Compressed)) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress);
    return false;
  }

  const int Reset = FEXWasm::LibZInternal::DeflateStreamReset(StreamAddress);
  const auto ResetState = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (Reset != Z_OK || ResetState.State != Initialized.State || ResetState.TotalIn != 0 ||
      ResetState.TotalOut != 0 || ResetState.Adler != 1 || ResetState.DataType != Z_UNKNOWN ||
      ResetState.Message != 0) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress);
    return false;
  }

  std::fill(Compressed.begin(), Compressed.end(), 0);
  if (!DeflateAllInChunks(StreamAddress, InputAddress, Plain, OutputAddress, &Compressed)) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress);
    return false;
  }

  std::vector<uint8_t> Decoded(Plain.size());
  uLongf DecodedSize = Decoded.size();
  const bool RoundTrip = ::uncompress(Decoded.data(), &DecodedSize,
                                       Compressed.data(), Compressed.size()) == Z_OK &&
                         DecodedSize == Plain.size() && Decoded == Plain;
  const bool Ended = FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress) == Z_OK;
  const bool DoubleEndRejected = FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress) == Z_STREAM_ERROR;
  return RoundTrip && Ended && DoubleEndRejected;
}

bool InflateAllInChunks(uint64_t StreamAddress, uint64_t InputAddress, const std::vector<uint8_t>& Compressed,
                        uint64_t OutputAddress, std::vector<uint8_t>* Output,
                        std::size_t InputChunk, std::size_t OutputChunk) {
  std::size_t Submitted {};
  std::size_t ProducedTotal {};
  std::size_t Calls {};
  while (Calls++ < 10000) {
    auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    if (Stream.AvailableIn == 0 && Submitted < Compressed.size()) {
      const std::size_t Chunk = std::min(InputChunk, Compressed.size() - Submitted);
      Stream.NextIn = InputAddress + Submitted;
      Stream.AvailableIn = static_cast<uint32_t>(Chunk);
      Submitted += Chunk;
    }
    if (Stream.AvailableOut == 0) {
      const std::size_t Capacity = std::min(OutputChunk, Output->size() - ProducedTotal);
      if (Capacity == 0) {
        return false;
      }
      Stream.NextOut = OutputAddress + ProducedTotal;
      Stream.AvailableOut = static_cast<uint32_t>(Capacity);
    }
    StoreGuestObject(StreamAddress, Stream);

    const uint32_t InputBefore = Stream.AvailableIn;
    const uint32_t OutputBefore = Stream.AvailableOut;
    const int Result = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
    const auto Updated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    if (Updated.AvailableIn > InputBefore || Updated.AvailableOut > OutputBefore) {
      return false;
    }
    const std::size_t Produced = OutputBefore - Updated.AvailableOut;
    ProducedTotal += Produced;
    if (ProducedTotal > Output->size()) {
      return false;
    }
    if (Produced != 0) {
      std::memcpy(Output->data() + ProducedTotal - Produced,
                  GuestPointer(Updated.NextOut - Produced), Produced);
    }
    if (Result == Z_STREAM_END) {
      Output->resize(ProducedTotal);
      return true;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      return false;
    }
    if (InputBefore == Updated.AvailableIn && OutputBefore == Updated.AvailableOut &&
        Updated.AvailableIn != 0 && Updated.AvailableOut != 0) {
      return false;
    }
  }
  return false;
}

bool CheckChunkedInflate(const std::vector<uint8_t>& Plain, const std::vector<uint8_t>& Compressed) {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0x1000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x4000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0x10000;
  if (!InitStream(StreamAddress)) {
    return false;
  }
  StoreGuest(InputAddress, Compressed.data(), Compressed.size());
  std::vector<uint8_t> Output(Plain.size() + 64);
  if (!InflateAllInChunks(StreamAddress, InputAddress, Compressed, OutputAddress, &Output, 7, 19) ||
      Output.size() != Plain.size() || std::memcmp(Output.data(), Plain.data(), Plain.size()) != 0) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }
  const auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  const bool TotalsMatch = Stream.TotalIn == Compressed.size() && Stream.TotalOut == Plain.size();
  const bool Ended = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_OK;
  const bool DoubleEndRejected = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_STREAM_ERROR;
  return TotalsMatch && Ended && DoubleEndRejected;
}

bool CheckReadFaultDoesNotAdvance(const std::vector<uint8_t>& Plain,
                                  const std::vector<uint8_t>& Compressed) {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0x2000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x30000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0x40000;
  if (!InitStream(StreamAddress)) {
    return false;
  }
  StoreGuest(InputAddress, Compressed.data(), Compressed.size());
  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  Stream.NextIn = InputAddress;
  Stream.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Stream.NextOut = OutputAddress;
  Stream.AvailableOut = static_cast<uint32_t>(Plain.size() + 32);
  StoreGuestObject(StreamAddress, Stream);

  Denied = {true, false, InputAddress, Compressed.size()};
  LastFault = {};
  const int FaultResult = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
  const auto FaultedStream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (FaultResult != Z_DATA_ERROR || !LastFault.Active || LastFault.Write ||
      FaultedStream.TotalIn != 0 || FaultedStream.TotalOut != 0 || FaultedStream.AvailableIn != Compressed.size()) {
    Denied = {};
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  Denied = {};
  LastFault = {};
  const int Result = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
  const auto Updated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  const bool OutputMatches = Result == Z_STREAM_END && Updated.TotalOut == Plain.size() &&
    std::memcmp(GuestPointer(OutputAddress), Plain.data(), Plain.size()) == 0;
  const bool Ended = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_OK;
  return OutputMatches && Ended;
}

bool CheckWriteFaultPoisons(const std::vector<uint8_t>& Plain,
                            const std::vector<uint8_t>& Compressed) {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0x5000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x50000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0x60000;
  if (!InitStream(StreamAddress)) {
    return false;
  }
  StoreGuest(InputAddress, Compressed.data(), Compressed.size());
  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  Stream.NextIn = InputAddress;
  Stream.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Stream.NextOut = OutputAddress;
  Stream.AvailableOut = static_cast<uint32_t>(Plain.size() + 32);
  StoreGuestObject(StreamAddress, Stream);

  Denied = {true, true, OutputAddress, Plain.size() + 32};
  LastFault = {};
  const int FaultResult = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
  if (FaultResult != Z_DATA_ERROR || !LastFault.Active || !LastFault.Write) {
    Denied = {};
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  Denied = {};
  if (FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH) != Z_STREAM_ERROR) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }
  return FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_OK;
}

bool CheckMessageSnapshot() {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0x7000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x70000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0x71000;
  if (!InitStream(StreamAddress)) {
    return false;
  }
  const std::array<uint8_t, 4> InvalidData {0, 0, 0, 0};
  StoreGuest(InputAddress, InvalidData.data(), InvalidData.size());
  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  Stream.NextIn = InputAddress;
  Stream.AvailableIn = InvalidData.size();
  Stream.NextOut = OutputAddress;
  Stream.AvailableOut = 16;
  StoreGuestObject(StreamAddress, Stream);
  const int Result = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
  FEXWasm::LibZInternal::InflateMessageSnapshot Message {};
  const bool HasMessage = FEXWasm::LibZInternal::GetInflateStreamMessage(StreamAddress, &Message);
  const bool Ended = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_OK;
  return Result == Z_DATA_ERROR && HasMessage && Message.Length != 0 && Ended;
}

bool CheckEndRunRace(const std::vector<uint8_t>& Plain, const std::vector<uint8_t>& Compressed) {
  constexpr uint64_t StreamBase = GuestMemoryBase + 0xA000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x80000;
  constexpr uint64_t OutputBase = GuestMemoryBase + 0x90000;

  for (std::size_t Iteration = 0; Iteration < 32; ++Iteration) {
    const uint64_t StreamAddress = StreamBase + Iteration * 0x100;
    const uint64_t OutputAddress = OutputBase + Iteration * 0x1100;
    if (!InitStream(StreamAddress)) {
      return false;
    }
    StoreGuest(InputAddress, Compressed.data(), Compressed.size());
    auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    Stream.NextIn = InputAddress;
    Stream.AvailableIn = static_cast<uint32_t>(Compressed.size());
    Stream.NextOut = OutputAddress;
    Stream.AvailableOut = static_cast<uint32_t>(Plain.size() + 32);
    StoreGuestObject(StreamAddress, Stream);

    std::atomic<bool> Start {};
    int RunResult {Z_STREAM_ERROR};
    int EndResult {Z_STREAM_ERROR};
    std::thread Runner {[&] {
      while (!Start.load(std::memory_order_acquire)) {
      }
      RunResult = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
    }};
    std::thread Ender {[&] {
      while (!Start.load(std::memory_order_acquire)) {
      }
      EndResult = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    }};
    Start.store(true, std::memory_order_release);
    Runner.join();
    Ender.join();

    const bool RunResultValid = RunResult == Z_STREAM_ERROR || RunResult == Z_OK ||
                                RunResult == Z_BUF_ERROR || RunResult == Z_STREAM_END;
    if (EndResult != Z_OK || !RunResultValid ||
        FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH) != Z_STREAM_ERROR) {
      return false;
    }
  }
  return true;
}

bool CheckResetSemantics(const std::vector<uint8_t>& Plain,
                         const std::vector<uint8_t>& Compressed) {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0xB000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0xC0000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0xD0000;
  if (!InitStream(StreamAddress)) {
    return false;
  }
  StoreGuest(InputAddress, Compressed.data(), Compressed.size());

  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  const uint64_t StateToken = Stream.State;
  Stream.NextIn = InputAddress;
  Stream.AvailableIn = static_cast<uint32_t>(std::min<std::size_t>(Compressed.size(), 13));
  Stream.NextOut = OutputAddress;
  Stream.AvailableOut = 64;
  StoreGuestObject(StreamAddress, Stream);
  const int PartialResult = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
  Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if ((PartialResult != Z_OK && PartialResult != Z_BUF_ERROR) || Stream.TotalIn == 0 ||
      Stream.State != StateToken) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  Stream.DataType = 0x1234;
  Stream.Message = UINT64_C(0x12345678);
  StoreGuestObject(StreamAddress, Stream);
  const uint64_t ResetPacked = FEXWasm::LibZInternal::InflateStreamResetResult(StreamAddress);
  const int ResetResult = FEXWasm::LibZInternal::InflateResultStatus(ResetPacked);
  const auto ResetStream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (ResetResult != Z_OK || ResetStream.TotalIn != 0 || ResetStream.TotalOut != 0 ||
      ResetStream.State != StateToken || ResetStream.DataType != 0x1234 ||
      ResetStream.Adler != 1 || FEXWasm::LibZInternal::InflateResultMessageID(ResetPacked) !=
        FEXWasm::LibZInternal::InflateMessageNull) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  auto BeforeInvalid = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  BeforeInvalid.Message = UINT64_C(0x87654321);
  StoreGuestObject(StreamAddress, BeforeInvalid);
  const int InvalidReset = FEXWasm::LibZInternal::InflateStreamReset2(StreamAddress, 7);
  const auto AfterInvalid = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (InvalidReset != Z_STREAM_ERROR || AfterInvalid.Message != BeforeInvalid.Message ||
      AfterInvalid.TotalIn != BeforeInvalid.TotalIn || AfterInvalid.TotalOut != BeforeInvalid.TotalOut ||
      AfterInvalid.State != StateToken) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  const int GzipResetResult = FEXWasm::LibZInternal::InflateStreamReset2(StreamAddress, 31);
  auto GzipResetStream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (GzipResetResult != Z_OK || GzipResetStream.TotalIn != 0 || GzipResetStream.TotalOut != 0 ||
      GzipResetStream.State != StateToken || GzipResetStream.Adler != 0) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  const int Reset2Result = FEXWasm::LibZInternal::InflateStreamReset2(StreamAddress, 0);
  auto Reset2Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (Reset2Result != Z_OK || Reset2Stream.TotalIn != 0 || Reset2Stream.TotalOut != 0 ||
      Reset2Stream.State != StateToken || Reset2Stream.Adler != 1) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    return false;
  }

  Reset2Stream.NextIn = InputAddress;
  Reset2Stream.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Reset2Stream.NextOut = OutputAddress;
  Reset2Stream.AvailableOut = static_cast<uint32_t>(Plain.size());
  StoreGuestObject(StreamAddress, Reset2Stream);
  const int InflateResult = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_FINISH);
  const auto Inflated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  const bool OutputMatches = InflateResult == Z_STREAM_END && Inflated.TotalIn == Compressed.size() &&
    Inflated.TotalOut == Plain.size() &&
    std::memcmp(GuestPointer(OutputAddress), Plain.data(), Plain.size()) == 0;
  const bool Ended = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_OK;
  return OutputMatches && Ended;
}

bool CheckEndResetRace() {
  constexpr uint64_t StreamBase = GuestMemoryBase + 0xE000;
  for (std::size_t Iteration = 0; Iteration < 16; ++Iteration) {
    const uint64_t StreamAddress = StreamBase + Iteration * 0x100;
    if (!InitStream(StreamAddress)) {
      return false;
    }

    std::atomic<bool> Start {};
    int ResetResult {Z_STREAM_ERROR};
    int EndResult {Z_STREAM_ERROR};
    std::thread Resetter {[&] {
      while (!Start.load(std::memory_order_acquire)) {
      }
      ResetResult = FEXWasm::LibZInternal::InflateStreamReset(StreamAddress);
    }};
    std::thread Ender {[&] {
      while (!Start.load(std::memory_order_acquire)) {
      }
      EndResult = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    }};
    Start.store(true, std::memory_order_release);
    Resetter.join();
    Ender.join();

    if ((ResetResult != Z_OK && ResetResult != Z_STREAM_ERROR) || EndResult != Z_OK ||
        FEXWasm::LibZInternal::InflateStreamReset(StreamAddress) != Z_STREAM_ERROR) {
      return false;
    }
  }
  return true;
}

bool CheckAliasedBuffers(const std::vector<uint8_t>& Plain, const std::vector<uint8_t>& Compressed) {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0x8000;
  constexpr uint64_t OverlapAddress = GuestMemoryBase + 0x80000;
  const std::size_t Capacity = Plain.size() + 64;
  if (!InitStream(StreamAddress)) {
    return false;
  }
  StoreGuest(OverlapAddress, Compressed.data(), Compressed.size());
  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  Stream.NextIn = OverlapAddress;
  Stream.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Stream.NextOut = OverlapAddress;
  Stream.AvailableOut = static_cast<uint32_t>(Capacity);
  StoreGuestObject(StreamAddress, Stream);
  const int Result = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_FINISH);
  const auto Updated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);

  std::vector<uint8_t> NativeOverlap(Capacity);
  std::memcpy(NativeOverlap.data(), Compressed.data(), Compressed.size());
  z_stream Native {};
  const bool NativeInit = ::inflateInit(&Native) == Z_OK;
  Native.next_in = NativeOverlap.data();
  Native.avail_in = static_cast<uInt>(Compressed.size());
  Native.next_out = NativeOverlap.data();
  Native.avail_out = static_cast<uInt>(NativeOverlap.size());
  const int NativeResult = NativeInit ? ::inflate(&Native, Z_FINISH) : Z_STREAM_ERROR;
  const bool ResultMatches = Result == NativeResult && Updated.TotalIn == Native.total_in &&
    Updated.TotalOut == Native.total_out && Updated.AvailableIn == Native.avail_in &&
    Updated.AvailableOut == Native.avail_out &&
    std::memcmp(GuestPointer(OverlapAddress), NativeOverlap.data(), NativeOverlap.size()) == 0;
  if (NativeInit) {
    (void)::inflateEnd(&Native);
  }
  const bool Ended = FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) == Z_OK;
  (void)Plain;
  return ResultMatches && Ended;
}

bool InflateAfterDictionaryRequest(uint64_t StreamAddress, uint64_t InputAddress,
                                   const std::vector<uint8_t>& Compressed,
                                   uint64_t OutputAddress, std::vector<uint8_t>* Output) {
  // The caller pre-submits the complete stream before the first NEED_DICT.
  std::size_t Submitted = Compressed.size();
  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  std::size_t ProducedTotal = static_cast<std::size_t>(Stream.TotalOut);
  std::size_t Calls {};
  while (Calls++ < 10000) {
    Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    if (Stream.AvailableIn == 0 && Submitted < Compressed.size()) {
      const std::size_t Chunk = std::min<std::size_t>(7, Compressed.size() - Submitted);
      Stream.NextIn = InputAddress + Submitted;
      Stream.AvailableIn = static_cast<uint32_t>(Chunk);
      Submitted += Chunk;
    }
    if (Stream.AvailableOut == 0) {
      const std::size_t Capacity = std::min<std::size_t>(13, Output->size() - ProducedTotal);
      if (Capacity == 0) {
        return false;
      }
      Stream.NextOut = OutputAddress + ProducedTotal;
      Stream.AvailableOut = static_cast<uint32_t>(Capacity);
    }
    StoreGuestObject(StreamAddress, Stream);

    const uint32_t OutputBefore = Stream.AvailableOut;
    const int Result = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_NO_FLUSH);
    const auto Updated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
    if (Updated.AvailableOut > OutputBefore) {
      return false;
    }
    const std::size_t Produced = OutputBefore - Updated.AvailableOut;
    if (Produced > Output->size() - ProducedTotal) {
      return false;
    }
    if (Produced != 0) {
      std::memcpy(Output->data() + ProducedTotal,
                  GuestPointer(Updated.NextOut - Produced), Produced);
      ProducedTotal += Produced;
    }
    if (Result == Z_STREAM_END) {
      Output->resize(ProducedTotal);
      // zlib's total_in intentionally excludes the six-byte zlib dictionary
      // header on the pinned path, so input exhaustion is checked separately.
      return Submitted == Compressed.size() && Updated.AvailableIn == 0 &&
             Updated.TotalOut == ProducedTotal;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      return false;
    }
    if (Updated.AvailableIn != 0 && Updated.AvailableOut != 0 && Produced == 0) {
      return false;
    }
  }
  return false;
}

bool CheckPresetDictionary() {
  auto DictionaryFailure = [](int Stage) {
    std::fprintf(stderr, "preset dictionary stage %d failed\n", Stage);
    return false;
  };
  constexpr uint64_t DeflateStreamAddress = GuestMemoryBase + 0x11000;
  constexpr uint64_t InflateStreamAddress = GuestMemoryBase + 0x12000;
  constexpr uint64_t DictionaryAddress = GuestMemoryBase + 0x30000;
  constexpr uint64_t WrongDictionaryAddress = GuestMemoryBase + 0x31000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x40000;
  constexpr uint64_t CompressedAddress = GuestMemoryBase + 0x50000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0x70000;
  constexpr uint64_t DictionaryOutputAddress = GuestMemoryBase + 0x80000;
  constexpr uint64_t DictionaryLengthAddress = GuestMemoryBase + 0x81000;

  std::vector<uint8_t> Dictionary(1024);
  for (std::size_t Index = 0; Index < Dictionary.size(); ++Index) {
    Dictionary[Index] = static_cast<uint8_t>((Index * 31 + (Index >> 2)) & 0xff);
  }
  std::vector<uint8_t> Plain(3072);
  for (std::size_t Index = 0; Index < Plain.size(); ++Index) {
    Plain[Index] = Dictionary[(Index * 7 + 19) % Dictionary.size()];
  }
  Plain.insert(Plain.end(), {0x00, 0xff, 0x52, 0x44, 0x00, 0x7e, 0x18, 0x99});
  std::vector<uint8_t> WrongDictionary = Dictionary;
  WrongDictionary[17] ^= 0x80;
  StoreGuest(DictionaryAddress, Dictionary.data(), Dictionary.size());
  StoreGuest(WrongDictionaryAddress, WrongDictionary.data(), WrongDictionary.size());
  StoreGuest(InputAddress, Plain.data(), Plain.size());

  if (!InitDeflateStream(DeflateStreamAddress)) {
    return DictionaryFailure(1);
  }
  auto Deflater = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(DeflateStreamAddress);
  Deflater.NextIn = InputAddress + Plain.size() + 16;
  Deflater.AvailableIn = 29;
  StoreGuestObject(DeflateStreamAddress, Deflater);
  const uLong DictionaryAdler = ::adler32(1L, Dictionary.data(), Dictionary.size());

  // zlib writes wrapped Adler before changing the active dictionary. If the
  // guest Adler field is unwritable, the failed operation must leave the
  // internal deflate window untouched so the caller can retry.
  Denied = {true, true, DeflateStreamAddress + offsetof(
    FEXWasm::LibZInternal::GuestZStream64, Adler), sizeof(uint64_t)};
  LastFault = {};
  const int AdlerWriteFault = FEXWasm::LibZInternal::DeflateStreamSetDictionary(
    DeflateStreamAddress, DictionaryAddress, static_cast<uint32_t>(Dictionary.size()));
  Denied = {};
  const uint32_t EmptyDeflateDictionaryLength = UINT32_C(0xffffffff);
  StoreGuest(DictionaryLengthAddress, &EmptyDeflateDictionaryLength,
              sizeof(EmptyDeflateDictionaryLength));
  const int EmptyDeflateDictionary = FEXWasm::LibZInternal::DeflateStreamGetDictionary(
    DeflateStreamAddress, 0, DictionaryLengthAddress);
  if (AdlerWriteFault != Z_STREAM_ERROR || !LastFault.Active || !LastFault.Write ||
      LastFault.Address != DeflateStreamAddress + offsetof(
        FEXWasm::LibZInternal::GuestZStream64, Adler) ||
      EmptyDeflateDictionary != Z_OK ||
      LoadGuestObject<uint32_t>(DictionaryLengthAddress) != 0) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
    return DictionaryFailure(2);
  }

  if (FEXWasm::LibZInternal::DeflateStreamSetDictionary(
        DeflateStreamAddress, DictionaryAddress, static_cast<uint32_t>(Dictionary.size())) != Z_OK) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
    return DictionaryFailure(3);
  }
  Deflater = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(DeflateStreamAddress);
  if (Deflater.TotalIn != Dictionary.size() || Deflater.Adler != DictionaryAdler ||
      Deflater.NextIn != InputAddress + Plain.size() + 16 || Deflater.AvailableIn != 29) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
    return DictionaryFailure(4);
  }

  // zlib copies dictionary bytes before writing the optional length. When
  // those guest outputs alias, the four-byte length therefore overwrites the
  // first four dictionary bytes, while the rest stays intact.
  const uint32_t DeflateLengthSentinel = UINT32_C(0xdeadbeef);
  StoreGuest(DictionaryOutputAddress, Dictionary.data(), Dictionary.size());
  StoreGuest(DictionaryOutputAddress, &DeflateLengthSentinel, sizeof(DeflateLengthSentinel));
  if (FEXWasm::LibZInternal::DeflateStreamGetDictionary(
        DeflateStreamAddress, DictionaryOutputAddress, DictionaryOutputAddress) != Z_OK) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
    return DictionaryFailure(5);
  }
  const uint32_t DeflateLength = LoadGuestObject<uint32_t>(DictionaryOutputAddress);
  if (DeflateLength != Dictionary.size() ||
      std::memcmp(GuestPointer(DictionaryOutputAddress) + sizeof(DeflateLength),
                  Dictionary.data() + sizeof(DeflateLength),
                  Dictionary.size() - sizeof(DeflateLength)) != 0) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
    return DictionaryFailure(6);
  }

  Deflater.NextIn = InputAddress;
  Deflater.AvailableIn = 0;
  Deflater.NextOut = 0;
  Deflater.AvailableOut = 0;
  StoreGuestObject(DeflateStreamAddress, Deflater);
  std::vector<uint8_t> Compressed(8192);
  if (!DeflateAllInChunks(DeflateStreamAddress, InputAddress, Plain,
                          CompressedAddress, &Compressed, Dictionary.size())) {
    (void)FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
    return DictionaryFailure(7);
  }
  const int DeflateEnd = FEXWasm::LibZInternal::DeflateStreamEnd(DeflateStreamAddress);
  if (DeflateEnd != Z_OK) {
    return DictionaryFailure(8);
  }

  if (!InitStream(InflateStreamAddress)) {
    return DictionaryFailure(9);
  }
  StoreGuest(CompressedAddress, Compressed.data(), Compressed.size());
  auto Inflater = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(InflateStreamAddress);
  Inflater.NextIn = CompressedAddress;
  Inflater.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Inflater.NextOut = OutputAddress;
  Inflater.AvailableOut = static_cast<uint32_t>(Plain.size());
  StoreGuestObject(InflateStreamAddress, Inflater);
  const int NeedDictionary = FEXWasm::LibZInternal::InflateStreamRun(
    InflateStreamAddress, Z_NO_FLUSH);
  Inflater = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(InflateStreamAddress);
  if (NeedDictionary != Z_NEED_DICT || Inflater.Adler != DictionaryAdler ||
      Inflater.TotalOut != 0) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(10);
  }

  if (FEXWasm::LibZInternal::InflateStreamSetDictionary(
        InflateStreamAddress, WrongDictionaryAddress,
        static_cast<uint32_t>(WrongDictionary.size())) != Z_DATA_ERROR) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(11);
  }
  if (FEXWasm::LibZInternal::InflateStreamSetDictionary(
        InflateStreamAddress, DictionaryAddress,
        static_cast<uint32_t>(Dictionary.size())) != Z_OK) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(12);
  }

  std::memset(GuestPointer(DictionaryOutputAddress), 0, Dictionary.size());
  const uint32_t InflateLengthSentinel = UINT32_C(0x13572468);
  StoreGuest(DictionaryOutputAddress, &InflateLengthSentinel, sizeof(InflateLengthSentinel));
  if (FEXWasm::LibZInternal::InflateStreamGetDictionary(
        InflateStreamAddress, DictionaryOutputAddress, DictionaryOutputAddress) != Z_OK) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(13);
  }
  const uint32_t InflateLength = LoadGuestObject<uint32_t>(DictionaryOutputAddress);
  if (InflateLength != Dictionary.size() ||
      std::memcmp(GuestPointer(DictionaryOutputAddress) + sizeof(InflateLength),
                  Dictionary.data() + sizeof(InflateLength),
                  Dictionary.size() - sizeof(InflateLength)) != 0) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(14);
  }

  std::vector<uint8_t> Output(Plain.size() + 64);
  const bool InflateFinished = InflateAfterDictionaryRequest(InflateStreamAddress, CompressedAddress,
                                                              Compressed, OutputAddress, &Output);
  if (!InflateFinished || Output != Plain) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(15);
  }

  if (FEXWasm::LibZInternal::InflateStreamReset(InflateStreamAddress) != Z_OK) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(16);
  }
  uint32_t ResetDictionaryLength = UINT32_C(0xffffffff);
  if (FEXWasm::LibZInternal::InflateStreamGetDictionary(
        InflateStreamAddress, 0, DictionaryLengthAddress) != Z_OK) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(17);
  }
  ResetDictionaryLength = LoadGuestObject<uint32_t>(DictionaryLengthAddress);
  if (ResetDictionaryLength != 0) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(18);
  }

  Inflater = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(InflateStreamAddress);
  Inflater.NextIn = CompressedAddress;
  Inflater.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Inflater.NextOut = OutputAddress;
  Inflater.AvailableOut = static_cast<uint32_t>(Plain.size());
  StoreGuestObject(InflateStreamAddress, Inflater);
  if (FEXWasm::LibZInternal::InflateStreamRun(InflateStreamAddress, Z_NO_FLUSH) != Z_NEED_DICT ||
      FEXWasm::LibZInternal::InflateStreamSetDictionary(
        InflateStreamAddress, DictionaryAddress, static_cast<uint32_t>(Dictionary.size())) != Z_OK) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress);
    return DictionaryFailure(19);
  }
  Output.assign(Plain.size() + 64, 0);
  const bool Replayed = InflateAfterDictionaryRequest(InflateStreamAddress, CompressedAddress,
                                                       Compressed, OutputAddress, &Output) && Output == Plain;
  const bool InflaterEnded = FEXWasm::LibZInternal::InflateStreamEnd(InflateStreamAddress) == Z_OK;
  return Replayed && InflaterEnded;
}

bool CheckCrossTranslationUnitRegistry() {
  constexpr uint64_t StreamAddress = GuestMemoryBase + 0x13000;
  constexpr uint64_t InputAddress = GuestMemoryBase + 0x90000;
  constexpr uint64_t OutputAddress = GuestMemoryBase + 0xA0000;
  std::vector<uint8_t> Plain(256);
  for (std::size_t Index = 0; Index < Plain.size(); ++Index) {
    Plain[Index] = static_cast<uint8_t>((Index * 37 + 11) & 0xff);
  }
  uLongf CompressedSize = compressBound(Plain.size());
  std::vector<uint8_t> Compressed(CompressedSize);
  if (::compress2(Compressed.data(), &CompressedSize, Plain.data(), Plain.size(), Z_BEST_COMPRESSION) != Z_OK) {
    return false;
  }
  Compressed.resize(CompressedSize);
  if (!InitStream(StreamAddress)) {
    return false;
  }

  const auto Initialized = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  const int CompetingDeflateInit = FEXWasm::LibZInternal::DeflateStreamInit2(
    StreamAddress, Z_BEST_COMPRESSION, Z_DEFLATED, MAX_WBITS, 8,
    Z_DEFAULT_STRATEGY, GuestMemoryBase + 64, sizeof(Initialized));
  const auto AfterRejectedInit = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  if (CompetingDeflateInit != Z_STREAM_ERROR || AfterRejectedInit.State != Initialized.State) {
    (void)FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress);
    if (CompetingDeflateInit == Z_OK) {
      (void)FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress);
    }
    return false;
  }

  StoreGuest(InputAddress, Compressed.data(), Compressed.size());
  auto Stream = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  Stream.NextIn = InputAddress;
  Stream.AvailableIn = static_cast<uint32_t>(Compressed.size());
  Stream.NextOut = OutputAddress;
  Stream.AvailableOut = static_cast<uint32_t>(Plain.size());
  StoreGuestObject(StreamAddress, Stream);
  const int InflateResult = FEXWasm::LibZInternal::InflateStreamRun(StreamAddress, Z_FINISH);
  const auto Inflated = LoadGuestObject<FEXWasm::LibZInternal::GuestZStream64>(StreamAddress);
  const bool StillInflates = InflateResult == Z_STREAM_END && Inflated.TotalOut == Plain.size() &&
    std::memcmp(GuestPointer(OutputAddress), Plain.data(), Plain.size()) == 0;
  if (FEXWasm::LibZInternal::InflateStreamEnd(StreamAddress) != Z_OK || !StillInflates) {
    return false;
  }

  // The registry slot is released by inflateEnd, so the same public address
  // can now begin a deflate session.
  return InitDeflateStream(StreamAddress) &&
         FEXWasm::LibZInternal::DeflateStreamEnd(StreamAddress) == Z_OK;
}
} // namespace

extern "C" bool FEXWasmReadThunkArguments(void* Local, uint64_t GuestAddress, std::size_t Size) noexcept {
  std::lock_guard Lock {GuestMemoryMutex};
  if (!RangeValid(GuestAddress, Size) || DeniedAccess(GuestAddress, Size, false)) {
    LastFault = {true, false, GuestAddress};
    return false;
  }
  if (Size != 0) {
    std::memcpy(Local, GuestPointer(GuestAddress), Size);
  }
  return true;
}

extern "C" bool FEXWasmWriteThunkResult(uint64_t GuestAddress, const void* Local, std::size_t Size) noexcept {
  std::lock_guard Lock {GuestMemoryMutex};
  if (!RangeValid(GuestAddress, Size) || DeniedAccess(GuestAddress, Size, true)) {
    LastFault = {true, true, GuestAddress};
    return false;
  }
  if (Size != 0) {
    std::memcpy(GuestPointer(GuestAddress), Local, Size);
  }
  return true;
}

int main() {
  std::vector<uint8_t> Plain(4096);
  for (std::size_t Index = 0; Index < Plain.size(); ++Index) {
    Plain[Index] = static_cast<uint8_t>((Index * 23 + (Index >> 3)) & 0xff);
  }

  uLongf CompressedSize = compressBound(Plain.size());
  std::vector<uint8_t> Compressed(CompressedSize);
  if (::compress2(Compressed.data(), &CompressedSize, Plain.data(), Plain.size(), Z_BEST_COMPRESSION) != Z_OK) {
    return Fail(1, "pinned zlib could not prepare the test stream");
  }
  Compressed.resize(CompressedSize);

  if (!CheckChunkedInflate(Plain, Compressed)) {
    return Fail(2, "multi-call chunked inflate or end lifecycle failed");
  }
  if (!CheckReadFaultDoesNotAdvance(Plain, Compressed)) {
    return Fail(3, "guest input fault advanced the inflate session");
  }
  if (!CheckWriteFaultPoisons(Plain, Compressed)) {
    return Fail(4, "guest output fault did not poison/clean up the progressed stream");
  }
  if (!CheckMessageSnapshot()) {
    return Fail(5, "inflate diagnostic text was not retained as owned data");
  }
  if (!CheckEndRunRace(Plain, Compressed)) {
    return Fail(6, "inflateEnd raced with inflate without serializing session destruction");
  }
  if (!CheckResetSemantics(Plain, Compressed)) {
    return Fail(8, "inflateReset/inflateReset2 changed the stream handle or reset semantics");
  }
  if (!CheckEndResetRace()) {
    return Fail(9, "inflateReset raced with inflateEnd without invalidating stale handles");
  }
  if (!CheckAliasedBuffers(Plain, Compressed)) {
    return Fail(7, "overlapping input/output staging changed zlib behavior");
  }
  if (!CheckDeflateFamilyAndReset(Plain)) {
    return Fail(10, "shared inflate/deflate session family, reset, or roundtrip failed");
  }
  if (!CheckPresetDictionary()) {
    return Fail(11, "preset dictionary checksum, retry, getter ordering, reset, or stream continuation failed");
  }
  if (!CheckCrossTranslationUnitRegistry()) {
    return Fail(12, "inflate/deflate session registry was not shared across translation units");
  }

  std::puts("LIBZ_STREAM_ENGINE_OK");
  return 0;
}
