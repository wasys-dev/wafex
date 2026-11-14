# SPDX-License-Identifier: MIT
# XRSTOR restores MXCSR when SSE/AVX are requested, independent of XSTATE_BV.
# Invalid MXCSR must #GP before any requested x87/SSE state is committed.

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
expected_si_code:
  .long 0
expected_si_addr:
  .quad 0
mxcsr_observed:
  .long 0
cw_observed:
  .word 0
.balign 16
xmm_observed:
  .zero 16
.balign 64
xsave_area:
  .zero 1024
mxcsr_valid_image:
  .long 0x1fa0
mxcsr_current:
  .long 0x3f80
mxcsr_invalid_image:
  .long 0x00011fa0
cw_image:
  .word 0x077f
cw_current:
  .word 0x0b7f
.balign 16
xmm_image:
  .quad 0x1020304050607080, 0x90a0b0c0d0e0f001
xmm_current:
  .quad 0x1122334455667788, 0x99aabbccddeeff00
xmm_zero:
  .zero 16

.section .rodata
success_token:
  .ascii "XRSTOR_MXCSR_REQUEST_OK\n"
.set success_token_len, .-success_token

.macro ARM_FAULT fault_label, after_label
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  movl $SI_KERNEL, expected_si_code(%rip)
  movq $0, expected_si_addr(%rip)
  leaq \fault_label(%rip), %r11
  movq %r11, expected_rip(%rip)
  leaq \after_label(%rip), %r11
  movq %r11, resume_rip(%rip)
\fault_label:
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
  andl $0x0c000000, %eax
  cmpl $0x0c000000, %eax
  jne .Lunsupported
  xorl %ecx, %ecx
  xgetbv
  andl $3, %eax
  cmpl $3, %eax
  jne .Lunsupported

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

  # Save a present x87+SSE image. Then clear the SSE/AVX XSTATE_BV bits but
  # leave an unmistakably different, valid MXCSR in the legacy area.
  fninit
  fldcw cw_image(%rip)
  ldmxcsr mxcsr_valid_image(%rip)
  movdqu xmm_image(%rip), %xmm0
  movl $3, %eax
  xorl %edx, %edx
  xsave64 xsave_area(%rip)
  movl xsave_area+512(%rip), %ecx
  andl $3, %ecx
  cmpl $3, %ecx
  jne .Lfail
  movl $0x1fa0, xsave_area+24(%rip)
  andq $-7, xsave_area+512(%rip)

  # RFBM requests SSE only. The stale XMM component is initialized because
  # its XSTATE_BV bit is clear, while MXCSR still comes from the legacy area.
  fldcw cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  movl $2, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  fnstcw cw_observed(%rip)
  movzwl cw_current(%rip), %ecx
  cmpw cw_observed(%rip), %cx
  jne .Lfail1
  stmxcsr mxcsr_observed(%rip)
  cmpl $0x1fa0, mxcsr_observed(%rip)
  jne .Lfail1
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_zero(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail1

  # With no SSE/AVX request, leave current MXCSR untouched even though the
  # saved legacy MXCSR is invalid and the XSTATE_BV SSE bit remains clear.
  movl $0x00011fa0, xsave_area+24(%rip)
  ldmxcsr mxcsr_current(%rip)
  movl $0, %eax
  xorl %edx, %edx
  xrstor64 xsave_area(%rip)
  stmxcsr mxcsr_observed(%rip)
  cmpl $0x3f80, mxcsr_observed(%rip)
  jne .Lfail2

  # Rebuild an x87-present image, clear the SSE state bit, and make only the
  # saved MXCSR invalid. XRSTOR requests SSE; its #GP must precede SSE init.
  # Bit 16 is reserved by the x86 MXCSR ABI on every supported CPU.
  fninit
  fldcw cw_image(%rip)
  ldmxcsr mxcsr_valid_image(%rip)
  movdqu xmm_image(%rip), %xmm0
  movl $3, %eax
  xorl %edx, %edx
  xsave64 xsave_area(%rip)
  movl xsave_area+512(%rip), %ecx
  andl $3, %ecx
  cmpl $3, %ecx
  jne .Lfail3_setup
  movl mxcsr_invalid_image(%rip), %eax
  movl %eax, xsave_area+24(%rip)
  andq $-3, xsave_area+512(%rip)

  fldcw cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  fnstcw cw_observed(%rip)
  stmxcsr mxcsr_observed(%rip)
  movdqu %xmm0, xmm_observed(%rip)
  movl $2, %eax
  xorl %edx, %edx
  ARM_FAULT .Lf_invalid_mxcsr, .La_invalid_mxcsr
  xrstor64 xsave_area(%rip)
.La_invalid_mxcsr:
  cmpl $1, fault_seen(%rip)
  jne .Lfail3_count
  cmpl $0, handler_failure(%rip)
  jne .Lfail3_handler
  fnstcw cw_observed(%rip)
  movzwl cw_current(%rip), %ecx
  cmpw cw_observed(%rip), %cx
  jne .Lfail3_x87
  stmxcsr mxcsr_observed(%rip)
  movl mxcsr_current(%rip), %ecx
  cmpl mxcsr_observed(%rip), %ecx
  jne .Lfail3_mxcsr
  movdqu %xmm0, xmm_observed(%rip)
  movdqu xmm_current(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %ecx
  cmpl $0xffff, %ecx
  jne .Lfail3_xmm

  movl $SYS_write, %eax
  movl $1, %edi
  leaq success_token(%rip), %rsi
  movl $success_token_len, %edx
  syscall
  cmpq $success_token_len, %rax
  jne .Lfail
  movl $7, %edi
  jmp .Lexit

.Lunsupported:
  movl $77, %edi
  jmp .Lexit
.Lfail1:
  movl $'1', %edi
  jmp .Ldiagnostic
.Lfail2:
  movl $'2', %edi
  jmp .Ldiagnostic
.Lfail3_count:
  movl $'c', %edi
  jmp .Ldiagnostic
.Lfail3_setup:
  movl $'3', %edi
  jmp .Ldiagnostic
.Lfail3_handler:
  movl $'h', %edi
  jmp .Ldiagnostic
.Lfail3_x87:
  movl $'x', %edi
  jmp .Ldiagnostic
.Lfail3_mxcsr:
  movl $'m', %edi
  jmp .Ldiagnostic
.Lfail3_xmm:
  movl $'v', %edi
  jmp .Ldiagnostic
.Lfail:
  movl $'!', %edi
.Ldiagnostic:
  movl %edi, %r8d
  movl $SYS_write, %eax
  movl $2, %edi
  leaq diagnostic(%rip), %rsi
  movl %r8d, diagnostic(%rip)
  movl $1, %edx
  syscall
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
  movq 168(%rdx), %rax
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

.section .bss
.balign 4
diagnostic:
  .zero 1

.section .note.GNU-stack,"",@progbits
