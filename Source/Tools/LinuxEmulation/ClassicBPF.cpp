// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/ClassicBPF.h"

#include <linux/bpf_common.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace FEXCore::CPU {
namespace {

constexpr std::size_t MaxInstructions = 4096;
constexpr std::size_t ScratchSlots = 16;
constexpr std::uint32_t InvalidProgramAction = SECCOMP_RET_KILL_PROCESS;

struct InstructionInfo {
  bool IsReturn{};
  bool IsUnconditionalJump{};
  bool IsConditionalJump{};
  bool WritesScratch{};
  std::size_t ScratchIndex{};
  std::size_t TrueTarget{};
  std::size_t FalseTarget{};
};

bool GetInstructionInfo(const sock_filter &Inst, std::size_t PC,
                        std::size_t InstructionCount, InstructionInfo &Info) {
  const std::uint16_t Code = Inst.code;
  const auto MakeTarget = [PC, InstructionCount](std::uint32_t Offset,
                                                 std::size_t &Target) {
    const std::uint64_t WideTarget =
        static_cast<std::uint64_t>(PC) + 1 + Offset;
    if (WideTarget >= InstructionCount) {
      return false;
    }
    Target = static_cast<std::size_t>(WideTarget);
    return true;
  };

  switch (Code) {
  case BPF_LD | BPF_IMM:
  case BPF_LDX | BPF_IMM:
  case BPF_LD | BPF_W | BPF_LEN:
  case BPF_LDX | BPF_W | BPF_LEN:
    return true;

  case BPF_LD | BPF_W | BPF_ABS:
    // seccomp_data ABS loads are native-endian, aligned 32-bit reads.
    return (Inst.k & 3U) == 0 &&
           Inst.k <= sizeof(seccomp_data) - sizeof(std::uint32_t);

  case BPF_LD | BPF_W | BPF_MEM:
  case BPF_LDX | BPF_W | BPF_MEM:
    if (Inst.k >= ScratchSlots) {
      return false;
    }
    Info.ScratchIndex = Inst.k;
    return true;

  case BPF_ST:
  case BPF_STX:
    if (Inst.k >= ScratchSlots) {
      return false;
    }
    Info.WritesScratch = true;
    Info.ScratchIndex = Inst.k;
    return true;

  case BPF_ALU | BPF_ADD | BPF_K:
  case BPF_ALU | BPF_ADD | BPF_X:
  case BPF_ALU | BPF_SUB | BPF_K:
  case BPF_ALU | BPF_SUB | BPF_X:
  case BPF_ALU | BPF_MUL | BPF_K:
  case BPF_ALU | BPF_MUL | BPF_X:
  case BPF_ALU | BPF_AND | BPF_K:
  case BPF_ALU | BPF_AND | BPF_X:
  case BPF_ALU | BPF_OR | BPF_K:
  case BPF_ALU | BPF_OR | BPF_X:
  case BPF_ALU | BPF_XOR | BPF_K:
  case BPF_ALU | BPF_XOR | BPF_X:
  case BPF_ALU | BPF_DIV | BPF_X:
    return true;

  case BPF_ALU | BPF_DIV | BPF_K:
    return Inst.k != 0;

  case BPF_ALU | BPF_LSH | BPF_X:
  case BPF_ALU | BPF_RSH | BPF_X:
    return true;

  case BPF_ALU | BPF_LSH | BPF_K:
  case BPF_ALU | BPF_RSH | BPF_K:
    return Inst.k < 32;

  case BPF_ALU | BPF_NEG:
    return true;

  case BPF_JMP | BPF_JA:
    Info.IsUnconditionalJump = true;
    return MakeTarget(Inst.k, Info.TrueTarget);

  case BPF_JMP | BPF_JEQ | BPF_K:
  case BPF_JMP | BPF_JEQ | BPF_X:
  case BPF_JMP | BPF_JGT | BPF_K:
  case BPF_JMP | BPF_JGT | BPF_X:
  case BPF_JMP | BPF_JGE | BPF_K:
  case BPF_JMP | BPF_JGE | BPF_X:
  case BPF_JMP | BPF_JSET | BPF_K:
  case BPF_JMP | BPF_JSET | BPF_X:
    Info.IsConditionalJump = true;
    return MakeTarget(Inst.jt, Info.TrueTarget) &&
           MakeTarget(Inst.jf, Info.FalseTarget);

  case BPF_RET | BPF_K:
  case BPF_RET | BPF_A:
    Info.IsReturn = true;
    return true;

  case BPF_MISC | BPF_TAX:
  case BPF_MISC | BPF_TXA:
    return true;

  default:
    // Keep this list aligned with seccomp_check_filter's accepted classic-BPF
    // opcodes. In particular MOD and RET X are not accepted by seccomp.
    return false;
  }
}

void MergeIncoming(std::size_t Target, std::uint16_t Initialized,
                   std::span<std::uint8_t> Reachable,
                   std::span<std::uint16_t> IncomingInitialized) {
  if (Reachable[Target] == 0) {
    Reachable[Target] = 1;
    IncomingInitialized[Target] = Initialized;
  } else {
    IncomingInitialized[Target] &= Initialized;
  }
}

} // namespace

int ValidateSeccompBPF(std::span<const sock_filter> Filter) {
  if (Filter.empty() || Filter.size() > MaxInstructions) {
    return -EINVAL;
  }

  const std::size_t InstructionCount = Filter.size();
  const std::uint16_t LastCode = Filter.back().code;
  if (LastCode != (BPF_RET | BPF_K) && LastCode != (BPF_RET | BPF_A)) {
    return -EINVAL;
  }

  constexpr std::size_t kStackInstructionCount = 128;
  std::array<std::uint8_t, kStackInstructionCount> StackReachable{};
  std::array<std::uint16_t, kStackInstructionCount> StackIncoming{};
  std::vector<std::uint8_t> HeapReachable;
  std::vector<std::uint16_t> HeapIncoming;
  std::span<std::uint8_t> Reachable;
  std::span<std::uint16_t> IncomingInitialized;
  if (InstructionCount <= kStackInstructionCount) {
    Reachable = std::span<std::uint8_t>(StackReachable.data(), InstructionCount);
    IncomingInitialized = std::span<std::uint16_t>(StackIncoming.data(), InstructionCount);
  } else {
    HeapReachable.assign(InstructionCount, 0);
    HeapIncoming.assign(InstructionCount, 0);
    Reachable = HeapReachable;
    IncomingInitialized = HeapIncoming;
  }
  Reachable[0] = 1;

  // All accepted jumps are strictly forward, so every predecessor is visited
  // before its target and the incoming mask is final when that target is read.
  for (std::size_t PC = 0; PC < InstructionCount; ++PC) {
    const sock_filter &Inst = Filter[PC];
    InstructionInfo Info{};
    if (!GetInstructionInfo(Inst, PC, InstructionCount, Info)) {
      return -EINVAL;
    }

    if (Reachable[PC] == 0) {
      continue;
    }

    const std::uint16_t Initialized = IncomingInitialized[PC];
    const std::uint16_t Code = Inst.code;
    if (Code == (BPF_LD | BPF_W | BPF_MEM) ||
        Code == (BPF_LDX | BPF_W | BPF_MEM)) {
      const std::uint16_t ScratchBit = 1U << Info.ScratchIndex;
      if ((Initialized & ScratchBit) == 0) {
        return -EINVAL;
      }
    }

    std::uint16_t OutgoingInitialized = Initialized;
    if (Info.WritesScratch) {
      OutgoingInitialized |=
          static_cast<std::uint16_t>(1U << Info.ScratchIndex);
    }

    if (Info.IsReturn) {
      continue;
    }

    if (Info.IsUnconditionalJump) {
      MergeIncoming(Info.TrueTarget, OutgoingInitialized, Reachable,
                    IncomingInitialized);
    } else if (Info.IsConditionalJump) {
      MergeIncoming(Info.TrueTarget, OutgoingInitialized, Reachable,
                    IncomingInitialized);
      MergeIncoming(Info.FalseTarget, OutgoingInitialized, Reachable,
                    IncomingInitialized);
    } else {
      if (PC + 1 >= InstructionCount) {
        return -EINVAL;
      }
      MergeIncoming(PC + 1, OutgoingInitialized, Reachable,
                    IncomingInitialized);
    }
  }

  return 0;
}

std::uint32_t ExecuteSeccompBPF(std::span<const sock_filter> Filter,
                                const seccomp_data &Data) {
  if (Filter.empty() || Filter.size() > MaxInstructions) {
    return InvalidProgramAction;
  }

  std::uint32_t A{};
  std::uint32_t X{};
  std::array<std::uint32_t, ScratchSlots> Scratch{};
  std::uint16_t InitializedScratch{};

  std::size_t PC{};
  while (PC < Filter.size()) {
    const sock_filter &Inst = Filter[PC];
    const std::uint16_t Code = Inst.code;
    const std::size_t NextPC = PC + 1;

    switch (Code) {
    case BPF_LD | BPF_IMM:
      A = Inst.k;
      PC = NextPC;
      break;
    case BPF_LDX | BPF_IMM:
      X = Inst.k;
      PC = NextPC;
      break;
    case BPF_LD | BPF_W | BPF_LEN:
      A = sizeof(seccomp_data);
      PC = NextPC;
      break;
    case BPF_LDX | BPF_W | BPF_LEN:
      X = sizeof(seccomp_data);
      PC = NextPC;
      break;
    case BPF_LD | BPF_W | BPF_ABS: {
      if ((Inst.k & 3U) != 0 ||
          Inst.k > sizeof(seccomp_data) - sizeof(std::uint32_t)) {
        return InvalidProgramAction;
      }
      std::uint32_t Value{};
      const auto *DataBytes = reinterpret_cast<const std::byte *>(&Data);
      std::memcpy(&Value, DataBytes + Inst.k, sizeof(Value));
      A = Value;
      PC = NextPC;
      break;
    }
    case BPF_LD | BPF_W | BPF_MEM:
      if (Inst.k >= ScratchSlots ||
          (InitializedScratch & (1U << Inst.k)) == 0) {
        return InvalidProgramAction;
      }
      A = Scratch[Inst.k];
      PC = NextPC;
      break;
    case BPF_LDX | BPF_W | BPF_MEM:
      if (Inst.k >= ScratchSlots ||
          (InitializedScratch & (1U << Inst.k)) == 0) {
        return InvalidProgramAction;
      }
      X = Scratch[Inst.k];
      PC = NextPC;
      break;
    case BPF_ST:
      if (Inst.k >= ScratchSlots) {
        return InvalidProgramAction;
      }
      Scratch[Inst.k] = A;
      InitializedScratch |= static_cast<std::uint16_t>(1U << Inst.k);
      PC = NextPC;
      break;
    case BPF_STX:
      if (Inst.k >= ScratchSlots) {
        return InvalidProgramAction;
      }
      Scratch[Inst.k] = X;
      InitializedScratch |= static_cast<std::uint16_t>(1U << Inst.k);
      PC = NextPC;
      break;

    case BPF_ALU | BPF_ADD | BPF_K:
      A += Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_ADD | BPF_X:
      A += X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_SUB | BPF_K:
      A -= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_SUB | BPF_X:
      A -= X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_MUL | BPF_K:
      A *= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_MUL | BPF_X:
      A *= X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_DIV | BPF_K:
      if (Inst.k == 0) {
        return InvalidProgramAction;
      }
      A /= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_DIV | BPF_X:
      if (X == 0) {
        return 0;
      }
      A /= X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_AND | BPF_K:
      A &= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_AND | BPF_X:
      A &= X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_OR | BPF_K:
      A |= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_OR | BPF_X:
      A |= X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_XOR | BPF_K:
      A ^= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_XOR | BPF_X:
      A ^= X;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_LSH | BPF_K:
      if (Inst.k >= 32) {
        return InvalidProgramAction;
      }
      A <<= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_RSH | BPF_K:
      if (Inst.k >= 32) {
        return InvalidProgramAction;
      }
      A >>= Inst.k;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_LSH | BPF_X:
      // Match Linux's 32-bit classic-BPF interpreter, which masks the X shift
      // count to five bits before shifting.
      A <<= X & 31U;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_RSH | BPF_X:
      A >>= X & 31U;
      PC = NextPC;
      break;
    case BPF_ALU | BPF_NEG:
      A = 0U - A;
      PC = NextPC;
      break;

    case BPF_JMP | BPF_JA: {
      const std::uint64_t Target = static_cast<std::uint64_t>(PC) + 1 + Inst.k;
      if (Target >= Filter.size()) {
        return InvalidProgramAction;
      }
      PC = static_cast<std::size_t>(Target);
      break;
    }
    case BPF_JMP | BPF_JEQ | BPF_K:
    case BPF_JMP | BPF_JEQ | BPF_X:
    case BPF_JMP | BPF_JGT | BPF_K:
    case BPF_JMP | BPF_JGT | BPF_X:
    case BPF_JMP | BPF_JGE | BPF_K:
    case BPF_JMP | BPF_JGE | BPF_X:
    case BPF_JMP | BPF_JSET | BPF_K:
    case BPF_JMP | BPF_JSET | BPF_X: {
      const std::uint32_t Operand = BPF_SRC(Code) == BPF_X ? X : Inst.k;
      bool Condition{};
      switch (BPF_OP(Code)) {
      case BPF_JEQ:
        Condition = A == Operand;
        break;
      case BPF_JGT:
        Condition = A > Operand;
        break;
      case BPF_JGE:
        Condition = A >= Operand;
        break;
      case BPF_JSET:
        Condition = (A & Operand) != 0;
        break;
      default:
        return InvalidProgramAction;
      }

      const std::uint32_t Offset = Condition ? Inst.jt : Inst.jf;
      const std::uint64_t Target = static_cast<std::uint64_t>(PC) + 1 + Offset;
      if (Target >= Filter.size()) {
        return InvalidProgramAction;
      }
      PC = static_cast<std::size_t>(Target);
      break;
    }

    case BPF_RET | BPF_K:
      return Inst.k;
    case BPF_RET | BPF_A:
      return A;
    case BPF_MISC | BPF_TAX:
      X = A;
      PC = NextPC;
      break;
    case BPF_MISC | BPF_TXA:
      A = X;
      PC = NextPC;
      break;

    default:
      return InvalidProgramAction;
    }
  }

  return InvalidProgramAction;
}

} // namespace FEXCore::CPU
