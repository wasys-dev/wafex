# SPDX-License-Identifier: MIT
# Native x86-64 oracle for lazy carry-invert (PendingCarryInvert) normalization
# across synchronous guest memory faults (SIGSEGV ucontext REG_EFL) and syscall
# exits (R11 RFLAGS capture).
.global _start
.text

.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ RT_SIGACTION, 13
.equ RT_SIGRETURN, 15
.equ WRITE, 1
.equ GETPID, 39
.equ EXIT, 60
.equ UCONTEXT_RIP, 168
.equ UCONTEXT_EFL, 176

.macro CHECK_FAULT_CF expect_cf, stage_id, fault_label, resume_label
  movl $\stage_id, stage(%rip)
  movl $\expect_cf, expected_cf(%rip)
  lea \resume_label(%rip), %r10
  mov %r10, resume_rip(%rip)
  xor %eax, %eax
.endm

_start:
  lea sigsegv_handler(%rip), %rax
  mov %rax, sigsegv_action(%rip)
  movq $SA_SIGINFO_RESTORER, sigsegv_action+8(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, sigsegv_action+16(%rip)
  movq $0, sigsegv_action+24(%rip)

  mov $RT_SIGACTION, %rax
  mov $SIGSEGV, %rdi
  lea sigsegv_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10
  syscall
  test %rax, %rax
  js .Lfail

  # --- Faulting load after lazy-carry producers (SIGSEGV ucontext REG_EFL CF) ---

  # Case 1: ADD (CF=1) -> faulting load
  CHECK_FAULT_CF 1, 1, .Lf1, .Lr1
  mov $0xffffffff, %r8d
  add $1, %r8d
.Lf1:
  mov (%rax), %r9
.Lr1:
  jnc .Lfail

  # Case 2: ADD (CF=0) -> faulting load
  CHECK_FAULT_CF 0, 2, .Lf2, .Lr2
  mov $1, %r8d
  add $1, %r8d
.Lf2:
  mov (%rax), %r9
.Lr2:
  jc .Lfail

  # Case 3: STC; AND (CF=0) -> faulting load
  CHECK_FAULT_CF 0, 3, .Lf3, .Lr3
  stc
  mov $0x55, %r8d
  and $0x0f, %r8d
.Lf3:
  mov (%rax), %r9
.Lr3:
  jc .Lfail

  # Case 4: STC; TEST (CF=0) -> faulting load
  CHECK_FAULT_CF 0, 4, .Lf4, .Lr4
  stc
  mov $0x55, %r8d
  test %r8d, %r8d
.Lf4:
  mov (%rax), %r9
.Lr4:
  jc .Lfail

  # Case 5: SHL $1 (MSB=1 -> CF=1) -> faulting load
  CHECK_FAULT_CF 1, 5, .Lf5, .Lr5
  clc
  mov $0x80000000, %r8d
  shl $1, %r8d
.Lf5:
  mov (%rax), %r9
.Lr5:
  jnc .Lfail

  # Case 6: SHL $1 (MSB=0 -> CF=0) -> faulting load
  CHECK_FAULT_CF 0, 6, .Lf6, .Lr6
  stc
  mov $0x1234, %r8d
  shl $1, %r8d
.Lf6:
  mov (%rax), %r9
.Lr6:
  jc .Lfail

  # Case 7: ADC (CF=1) -> faulting load
  CHECK_FAULT_CF 1, 7, .Lf7, .Lr7
  stc
  mov $0xffffffff, %r8d
  adc $0, %r8d
.Lf7:
  mov (%rax), %r9
.Lr7:
  jnc .Lfail

  # Case 8: ADC (CF=0) -> faulting load
  CHECK_FAULT_CF 0, 8, .Lf8, .Lr8
  stc
  mov $0, %r8d
  adc $0, %r8d
.Lf8:
  mov (%rax), %r9
.Lr8:
  jc .Lfail

  # Case 9: SUB (borrow -> CF=1) -> faulting load
  CHECK_FAULT_CF 1, 9, .Lf9, .Lr9
  mov $1, %r8d
  sub $2, %r8d
.Lf9:
  mov (%rax), %r9
.Lr9:
  jnc .Lfail

  # Case 10: SUB (no borrow -> CF=0) -> faulting load
  CHECK_FAULT_CF 0, 10, .Lf10, .Lr10
  mov $5, %r8d
  sub $2, %r8d
.Lf10:
  mov (%rax), %r9
.Lr10:
  jc .Lfail

  # Case 11: SBB (borrow -> CF=1) -> faulting load
  CHECK_FAULT_CF 1, 11, .Lf11, .Lr11
  stc
  mov $0, %r8d
  sbb $0, %r8d
.Lf11:
  mov (%rax), %r9
.Lr11:
  jnc .Lfail

  # Case 12: SBB (no borrow -> CF=0) -> faulting load
  CHECK_FAULT_CF 0, 12, .Lf12, .Lr12
  stc
  mov $5, %r8d
  sbb $3, %r8d
.Lf12:
  mov (%rax), %r9
.Lr12:
  jc .Lfail

  cmpl $12, handler_count(%rip)
  jne .Lfail
  cmpl $0, handler_failed(%rip)
  jne .Lfail

  # --- syscall R11 CF capture after lazy-carry producers ---

  # Case 13: ADD (CF=1) -> syscall getpid
  mov $GETPID, %eax
  mov $0xffffffff, %r8d
  add $1, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 14: ADD (CF=0) -> syscall getpid
  mov $GETPID, %eax
  mov $1, %r8d
  add $1, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 15: STC; AND (CF=0) -> syscall getpid
  mov $GETPID, %eax
  stc
  mov $0x55, %r8d
  and $0x0f, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 16: STC; TEST (CF=0) -> syscall getpid
  mov $GETPID, %eax
  stc
  mov $0x55, %r8d
  test %r8d, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 17: SHL $1 (MSB=1 -> CF=1) -> syscall getpid
  mov $GETPID, %eax
  clc
  mov $0x80000000, %r8d
  shl $1, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 18: SHL $1 (MSB=0 -> CF=0) -> syscall getpid
  mov $GETPID, %eax
  stc
  mov $0x1234, %r8d
  shl $1, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 19: ADC (CF=1) -> syscall getpid
  mov $GETPID, %eax
  stc
  mov $0xffffffff, %r8d
  adc $0, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 20: SUB (borrow -> CF=1) -> syscall getpid
  mov $GETPID, %eax
  mov $1, %r8d
  sub $2, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  mov $WRITE, %rax
  mov $1, %rdi
  lea msg(%rip), %rsi
  mov $23, %rdx
  syscall
  xor %edi, %edi
  mov $EXIT, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $EXIT, %eax
  syscall

.balign 16
sigsegv_handler:
  # rdi = sig, rsi = siginfo_t*, rdx = ucontext_t*
  incl handler_count(%rip)
  mov UCONTEXT_EFL(%rdx), %rax
  and $1, %eax
  cmpl expected_cf(%rip), %eax
  je .Lsig_ok
  movl $1, handler_failed(%rip)
.Lsig_ok:
  mov resume_rip(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret

.balign 16
signal_restorer:
  mov $RT_SIGRETURN, %eax
  syscall

.section .bss
.balign 16
sigsegv_action:
  .skip 32
resume_rip:
  .quad 0
stage:
  .long 0
expected_cf:
  .long 0
handler_count:
  .long 0
handler_failed:
  .long 0

.section .rodata
.balign 16
msg:
  .ascii "CARRY_FAULT_SYSCALL_OK\n"
