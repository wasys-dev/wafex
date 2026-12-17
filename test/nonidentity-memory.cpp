// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Interface/Core/Helpers/InstructionFetch.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/PassManager.h"
#include "Common/JitSymbols.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <unistd.h>

namespace {
constexpr uint64_t GuestBase = 0x4000000000ULL;
constexpr uint64_t GuestPageSize = 4096;
constexpr uint32_t AllProtection = FEXCore::CPU::WasmGuestAddressSpace::Read |
                                  FEXCore::CPU::WasmGuestAddressSpace::Write |
                                  FEXCore::CPU::WasmGuestAddressSpace::Execute;

// Deliberately leave a backing gap between guest-adjacent pages. This makes
// every cross-page test exercise the real guest-to-host span translation.
alignas(64) std::array<uint8_t, GuestPageSize * 3> Backing {};
alignas(FEXCore::Core::InternalThreadState) std::array<std::byte, sizeof(FEXCore::Core::InternalThreadState)> ThreadStorage {};

void Print(const char* Text, size_t Length) {
  (void)::write(STDOUT_FILENO, Text, Length);
}

void PrintHex(const char* Prefix, uint64_t Value) {
  static constexpr char Hex[] = "0123456789abcdef";
  char Buffer[32] {};
  size_t Length = std::strlen(Prefix);
  std::memcpy(Buffer, Prefix, Length);
  Buffer[Length++] = '0';
  Buffer[Length++] = 'x';
  bool Started = false;
  for (int Shift = 60; Shift >= 0; Shift -= 4) {
    const uint8_t Digit = static_cast<uint8_t>((Value >> Shift) & 0xf);
    if (Digit != 0 || Started || Shift == 0) {
      Buffer[Length++] = Hex[Digit];
      Started = true;
    }
  }
  Buffer[Length++] = '\n';
  (void)::write(STDERR_FILENO, Buffer, Length);
}

int Fail(int Code, const char* Message, size_t Length) {
  (void)::write(STDERR_FILENO, "FAIL: ", 6);
  (void)::write(STDERR_FILENO, Message, Length);
  (void)::write(STDERR_FILENO, "\n", 1);
  return Code;
}

#define REQUIRE(Condition, Code, Message) \
  do { \
    if (!(Condition)) { \
      return Fail((Code), (Message), sizeof(Message) - 1); \
    } \
  } while (false)

uint64_t GuestPointer(uint64_t Offset) {
  return GuestBase + Offset;
}

void* GuestVoidPointer(uint64_t Offset) {
  return reinterpret_cast<void*>(static_cast<uintptr_t>(GuestPointer(Offset)));
}
} // namespace

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;

  Print("stage:real-frame-and-mappings\n", sizeof("stage:real-frame-and-mappings\n") - 1);
  WasmGuestAddressSpace AddressSpace;
  auto* Thread = ::new (ThreadStorage.data()) FEXCore::Core::InternalThreadState {};
  auto* Frame = Thread->CurrentFrame;
  Frame->Thread = Thread;
  Frame->WasmAddressSpace = &AddressSpace;

  const uint64_t BackingBase = reinterpret_cast<uintptr_t>(Backing.data());
  const std::array<WasmGuestAddressSpace::Mapping, 2> Mappings {{
      {GuestBase, GuestPageSize, AllProtection, BackingBase},
      {GuestBase + GuestPageSize, GuestPageSize, AllProtection, BackingBase + GuestPageSize * 2},
  }};
  REQUIRE(AddressSpace.ReplaceMappings(Mappings) == 0, 10, "nonidentity mapping publication failed");

  FEXCore::CPU::WasmGuestExecutionScope Scope(Frame);

  Print("stage:scalar-vector-atomic-cas\n", sizeof("stage:scalar-vector-atomic-cas\n") - 1);
  WafexMemoryStore(GuestPointer(GuestPageSize - 4), 0x0807060504030201ULL, Frame, 8);
  if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
    PrintHex("store-signal=", Frame->SynchronousFaultData.Signal);
    PrintHex("store-trap=", Frame->SynchronousFaultData.TrapNo);
    PrintHex("store-code=", Frame->SynchronousFaultData.si_code);
    PrintHex("store-fault=", Frame->WasmMemoryFaultAddress);
    PrintHex("backing=", BackingBase);
    PrintHex("memory-size=", __builtin_wasm_memory_size(0));
  }
  REQUIRE(Frame->SynchronousFaultData.FaultToTopAndGeneratedException == false, 20,
          "valid cross-span scalar store faulted");
  REQUIRE(WafexMemoryLoad(GuestPointer(GuestPageSize - 4), Frame, 8) == 0x0807060504030201ULL, 21,
          "cross-span scalar load returned wrong bytes");

  std::array<uint8_t, 8> UserInput {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
  std::array<uint8_t, 8> UserOutput {};
  REQUIRE(Wasm64CopyToUser(GuestVoidPointer(GuestPageSize - 4), UserInput.data(), UserInput.size()) == 0, 22,
          "copy-to-user across translated backing spans failed");
  REQUIRE(Wasm64CopyFromUser(UserOutput.data(), GuestVoidPointer(GuestPageSize - 4), UserOutput.size()) == 0, 23,
          "copy-from-user across translated backing spans failed");
  REQUIRE(UserOutput == UserInput, 24, "user copy returned wrong bytes");

  std::array<uint8_t, 16> VectorInput {};
  for (uint32_t Index = 0; Index < VectorInput.size(); ++Index) {
    VectorInput[Index] = static_cast<uint8_t>(0xa0 + Index);
  }
  const auto VectorValue = std::bit_cast<FEXCore::CPU::WasmGuestMemoryVector>(VectorInput);
  WafexMemoryStoreVector(GuestPointer(GuestPageSize - 8), VectorValue, Frame, VectorInput.size());
  const auto LoadedVector = WafexMemoryLoadVector(GuestPointer(GuestPageSize - 8), Frame, VectorInput.size());
  REQUIRE((std::bit_cast<std::array<uint8_t, 16>>(LoadedVector) == VectorInput), 25,
          "cross-span vector load/store returned wrong bytes");

  const uint64_t OldAtomic = WafexMemoryAtomic(GuestPointer(GuestPageSize - 4), 0x10, 0, Frame, 8,
                                                 static_cast<uint32_t>(FEXCore::CPU::WasmGuestAtomicOperation::Add));
  REQUIRE(OldAtomic == 0xABAAA9A8A7A6A5A4ULL, 26, "cross-span atomic add returned wrong old value");
  REQUIRE(WafexMemoryLoad(GuestPointer(GuestPageSize - 4), Frame, 8) == OldAtomic + 0x10, 27,
          "cross-span atomic add wrote wrong value");

  std::array<uint8_t, 16> CASInitial {};
  std::array<uint8_t, 16> CASDesired {};
  for (uint32_t Index = 0; Index < CASInitial.size(); ++Index) {
    CASInitial[Index] = static_cast<uint8_t>(0x30 + Index);
    CASDesired[Index] = static_cast<uint8_t>(0x70 + Index);
  }
  const auto CASInitialVector = std::bit_cast<FEXCore::CPU::WasmGuestMemoryVector>(CASInitial);
  const auto CASDesiredVector = std::bit_cast<FEXCore::CPU::WasmGuestMemoryVector>(CASDesired);
  WafexMemoryStoreVector(GuestPointer(64), CASInitialVector, Frame, CASInitial.size());
  const auto CASObserved = WafexMemoryCAS128(GuestPointer(64), CASInitialVector, CASDesiredVector, Frame);
  REQUIRE((std::bit_cast<std::array<uint8_t, 16>>(CASObserved) == CASInitial), 28,
          "aligned compare-exchange-128 returned wrong old value");
  REQUIRE((std::bit_cast<std::array<uint8_t, 16>>(WafexMemoryLoadVector(GuestPointer(64), Frame, 16)) == CASDesired),
          29, "compare-exchange-128 did not write desired value");
  const auto CASMismatch = WafexMemoryCAS128(GuestPointer(64), CASInitialVector, CASInitialVector, Frame);
  REQUIRE((std::bit_cast<std::array<uint8_t, 16>>(CASMismatch) == CASDesired), 30,
          "compare-exchange-128 mismatch returned wrong old value");
  REQUIRE((std::bit_cast<std::array<uint8_t, 16>>(WafexMemoryLoadVector(GuestPointer(64), Frame, 16)) == CASDesired),
          31, "compare-exchange-128 mismatch modified memory");

  Print("stage:instruction-fetch-single-span\n", sizeof("stage:instruction-fetch-single-span\n") - 1);
  std::array<uint8_t, 16> SingleSpanBytes {};
  std::array<uint8_t, 16> SingleSpanOutput {};
  for (uint32_t Index = 0; Index < SingleSpanBytes.size(); ++Index) {
    SingleSpanBytes[Index] = static_cast<uint8_t>(0x90 + Index);
  }
  constexpr uint64_t SingleSpanOffset = 128;
  std::memcpy(Backing.data() + SingleSpanOffset, SingleSpanBytes.data(), SingleSpanBytes.size());
  uint64_t SingleSpanFaultAddress {};
  SingleSpanOutput.fill(0x5a);
  REQUIRE(FEXCore::CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestPointer(SingleSpanOffset), SingleSpanOutput.data(), 1,
                                                         &SingleSpanFaultAddress),
          52, "single-byte instruction fetch failed");
  REQUIRE(SingleSpanOutput[0] == SingleSpanBytes[0] && SingleSpanOutput[1] == 0x5a, 53,
          "single-byte instruction fetch copied the wrong width");
  REQUIRE(FEXCore::CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestPointer(SingleSpanOffset), SingleSpanOutput.data(),
                                                         SingleSpanOutput.size(), &SingleSpanFaultAddress),
          54, "single-span instruction fetch failed");
  REQUIRE(SingleSpanOutput == SingleSpanBytes, 55, "single-span instruction fetch returned wrong bytes");

  Print("stage:instruction-fetch-cross-span\n", sizeof("stage:instruction-fetch-cross-span\n") - 1);
  std::array<uint8_t, 12> InstructionBytes {};
  std::array<uint8_t, 12> FetchOutput {};
  for (uint32_t Index = 0; Index < InstructionBytes.size(); ++Index) {
    InstructionBytes[Index] = static_cast<uint8_t>(0xe0 + Index);
  }
  std::memcpy(Backing.data() + GuestPageSize - 5, InstructionBytes.data(), 5);
  std::memcpy(Backing.data() + GuestPageSize * 2, InstructionBytes.data() + 5, InstructionBytes.size() - 5);
  uint64_t FaultAddress {};
  REQUIRE(FEXCore::CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestPointer(GuestPageSize - 5), FetchOutput.data(),
                                                         FetchOutput.size(), &FaultAddress),
          32, "cross-span instruction fetch failed");
  REQUIRE(FetchOutput == InstructionBytes, 33, "cross-span instruction fetch returned wrong bytes");

  Print("stage:write-protection-no-partial-write\n", sizeof("stage:write-protection-no-partial-write\n") - 1);
  std::array<uint8_t, 16> BeforeFault {};
  std::memcpy(BeforeFault.data(), Backing.data() + GuestPageSize - 8, 8);
  std::memcpy(BeforeFault.data() + 8, Backing.data() + GuestPageSize * 2, 8);
  REQUIRE(AddressSpace.Protect(GuestBase + GuestPageSize, GuestPageSize, WasmGuestAddressSpace::Read) == 0, 34,
          "could not remove write/execute permission from second page");

  WafexMemoryStoreVector(GuestPointer(GuestPageSize - 8), VectorValue, Frame, VectorInput.size());
  REQUIRE(Frame->SynchronousFaultData.FaultToTopAndGeneratedException, 35,
          "protected cross-span vector store did not record a guest fault");
  REQUIRE(Frame->SynchronousFaultData.Signal == SIGSEGV && Frame->SynchronousFaultData.TrapNo == 14 &&
              Frame->SynchronousFaultData.si_code == SEGV_ACCERR && Frame->SynchronousFaultData.err_code == 7 &&
              Frame->WasmMemoryFaultAddress == GuestBase + GuestPageSize,
          36, "protected cross-span store recorded the wrong guest fault");
  REQUIRE(std::memcmp(Backing.data() + GuestPageSize - 8, BeforeFault.data(), 8) == 0 &&
              std::memcmp(Backing.data() + GuestPageSize * 2, BeforeFault.data() + 8, 8) == 0,
          37, "faulting vector store partially modified guest memory");

  const uint64_t FailedAtomic = WafexMemoryAtomic(GuestPointer(GuestPageSize - 4), 1, 0, Frame, 8,
                                                   static_cast<uint32_t>(FEXCore::CPU::WasmGuestAtomicOperation::Add));
  REQUIRE(FailedAtomic == 0 && Frame->SynchronousFaultData.FaultToTopAndGeneratedException &&
              Frame->WasmMemoryFaultAddress == GuestBase + GuestPageSize,
          44, "protected cross-span atomic operation did not report its guest fault");
  REQUIRE(std::memcmp(Backing.data() + GuestPageSize - 8, BeforeFault.data(), 8) == 0 &&
              std::memcmp(Backing.data() + GuestPageSize * 2, BeforeFault.data() + 8, 8) == 0,
          45, "faulting atomic operation partially modified guest memory");

  REQUIRE(Wasm64CopyToUser(GuestVoidPointer(GuestPageSize - 4), UserInput.data(), UserInput.size()) == EFAULT, 38,
          "copy-to-user ignored write protection on the second span");
  REQUIRE(std::memcmp(Backing.data() + GuestPageSize - 8, BeforeFault.data(), 8) == 0 &&
              std::memcmp(Backing.data() + GuestPageSize * 2, BeforeFault.data() + 8, 8) == 0,
          43, "faulting user copy partially modified guest memory");
  REQUIRE(Wasm64CopyFromUser(UserOutput.data(), GuestVoidPointer(GuestPageSize - 4), UserOutput.size()) == 0, 39,
          "copy-from-user incorrectly rejected readable spans");

  std::array<uint8_t, 12> FetchSentinel {};
  FetchSentinel.fill(0x5a);
  FaultAddress = 0;
  REQUIRE(!FEXCore::CPU::Wasm64ReadGuestInstructionBytes(Thread, GuestPointer(GuestPageSize - 5), FetchSentinel.data(),
                                                          FetchSentinel.size(), &FaultAddress),
          40, "instruction fetch ignored execute protection on the second span");
  REQUIRE(FaultAddress == GuestBase + GuestPageSize, 41, "instruction fetch reported the wrong protected guest address");
  for (uint8_t Byte : FetchSentinel) {
    REQUIRE(Byte == 0x5a, 42, "faulting instruction fetch partially changed its destination buffer");
  }

  Print("stage:read-fault-priority\n", sizeof("stage:read-fault-priority\n") - 1);
  constexpr uint64_t MissingBacking = 1ULL << 62;
  const std::array FaultMappings {
    WasmGuestAddressSpace::Mapping {GuestBase, GuestPageSize, WasmGuestAddressSpace::Read, MissingBacking},
    WasmGuestAddressSpace::Mapping {GuestBase + GuestPageSize, GuestPageSize, 0, BackingBase + GuestPageSize * 2},
  };
  REQUIRE(AddressSpace.ReplaceMappings(FaultMappings) == 0, 46, "could not publish read fault mappings");
  REQUIRE(WafexMemoryLoad(GuestPointer(GuestPageSize - 8), Frame, 8) == 0 &&
              Frame->SynchronousFaultData.FaultToTopAndGeneratedException && Frame->SynchronousFaultData.Signal == SIGSEGV &&
              Frame->SynchronousFaultData.TrapNo == 14 && Frame->SynchronousFaultData.si_code == SEGV_MAPERR &&
              Frame->SynchronousFaultData.err_code == 4 && Frame->WasmMemoryFaultAddress == GuestPointer(GuestPageSize - 8),
          47, "single-span read did not translate the missing backing fault to the guest address");
  const auto FailedRead = WafexMemoryLoadVector(GuestPointer(GuestPageSize - 8), Frame, 16);
  REQUIRE((std::bit_cast<std::array<uint8_t, 16>>(FailedRead) == std::array<uint8_t, 16> {}) &&
              Frame->SynchronousFaultData.FaultToTopAndGeneratedException && Frame->SynchronousFaultData.Signal == SIGSEGV &&
              Frame->SynchronousFaultData.TrapNo == 14 && Frame->SynchronousFaultData.si_code == SEGV_ACCERR &&
              Frame->SynchronousFaultData.err_code == 4 && Frame->WasmMemoryFaultAddress == GuestPointer(GuestPageSize),
          48, "cross-span read reported a backing fault before a guest protection fault");

  Print("::vm-test::pass\n", sizeof("::vm-test::pass\n") - 1);
  return 0;
}
