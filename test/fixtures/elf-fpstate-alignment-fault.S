# SPDX-License-Identifier: MIT
# Verify architectural alignment and precise fault behavior for FXSAVE,
# FXRSTOR, XSAVE, and XRSTOR. The static PIE has no unresolved relocations.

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
mxcsr_a:
  .long 0x1f80
mxcsr_b:
  .long 0x3f80
mxcsr_before:
  .long 0
mxcsr_after:
  .long 0
.balign 16
xmm_a:
  .quad 0x1020304050607080, 0x90a0b0c0d0e0f001
xmm_b:
  .quad 0x1122334455667788, 0x99aabbccddeeff00
xmm_before:
  .zero 16
xmm_after:
  .zero 16

.balign 16
fx_area:
  .zero 512
.balign 64
xsave_area:
  .zero 1024

.balign 64
fxsave_guard:
  .rept 64
  .quad 0xa5a5a5a5a5a5a5a5
  .endr
.balign 64
xsave_guard:
  .rept 128
  .quad 0xa5a5a5a5a5a5a5a5
  .endr
canary_expected:
  .rept 128
  .quad 0xa5a5a5a5a5a5a5a5
  .endr

.section .rodata
success_token:
  .ascii "FPSTATE_ALIGNMENT_OK\n"
.set success_token_len, .-success_token

.macro ARM_FAULT fault_label, after_label
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  leaq \fault_label(%rip), %r11
  movq %r11, expected_rip(%rip)
  leaq \after_label(%rip), %r11
  movq %r11, resume_rip(%rip)
\fault_label:
.endm

.macro CHECK_FAULT
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail
.endm

.section .text
.global _start
.type _start,@function
_start:
  # Require OS-enabled XSAVE with x87 and SSE state enabled.
  movl $1, %eax
  xorl %ecx, %ecx
  cpuid
  movl %ecx, %eax
  andl $((1 << 26) | (1 << 27)), %eax
  cmpl $((1 << 26) | (1 << 27)), %eax
  jne .Lfail
  xorl %ecx, %ecx
  xgetbv
  andl $3, %eax
  cmpl $3, %eax
  jne .Lfail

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

  # Aligned FXSAVE/FXRSTOR succeed and restore the captured MXCSR/XMM state.
  ldmxcsr mxcsr_a(%rip)
  movdqu xmm_a(%rip), %xmm0
  fxsave64 fx_area(%rip)
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  fxrstor64 fx_area(%rip)
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_a(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  leaq xmm_after(%rip), %rsi
  leaq xmm_a(%rip), %rdi
  movl $2, %ecx
  cld
  repe cmpsq
  jne .Lfail

  # A misaligned FXSAVE faults before any destination byte is modified.
  ARM_FAULT .Lf_fxsave, .La_fxsave
  fxsave64 fxsave_guard+1(%rip)
.La_fxsave:
  CHECK_FAULT
  leaq fxsave_guard(%rip), %rsi
  leaq canary_expected(%rip), %rdi
  movl $64, %ecx
  cld
  repe cmpsq
  jne .Lfail

  # A misaligned FXRSTOR faults before MXCSR or XMM0 changes.
  stmxcsr mxcsr_before(%rip)
  movdqu %xmm0, xmm_before(%rip)
  ARM_FAULT .Lf_fxrstor, .La_fxrstor
  fxrstor64 fx_area+1(%rip)
.La_fxrstor:
  CHECK_FAULT
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  leaq xmm_after(%rip), %rsi
  leaq xmm_before(%rip), %rdi
  movl $2, %ecx
  cld
  repe cmpsq
  jne .Lfail

  # Aligned XSAVE/XRSTOR succeed and restore the captured MXCSR/XMM state.
  ldmxcsr mxcsr_a(%rip)
  movdqu xmm_a(%rip), %xmm0
  movl $3, %eax
  xorl %edx, %edx
  xsave64 xsave_area(%rip)
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  movl $3, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_a(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  leaq xmm_after(%rip), %rsi
  leaq xmm_a(%rip), %rdi
  movl $2, %ecx
  cld
  repe cmpsq
  jne .Lfail

  # A misaligned XSAVE faults before any destination byte is modified.
  movl $3, %eax
  xorl %edx, %edx
  ARM_FAULT .Lf_xsave, .La_xsave
  xsave64 xsave_guard+1(%rip)
.La_xsave:
  CHECK_FAULT
  leaq xsave_guard(%rip), %rsi
  leaq canary_expected(%rip), %rdi
  movl $128, %ecx
  cld
  repe cmpsq
  jne .Lfail

  # A misaligned XRSTOR faults before MXCSR or XMM0 changes.
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  stmxcsr mxcsr_before(%rip)
  movdqu %xmm0, xmm_before(%rip)
  movl $3, %eax
  xorl %edx, %edx
  ARM_FAULT .Lf_xrstor, .La_xrstor
  xrstor64 xsave_area+1(%rip)
.La_xrstor:
  CHECK_FAULT
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  leaq xmm_after(%rip), %rsi
  leaq xmm_before(%rip), %rdi
  movl $2, %ecx
  cld
  repe cmpsq
  jne .Lfail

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
