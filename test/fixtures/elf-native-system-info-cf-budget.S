# SPDX-License-Identifier: MIT
# Regression fixture for Z3-w360: CPUID must preserve lazy/inverted CF (bit 29
# in WasmNZCVLocal when PendingCarryInvert is set by ADD/TEST/AND/SUB) across
# its Continue exit, both in straight-line code and inside a loop (HasLocalBudget).
# Strictly uses write(1, msg, len) and exit(status) syscalls only.
.text
.global _start
.type _start,@function

_start:
  # Case 1: ADD overflow sets CF=1 (PendingCarryInvert=true in Wasm64 JIT) before CPUID.
  xorl %ecx, %ecx
  movl $0xffffffff, %eax
  addl $1, %eax
  cpuid
  jnc .Lfail1

  # Case 2: ADD without overflow sets CF=0 (PendingCarryInvert=true) before CPUID.
  xorl %ecx, %ecx
  movl $0, %eax
  addl $0, %eax
  cpuid
  jc .Lfail2

  # Case 3: TEST clears CF=0 (PendingCarryInvert=true) before CPUID.
  stc
  xorl %ecx, %ecx
  xorl %eax, %eax
  testl %eax, %eax
  cpuid
  jc .Lfail3

  # Case 4: AND clears CF=0 (PendingCarryInvert=true) before CPUID.
  stc
  xorl %ecx, %ecx
  xorl %eax, %eax
  andl $0, %eax
  cpuid
  jc .Lfail4

  # Case 5: SUB borrow sets CF=1 (PendingCarryInvert=false) before CPUID.
  xorl %ecx, %ecx
  xorl %eax, %eax
  subl $1, %eax
  cpuid
  jnc .Lfail5

  # Case 6: Loop with ADD->CPUID to exercise HasLocalBudget + PendingCarryInvert together.
  movl $4, %r12d
.Lloop:
  xorl %ecx, %ecx
  movl $0xffffffff, %eax
  addl $1, %eax
  cpuid
  jnc .Lfail6
  decl %r12d
  jnz .Lloop

  # Case 7: Conditional XGETBV when CPUID(1).ECX[OSXSAVE] (bit 27) is set,
  # preserving CF=1 set by ADD before XGETBV.
  movl $1, %eax
  xorl %ecx, %ecx
  cpuid
  testl $0x08000000, %ecx
  jz .Lpass
  movl $0xffffffff, %eax
  addl $1, %eax
  xorl %ecx, %ecx
  # xorl cleared CF; restore CF=1 via ADD without disturbing ECX=0.
  movl $0xffffffff, %eax
  addl $1, %eax
  xgetbv
  jnc .Lfail7
  testl $1, %eax
  jz .Lfail8

.Lpass:
  movl $1, %eax
  movl $1, %edi
  leaq ok_msg(%rip), %rsi
  movl $18, %edx
  syscall
  xorl %edi, %edi
  movl $60, %eax
  syscall

.Lfail1:
  movl $1, %edi
  jmp .Lexit
.Lfail2:
  movl $2, %edi
  jmp .Lexit
.Lfail3:
  movl $3, %edi
  jmp .Lexit
.Lfail4:
  movl $4, %edi
  jmp .Lexit
.Lfail5:
  movl $5, %edi
  jmp .Lexit
.Lfail6:
  movl $6, %edi
  jmp .Lexit
.Lfail7:
  movl $7, %edi
  jmp .Lexit
.Lfail8:
  movl $8, %edi
.Lexit:
  movl $60, %eax
  syscall

.section .rodata
.balign 16
ok_msg:
  .ascii "SYSTEM_INFO_CF_OK\n"

.section .note.GNU-stack,"",@progbits
