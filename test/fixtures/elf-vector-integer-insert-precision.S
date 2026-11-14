# SPDX-License-Identifier: MIT
# Check memory-source CVTSI2SD PE handling. Build with
#   clang --target=x86_64-unknown-linux-gnu -msse2 -DTEST_UNMASKED_PE=0 \
#     -nostdlib -static -Wl,--build-id=none \
#     test/fixtures/elf-vector-integer-insert-precision.S -o /tmp/vstfvectorinsert-masked
# and repeat with -DTEST_UNMASKED_PE=1 for the faulting destination transaction.

#ifndef TEST_UNMASKED_PE
#define TEST_UNMASKED_PE 0
#endif

.section .text
.global _start
.type _start,@function
_start:
  # The two runs use the same real memory-source instruction.
  mov $13, %eax
  mov $8, %edi
  lea signal_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne fail

#if TEST_UNMASKED_PE
  ldmxcsr mxcsr_precision_unmasked(%rip)
  movdqa fault_seed(%rip), %xmm0
  lea after_fault(%rip), %rax
  movq %rax, resume_ip(%rip)
.global fault_site
fault_site:
  cvtsi2sdq inexact_i64(%rip), %xmm0
after_fault:
  cmpl $0, failure(%rip)
  jne fail
#else
  # Masked conversion sets sticky PE, rounds 2^53 + 1 to even, and retains
  # the destination's high scalar lane.
  ldmxcsr mxcsr_masked(%rip)
  movdqa masked_seed(%rip), %xmm0
  cvtsi2sdq inexact_i64(%rip), %xmm0
  movq %xmm0, %rax
  movabs $0x4340000000000000, %rbx
  cmp %rbx, %rax
  jne fail
  psrldq $8, %xmm0
  movq %xmm0, %rax
  movabs $0x1122334455667788, %rbx
  cmp %rbx, %rax
  jne fail
  stmxcsr mxcsr_result(%rip)
  testl $0x20, mxcsr_result(%rip)
  jz fail

  # An old PE with PE unmasked must not make an exact conversion fault.
  ldmxcsr mxcsr_sticky_pe_unmasked(%rip)
  movdqa exact_seed(%rip), %xmm0
  cvtsi2sdq exact_i64(%rip), %xmm0
  movq %xmm0, %rax
  movabs $0x4045000000000000, %rbx
  cmp %rbx, %rax
  jne fail
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $0x20, %eax
  jne fail
#endif

  mov $60, %eax
  mov $7, %edi
  syscall

fail:
  mov $60, %eax
  mov $1, %edi
  syscall
.size _start, .-_start

.type sigfpe_handler,@function
sigfpe_handler:
  # Check the interrupted XMM0 and MXCSR before skipping the faulting
  # instruction. On #XM the destination must still contain fault_seed.
  movq 224(%rdx), %rax # ucontext_t.uc_mcontext.fpregs
  testq %rax, %rax
  je handler_fail
  movq 160(%rax), %r8
  cmpq fault_seed(%rip), %r8
  jne handler_fail
  movq 168(%rax), %r8
  cmpq fault_seed+8(%rip), %r8
  jne handler_fail
  movl 24(%rax), %r8d # _libc_fpstate.mxcsr
  cmpl $0x1f20, %r8d
  jne handler_fail
  cmpl $6, 8(%rsi) # si_code == FPE_FLTRES
  jne handler_fail
  jmp handler_resume
handler_fail:
  movl $1, failure(%rip)
handler_resume:
  movq resume_ip(%rip), %rax
  movq %rax, 168(%rdx) # ucontext_t.uc_mcontext.gregs[REG_RIP]
  ret
.size sigfpe_handler, .-sigfpe_handler

.type sigreturn_restorer,@function
sigreturn_restorer:
  mov $15, %eax
  syscall
  ud2
.size sigreturn_restorer, .-sigreturn_restorer

.section .data
.balign 16
signal_action:
  .quad sigfpe_handler
  .quad 0x04000004 # SA_RESTORER | SA_SIGINFO
  .quad sigreturn_restorer
  .quad 0
mxcsr_masked: .long 0x00001f80
mxcsr_precision_unmasked: .long 0x00001f00
mxcsr_sticky_pe_unmasked: .long 0x00001f20
inexact_i64: .quad 9007199254740993
exact_i64: .quad 42
.balign 16
masked_seed: .quad 0xaabbccddeeff0011, 0x1122334455667788
.balign 16
exact_seed: .quad 0x123456789abcdef0, 0x8877665544332211
.balign 16
fault_seed: .quad 0xaabbccddeeff0011, 0x1122334455667788
resume_ip: .quad 0
failure: .long 0
mxcsr_result: .long 0

.section .note.GNU-stack,"",@progbits
