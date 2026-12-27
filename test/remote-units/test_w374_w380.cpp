// SPDX-License-Identifier: MIT
#include <array>
#include <cstdint>
#include <cstdio>
namespace FEXCore::IR {
enum class RegClass : uint8_t { Invalid = 0, GPR = 1, FPR = 2 };
struct PhysicalRegister {
  uint8_t Reg {0}, Class {0};
  PhysicalRegister() = delete;
  constexpr explicit PhysicalRegister(uint8_t C, uint8_t R) noexcept : Reg(R), Class(C) {}
  static constexpr PhysicalRegister Invalid() noexcept { return PhysicalRegister(0, 0); }
  constexpr RegClass AsRegClass() const noexcept { return static_cast<RegClass>(Class); }
  constexpr bool operator==(const PhysicalRegister& O) const noexcept { return Reg == O.Reg && Class == O.Class; }
};
} // namespace FEXCore::IR
using Register = FEXCore::IR::PhysicalRegister;

template <size_t Cap = 24>
struct BurstAddrTracker {
  struct AddrExpr {
    bool Valid {false};
    Register Dst {Register::Invalid()}, Base {Register::Invalid()}, Index {Register::Invalid()};
    uint64_t Off {0};
  };
  std::array<AddrExpr, Cap> Exprs {};
  uint32_t ExprCount {0};
  const AddrExpr* Lookup(Register Reg) const noexcept {
    for (uint32_t I = 0; I < ExprCount; ++I)
      if (Exprs[I].Valid && Exprs[I].Dst == Reg) return &Exprs[I];
    return nullptr;
  }
  bool Set(Register Dst, Register Base, Register Idx, uint64_t Off) noexcept {
    if (ExprCount >= Cap) return false;
    Exprs[ExprCount++] = {true, Dst, Base, Idx, Off};
    return true;
  }
};

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL W374_W380 line %d: %s\n", __LINE__, #c); return 1; } ++checks; } while (0)
int main() {
  int checks = 0;
  // W374: Perms=2 (W-only) MUST NEVER satisfy ReadMru / VerifiedSpan RW / ReadForWrite
  auto CanReadFromMru = [](uint32_t Perms, bool IsWriteMru) noexcept { return !IsWriteMru && (Perms & 1u) != 0u; };
  auto CanWriteVerifiedSpan = [](bool HasRead, bool HasWrite, uint32_t Perms) noexcept {
    return (HasWrite ? ((Perms & 2u) != 0u) : true) && (HasRead ? ((Perms & 1u) != 0u) : true);
  };
  CHECK(!CanReadFromMru(2u, true));
  CHECK(!CanReadFromMru(2u, false));
  CHECK(CanReadFromMru(1u, false));
  CHECK(CanReadFromMru(3u, false));
  CHECK(!CanWriteVerifiedSpan(true, true, 2u));
  CHECK(!CanWriteVerifiedSpan(true, false, 2u));
  CHECK(CanWriteVerifiedSpan(false, true, 2u));
  CHECK(CanWriteVerifiedSpan(true, true, 3u));

  // W380: RegisterCopy + BurstAddrTracker::AddrExpr with PhysicalRegister() = delete
  struct RegisterCopy { Register Dst {Register::Invalid()}; Register Src {Register::Invalid()}; };
  std::array<RegisterCopy, 16> Copies {};
  const Register X0(2, 0), X1(2, 1), Rsi(1, 6), Rcx(1, 1), Tmp(1, 10), Out(1, 11);
  Copies[0] = {X1, X0};
  CHECK(Copies[0].Dst == X1 && Copies[0].Src == X0);
  CHECK(Copies[1].Dst == Register::Invalid() && Copies[15].Src == Register::Invalid());

  BurstAddrTracker<24> Tracker;
  auto LookupExpr = [&](Register R) noexcept { return Tracker.Lookup(R); };
  CHECK(Tracker.Set(Tmp, Rsi, Register::Invalid(), 16));
  const auto* E1 = LookupExpr(Tmp);
  const auto* E2 = LookupExpr(Rcx);
  CHECK(E1 != nullptr && E2 == nullptr && E1->Index.AsRegClass() == FEXCore::IR::RegClass::Invalid);
  CHECK(Tracker.Set(Out, E1->Base, Rcx, E1->Off));
  const auto* EOut = LookupExpr(Out);
  CHECK(EOut != nullptr && EOut->Base == Rsi && EOut->Index == Rcx && EOut->Off == 16);

  std::printf("Z2_W374_W380_PORTABLE_PASS checks=%d\n", checks);
  return 0;
}
