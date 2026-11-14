# SPDX-License-Identifier: MIT
# Verify aligned 128-bit MOVAPS accesses succeed and misaligned load/store
# operations raise #GP(0) before changing their destination. The final load's
# vector result is dead, so its alignment fault must survive IR dead-code
# elimination.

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

.balign 16
aligned_source:
  .long 0x10203040, 0x50607080, 0x90a0b0c0, 0xd0e0f001
aligned_expected:
  .long 0x10203040, 0x50607080, 0x90a0b0c0, 0xd0e0f001
aligned_destination:
  .zero 16
load_sentinel:
  .long 0xabcdef01, 0x23456789, 0x76543210, 0xfedcba98
store_source:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
misaligned_load_source:
  .zero 32
store_canary:
  .rept 32
  .byte 0xa5
  .endr

.section .rodata
success_token:
  .ascii "VECTOR_ALIGNMENT_OK\n"
.set success_token_len, .-success_token

.section .text
.global _start
.type _start,@function
_start:
  # Fill function pointers at runtime so a no-CRT static PIE needs no dynamic
  # relocations to install its signal handler.
  lea sigsegv_handler(%rip), %rax
  movq %rax, signal_action(%rip)
  lea sigreturn_restorer(%rip), %rax
  movq %rax, signal_action+16(%rip)

  mov $SYS_rt_sigaction, %eax
  mov $SIGSEGV, %edi
  lea signal_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne .Lfail

  # Aligned load, register transfer, and store all succeed.
  movaps aligned_source(%rip), %xmm0
  movaps %xmm0, %xmm1
  movaps %xmm1, aligned_destination(%rip)
  movaps aligned_destination(%rip), %xmm2
  pcmpeqb aligned_expected(%rip), %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne .Lfail
  movapd aligned_source(%rip), %xmm3
  movapd %xmm3, aligned_destination(%rip)
  movdqa aligned_source(%rip), %xmm3
  movdqa %xmm3, aligned_destination(%rip)
  movdqa aligned_destination(%rip), %xmm2
  pcmpeqb aligned_expected(%rip), %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # Misaligned source: the destination vector must keep its old value.
  movaps load_sentinel(%rip), %xmm0
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_load(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_load_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_load
fault_site_load:
  movaps misaligned_load_source+1(%rip), %xmm0
.Lafter_load_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
  pcmpeqb load_sentinel(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # MOVAPD has the same 16-byte memory alignment requirement.
  movaps load_sentinel(%rip), %xmm0
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_movapd_load(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_movapd_load_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_movapd_load
fault_site_movapd_load:
  movapd misaligned_load_source+1(%rip), %xmm0
.Lafter_movapd_load_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
  pcmpeqb load_sentinel(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # MOVDQA memory operands have the same alignment and precise-destination behavior.
  movaps load_sentinel(%rip), %xmm0
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_movdqa_load(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_movdqa_load_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_movdqa_load
fault_site_movdqa_load:
  movdqa misaligned_load_source+1(%rip), %xmm0
.Lafter_movdqa_load_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
  pcmpeqb load_sentinel(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # Misaligned destination: no byte in the target region may be stored.
  movaps store_source(%rip), %xmm0
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_store(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_store_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_store
fault_site_store:
  movaps %xmm0, store_canary+1(%rip)
.Lafter_store_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
  movdqa store_canary(%rip), %xmm0
  pcmpeqb canary_expected(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  movdqa store_canary+16(%rip), %xmm0
  pcmpeqb canary_expected(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # Repeat the store fault through MOVAPD after restoring the canary.
  movdqa canary_expected(%rip), %xmm0
  movdqa %xmm0, store_canary(%rip)
  movdqa canary_expected+16(%rip), %xmm0
  movdqa %xmm0, store_canary+16(%rip)
  movapd store_source(%rip), %xmm0
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_movapd_store(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_movapd_store_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_movapd_store
fault_site_movapd_store:
  movapd %xmm0, store_canary+1(%rip)
.Lafter_movapd_store_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
  movdqa store_canary(%rip), %xmm0
  pcmpeqb canary_expected(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  movdqa store_canary+16(%rip), %xmm0
  pcmpeqb canary_expected+16(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # Repeat the store fault through MOVDQA.
  movdqa canary_expected(%rip), %xmm0
  movdqa %xmm0, store_canary(%rip)
  movdqa canary_expected+16(%rip), %xmm0
  movdqa %xmm0, store_canary+16(%rip)
  movdqa store_source(%rip), %xmm0
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_movdqa_store(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_movdqa_store_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_movdqa_store
fault_site_movdqa_store:
  movdqa %xmm0, store_canary+1(%rip)
.Lafter_movdqa_store_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
  movdqa store_canary(%rip), %xmm0
  pcmpeqb canary_expected(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  movdqa store_canary+16(%rip), %xmm0
  pcmpeqb canary_expected+16(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # Dead result: the memory operand still faults before it is discarded.
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  lea fault_site_dead_load(%rip), %rax
  movq %rax, expected_rip(%rip)
  lea .Lafter_dead_load_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site_dead_load
fault_site_dead_load:
  movaps misaligned_load_source+1(%rip), %xmm7
.Lafter_dead_load_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  cmp $success_token_len, %rax
  jne .Lfail
  mov $7, %edi
  jmp .Lexit

.Lfail:
  mov $1, %edi
.Lexit:
  mov $SYS_exit, %eax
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
  mov $15, %eax
  syscall
  ud2
.size sigreturn_restorer, .-sigreturn_restorer

.section .data
.balign 16
canary_expected:
  .rept 32
  .byte 0xa5
  .endr

.section .note.GNU-stack,"",@progbits
