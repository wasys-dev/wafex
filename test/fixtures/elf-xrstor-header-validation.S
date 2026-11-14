# SPDX-License-Identifier: MIT
# XRSTOR must reject unsupported header bits before restoring any CPU state,
# and must fault on an inaccessible header before state changes.

.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_rt_sigaction, 13
.equ SYS_write, 1
.equ SYS_exit, 60
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ SI_KERNEL, 0x80
.equ SEGV_MAPERR, 1
.equ PROT_READ_WRITE, 3
.equ MAP_PRIVATE_ANON, 0x22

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
  .long SI_KERNEL
.long 0
expected_si_addr:
  .quad 0
x87_cw_image:
  .word 0x077f
x87_cw_current:
  .word 0x0b7f
x87_cw_before:
  .word 0
x87_cw_after:
  .word 0
mxcsr_image:
  .long 0x1f80
mxcsr_current:
  .long 0x3f80
mxcsr_before:
  .long 0
mxcsr_after:
  .long 0
.balign 16
xmm_image:
  .quad 0x1020304050607080, 0x90a0b0c0d0e0f001
xmm_current:
  .quad 0x1122334455667788, 0x99aabbccddeeff00
xmm_before:
  .zero 16
xmm_after:
  .zero 16
.balign 64
xsave_area:
  .zero 1024
mapping_base:
  .quad 0
operand_base:
  .quad 0

.section .rodata
success_token:
  .ascii "XRSTOR_HEADER_VALIDATION_OK\n"
.set success_token_len, .-success_token

.macro ARM_FAULT fault_label, after_label, code, addr
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  movl $\code, expected_si_code(%rip)
  movq \addr, %r11
  movq %r11, expected_si_addr(%rip)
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

.macro SNAPSHOT_STATE
  fnstcw x87_cw_before(%rip)
  stmxcsr mxcsr_before(%rip)
  movdqu %xmm0, xmm_before(%rip)
.endm

.macro CHECK_STATE_UNCHANGED
  fnstcw x87_cw_after(%rip)
  movzwl x87_cw_before(%rip), %eax
  cmpw x87_cw_after(%rip), %ax
  jne .Lfail
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  movdqu xmm_before(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %eax
  cmpl $0xffff, %eax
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

  # Capture an ordinary standard-format x87+SSE image.
  fninit
  fldcw x87_cw_image(%rip)
  ldmxcsr mxcsr_image(%rip)
  movdqu xmm_image(%rip), %xmm0
  movl $3, %eax
  xorl %edx, %edx
  xsave64 xsave_area(%rip)
  movl xsave_area+512(%rip), %eax
  andl $3, %eax
  cmpl $3, %eax
  jne .Lfail

  # A high bit in a reserved header word is #GP on every XSAVE-enabled CPU,
  # independent of whether that CPU supports AVX512 or later state components.
  # No component state may be committed while the header is rejected.
  movq xsave_area+528(%rip), %rax
  btsq $63, %rax
  movq %rax, xsave_area+528(%rip)
  fldcw x87_cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  SNAPSHOT_STATE
  movl $3, %eax
  xorl %edx, %edx
  ARM_FAULT .Lf_bad_header, .La_bad_header, SI_KERNEL, $0
  xrstor64 xsave_area(%rip)
.La_bad_header:
  CHECK_FAULT
  CHECK_STATE_UNCHANGED

  # A missing page at the XSAVE header must page-fault before any x87/SSE state
  # changes. Place the 64-byte-aligned operand so its header begins at a page
  # boundary, then unmap that header page.
  movl $SYS_mmap, %eax
  xorl %edi, %edi
  movl $8192, %esi
  movl $PROT_READ_WRITE, %edx
  movl $MAP_PRIVATE_ANON, %r10d
  movq $-1, %r8
  xorl %r9d, %r9d
  syscall
  cmpq $-4095, %rax
  jae .Lfail
  movq %rax, mapping_base(%rip)
  leaq 3584(%rax), %rdi
  movq %rdi, operand_base(%rip)
  leaq xsave_area(%rip), %rsi
  movl $64, %ecx
  cld
  rep movsq

  # On the native oracle used for this fixture, XRSTOR first touches the
  # XCOMP_BV qword at offset 520 when the header page is inaccessible.
  movq operand_base(%rip), %rax
  addq $520, %rax
  movq %rax, expected_si_addr(%rip)
  movl $SYS_munmap, %eax
  movq operand_base(%rip), %rdi
  addq $512, %rdi
  movl $4096, %esi
  syscall
  testq %rax, %rax
  jne .Lfail

  fldcw x87_cw_current(%rip)
  ldmxcsr mxcsr_current(%rip)
  movdqu xmm_current(%rip), %xmm0
  SNAPSHOT_STATE
  movl $3, %eax
  xorl %edx, %edx
  movq operand_base(%rip), %rdi
  ARM_FAULT .Lf_missing_header, .La_missing_header, SEGV_MAPERR, expected_si_addr(%rip)
  xrstor64 (%rdi)
.La_missing_header:
  CHECK_FAULT
  CHECK_STATE_UNCHANGED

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
  movl expected_si_code(%rip), %eax
  cmpl %eax, 8(%rsi)
  jne .Lhandler_fail
  movq expected_si_addr(%rip), %rax
  cmpq %rax, 16(%rsi)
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

.section .note.GNU-stack,"",@progbits
