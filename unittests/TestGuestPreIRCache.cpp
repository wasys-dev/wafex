// SPDX-License-Identifier: MIT
#include "Interface/Core/GuestPreIRCache.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {
using namespace FEXCore::CPU;

struct MockHostEntry {
  GuestPreIRRecord Rec {};
  uint64_t Token = 0;
  uint64_t Slot = 0;
};

struct MockHost {
  std::unordered_map<uint64_t, MockHostEntry> ByKey;
  std::unordered_map<uint64_t, MockHostEntry> ByToken;
  uint64_t NextToken = 1;
  uint64_t NextSlot = 100;

  uint64_t Publish(uint8_t* Ptr, size_t Len, int32_t Count) {
    if (Count == kGuestPreIRPeek) {
      if (Len != kGuestPreIRRecordBytes) return 0;
      GuestPreIRRecord Rec {};
      std::memcpy(&Rec, Ptr, sizeof(Rec));
      auto It = ByKey.find(Rec.KeyHi ^ Rec.KeyLo ^ Rec.GuestRIP);
      if (It == ByKey.end() || It->second.Rec.KeyHi != Rec.KeyHi ||
          It->second.Rec.KeyLo != Rec.KeyLo || It->second.Rec.GuestRIP != Rec.GuestRIP) {
        return 0;
      }
      Rec.SpanLen = It->second.Rec.SpanLen;
      Rec.Flags = It->second.Rec.Flags;
      Rec.CodeHashHi = It->second.Rec.CodeHashHi;
      Rec.CodeHashLo = It->second.Rec.CodeHashLo;
      std::memcpy(Ptr, &Rec, sizeof(Rec));
      return It->second.Token;
    }
    if (Count == kGuestPreIRRecord) {
      if (Len != kGuestPreIRRecordBytes) return 0;
      GuestPreIRRecord Rec {};
      std::memcpy(&Rec, Ptr, sizeof(Rec));
      if (!ValidateGuestPreIRSpan(Rec.GuestRIP, Rec.SpanLen)) return 0;
      MockHostEntry E {Rec, NextToken++, NextSlot++};
      ByKey[Rec.KeyHi ^ Rec.KeyLo ^ Rec.GuestRIP] = E;
      ByToken[E.Token] = E;
      return 1;
    }
    if (Count == kGuestPreIRBind) {
      if (Len != kGuestPreIRBindBytes) return 0;
      GuestPreIRBindRequest Req {};
      std::memcpy(&Req, Ptr, sizeof(Req));
      auto It = ByToken.find(Req.CandidateToken);
      if (It == ByToken.end()) return 0;
      if (Req.ExpectedCodeHashLo != 0 && Req.ExpectedCodeHashLo != It->second.Rec.CodeHashLo) return 0;
      return It->second.Slot;
    }
    return 0;
  }
};
} // namespace

int main() {
  static_assert(sizeof(GuestPreIRRecord) == 48);
  static_assert(sizeof(GuestPreIRBindRequest) == 16);

  const std::array<uint8_t, 20> GuestCode {
    0x0F, 0xB6, 0x0A, 0x48, 0x83, 0xC2, 0x01, 0x49,
    0x01, 0xCF, 0x48, 0x39, 0xF2, 0x75, 0xF1, 0xC3,
    0x90, 0x90, 0x90, 0x90
  };
  constexpr uint64_t Rip = 0x401800ULL;
  constexpr uint32_t Arch = 1u;
  constexpr uint64_t Abi = 24ULL;
  const auto Key = ComputeGuestPreIRKey(Arch, Abi, true, 0x3ULL, Rip, GuestCode);
  const auto SpanHash = ComputeGuestSpanHash128(GuestCode);

  // Key sensitivity checks.
  assert(Key != ComputeGuestPreIRKey(Arch + 1, Abi, true, 0x3ULL, Rip, GuestCode));
  assert(Key != ComputeGuestPreIRKey(Arch, Abi + 1, true, 0x3ULL, Rip, GuestCode));
  assert(Key != ComputeGuestPreIRKey(Arch, Abi, false, 0x3ULL, Rip, GuestCode));
  assert(Key != ComputeGuestPreIRKey(Arch, Abi, true, 0x7ULL, Rip, GuestCode));
  assert(Key != ComputeGuestPreIRKey(Arch, Abi, true, 0x3ULL, Rip + 16, GuestCode));

  // Span validation checks (including multi-page superblocks > 4 KiB).
  assert(!ValidateGuestPreIRSpan(Rip, 0));
  assert(kGuestPreIRMaxSpan >= 65536u);
  assert(ValidateGuestPreIRSpan(Rip, 8192u));
  assert(!ValidateGuestPreIRSpan(Rip, kGuestPreIRMaxSpan + 1));
  assert(!ValidateGuestPreIRSpan(UINT64_MAX - 4, 16));
  assert(ValidateGuestPreIRSpan(Rip, kGuestPreIRMaxSpan));

  MockHost Host;
  GuestPreIRRecord Rec {Key.Hi, Key.Lo, Rip, static_cast<uint32_t>(GuestCode.size()), 0, SpanHash.Hi, SpanHash.Lo};

  // Cold miss on PEEK(-1).
  assert(Host.Publish(reinterpret_cast<uint8_t*>(&Rec), sizeof(Rec), kGuestPreIRPeek) == 0);

  // RECORD(-2).
  assert(Host.Publish(reinterpret_cast<uint8_t*>(&Rec), sizeof(Rec), kGuestPreIRRecord) == 1);

  // Warm hit on PEEK(-1).
  GuestPreIRRecord Peek {Key.Hi, Key.Lo, Rip, 0, 0, 0, 0};
  const uint64_t Token = Host.Publish(reinterpret_cast<uint8_t*>(&Peek), sizeof(Peek), kGuestPreIRPeek);
  assert(Token != 0);
  assert(Peek.SpanLen == GuestCode.size());
  assert(Peek.CodeHashHi == SpanHash.Hi && Peek.CodeHashLo == SpanHash.Lo);

  // BIND(-3) succeeds with matching hash, fails with mismatched hash (SMC simulation).
  GuestPreIRBindRequest GoodBind {Token, SpanHash.Lo};
  assert(Host.Publish(reinterpret_cast<uint8_t*>(&GoodBind), sizeof(GoodBind), kGuestPreIRBind) == 100);
  GuestPreIRBindRequest BadBind {Token, SpanHash.Lo ^ 1ULL};
  assert(Host.Publish(reinterpret_cast<uint8_t*>(&BadBind), sizeof(BadBind), kGuestPreIRBind) == 0);

  // Multi-page (> 4 KiB) RECORD/PEEK/BIND round-trip.
  std::vector<uint8_t> MultiPage(8192u, 0x90);
  MultiPage[0] = 0x55;
  MultiPage[4096] = 0xC3;
  const auto MultiKey = ComputeGuestPreIRKey(Arch, Abi, true, 0x3ULL, Rip, MultiPage);
  const auto MultiHash = ComputeGuestSpanHash128(MultiPage);
  GuestPreIRRecord MultiRec {MultiKey.Hi, MultiKey.Lo, Rip, static_cast<uint32_t>(MultiPage.size()), 0, MultiHash.Hi, MultiHash.Lo};
  assert(Host.Publish(reinterpret_cast<uint8_t*>(&MultiRec), sizeof(MultiRec), kGuestPreIRRecord) == 1);
  GuestPreIRRecord MultiPeek {MultiKey.Hi, MultiKey.Lo, Rip, 0, 0, 0, 0};
  const uint64_t MultiToken = Host.Publish(reinterpret_cast<uint8_t*>(&MultiPeek), sizeof(MultiPeek), kGuestPreIRPeek);
  assert(MultiToken != 0 && MultiPeek.SpanLen == 8192u && MultiPeek.CodeHashLo == MultiHash.Lo);
  GuestPreIRBindRequest MultiBind {MultiToken, MultiHash.Lo};
  assert(Host.Publish(reinterpret_cast<uint8_t*>(&MultiBind), sizeof(MultiBind), kGuestPreIRBind) == 101);

  std::puts("TestGuestPreIRCache PASS");
  return 0;
}
