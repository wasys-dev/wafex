# SPDX-License-Identifier: MIT
# Exercise VEX.128 and VEX.256 VMOVAPS/VMOVAPD/VMOVDQA alignment faults.
# Misaligned loads must preserve the destination and misaligned stores must
# leave every byte unchanged. This is a static PIE with no CRT relocations.

.equ SYS_rt_sigaction, 13
.equ SYS_write, 1
.equ SYS_exit, 60
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ SI_KERNEL, 0x80

.section .data
.balign 8
signal_action:
  .quad 0
  .quad SA_SIGINFO_RESTORER
  .quad 0
  .quad 0
fault_seen:
  .long 0
handler_failure:
  .long 0
expected_rip:
  .quad 0
resume_rip:
  .quad 0

.balign 32
aligned_source:
  .quad 0x1020304050607080, 0x90a0b0c0d0e0f001
  .quad 0x1122334455667788, 0x99aabbccddeeff00
aligned_destination:
  .zero 32
load_sentinel:
  .quad 0xabcdef0123456789, 0x76543210fedcba98
  .quad 0x0123456789abcdef, 0xfedcba9876543210
misaligned_load_source:
  .zero 64
store_source:
  .quad 0x1111111122222222, 0x3333333344444444
  .quad 0x5555555566666666, 0x7777777788888888
store_canary:
  .rept 64
  .byte 0xa5
  .endr
canary_expected:
  .rept 8
  .quad 0xa5a5a5a5a5a5a5a5
  .endr
check_buffer:
  .zero 32

.section .rodata
success_token:
  .ascii "VEX_ALIGNMENT_OK\n"
.set success_token_len, .-success_token

.macro TEST_ALIGNED insn, reg, tmp, words
  \insn aligned_source(%rip), \reg
  vmovdqu \reg, check_buffer(%rip)
  lea check_buffer(%rip), %rsi
  lea aligned_source(%rip), %rdi
  movl $\words, %ecx
  repe cmpsq
  jne .Lfail
  \insn \reg, \tmp
  \insn \tmp, aligned_destination(%rip)
  vmovdqu aligned_destination(%rip), \tmp
  vmovdqu \tmp, check_buffer(%rip)
  lea check_buffer(%rip), %rsi
  lea aligned_source(%rip), %rdi
  movl $\words, %ecx
  repe cmpsq
  jne .Lfail
.endm

.macro ARM_FAULT fault_label, after_label
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  leaq \fault_label(%rip), %rax
  movq %rax, expected_rip(%rip)
  leaq \after_label(%rip), %rax
  movq %rax, resume_rip(%rip)
\fault_label:
.endm

.macro CHECK_FAULT
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
.endm

.macro TEST_LOAD fault_label, after_label, insn, reg, words
  # Seed the full YMM destination even for VEX.128, whose successful form
  # would clear the upper half. A fault must commit neither half.
  vmovdqu load_sentinel(%rip), %ymm0
  ARM_FAULT \fault_label, \after_label
  \insn misaligned_load_source+1(%rip), \reg
\after_label:
  CHECK_FAULT
  vmovdqu %ymm0, check_buffer(%rip)
  lea check_buffer(%rip), %rsi
  lea load_sentinel(%rip), %rdi
  movl $4, %ecx
  repe cmpsq
  jne .Lfail
.endm

.macro TEST_STORE fault_label, after_label, insn, reg, words
  vmovdqu store_source(%rip), \reg
  ARM_FAULT \fault_label, \after_label
  \insn \reg, store_canary+1(%rip)
\after_label:
  CHECK_FAULT
  lea store_canary(%rip), %rsi
  lea canary_expected(%rip), %rdi
  movl $8, %ecx
  repe cmpsq
  jne .Lfail
.endm

.section .text
.global _start
.type _start,@function
_start:
  # Relocate the signal entry points at runtime; the image itself has no
  # absolute function-pointer relocations.
  leaq sigsegv_handler(%rip), %rax
  movq %rax, signal_action(%rip)
  leaq sigreturn_restorer(%rip), %rax
  movq %rax, signal_action+16(%rip)

  movl $SYS_rt_sigaction, %eax
  movl $SIGSEGV, %edi
  leaq signal_action(%rip), %rsi
  xorl %edx, %edx
  movl $8, %r10d
  syscall
  testq %rax, %rax
  jne .Lfail

  # Aligned memory operands and register-to-register transfers succeed for
  # each VEX aligned-move family at both vector widths.
  TEST_ALIGNED vmovaps, %xmm0, %xmm1, 2
  TEST_ALIGNED vmovapd, %xmm2, %xmm3, 2
  TEST_ALIGNED vmovdqa, %xmm4, %xmm5, 2
  TEST_ALIGNED vmovaps, %ymm0, %ymm1, 4
  TEST_ALIGNED vmovapd, %ymm2, %ymm3, 4
  TEST_ALIGNED vmovdqa, %ymm4, %ymm5, 4

  # VEX.128 memory loads fault before replacing the destination register.
  TEST_LOAD .Lf_vex128_aps_load, .La_vex128_aps_load, vmovaps, %xmm0, 2
  TEST_LOAD .Lf_vex128_apd_load, .La_vex128_apd_load, vmovapd, %xmm0, 2
  TEST_LOAD .Lf_vex128_dqa_load, .La_vex128_dqa_load, vmovdqa, %xmm0, 2

  # VEX.256 memory loads fault before replacing any part of the destination.
  TEST_LOAD .Lf_vex256_aps_load, .La_vex256_aps_load, vmovaps, %ymm0, 4
  TEST_LOAD .Lf_vex256_apd_load, .La_vex256_apd_load, vmovapd, %ymm0, 4
  TEST_LOAD .Lf_vex256_dqa_load, .La_vex256_dqa_load, vmovdqa, %ymm0, 4

  # VEX.128 stores fault before writing any target byte.
  TEST_STORE .Lf_vex128_aps_store, .La_vex128_aps_store, vmovaps, %xmm0, 2
  TEST_STORE .Lf_vex128_apd_store, .La_vex128_apd_store, vmovapd, %xmm0, 2
  TEST_STORE .Lf_vex128_dqa_store, .La_vex128_dqa_store, vmovdqa, %xmm0, 2

  # VEX.256 stores fault before writing either half of the target.
  TEST_STORE .Lf_vex256_aps_store, .La_vex256_aps_store, vmovaps, %ymm0, 4
  TEST_STORE .Lf_vex256_apd_store, .La_vex256_apd_store, vmovapd, %ymm0, 4
  TEST_STORE .Lf_vex256_dqa_store, .La_vex256_dqa_store, vmovdqa, %ymm0, 4

  vzeroupper
  movl $SYS_write, %eax
  movl $1, %edi
  leaq success_token(%rip), %rsi
  movl $success_token_len, %edx
  syscall
  cmpq $success_token_len, %rax
  jne .Lfail
  movl $7, %edi
  jmp .Lexit

.Lfail:
  movl $1, %edi
.Lexit:
  movl $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.type sigsegv_handler,@function
sigsegv_handler:
  cmpl $SIGSEGV, %edi
  jne .Lhandler_fail
  cmpl $SI_KERNEL, 8(%rsi)
  jne .Lhandler_fail
  cmpq $0, 16(%rsi)
  jne .Lhandler_fail
  movq 168(%rdx), %rax # x86_64 ucontext_t.uc_mcontext.gregs[REG_RIP]
  cmpq expected_rip(%rip), %rax
  jne .Lhandler_fail
  incl fault_seen(%rip)
  jmp .Lhandler_resume
.Lhandler_fail:
  movl $1, handler_failure(%rip)
.Lhandler_resume:
  movq resume_rip(%rip), %rax
  movq %rax, 168(%rdx)
  ret
.size sigsegv_handler, .-sigsegv_handler

.type sigreturn_restorer,@function
sigreturn_restorer:
  movl $15, %eax
  syscall
  ud2
.size sigreturn_restorer, .-sigreturn_restorer

.section .note.GNU-stack,"",@progbits
