# SPDX-License-Identifier: MIT
# FXRSTOR must reject reserved MXCSR bits before changing the guest x87/SSE
# state. This static PIE installs its handler without absolute relocations.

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
mxcsr_a:
  .long 0x1f80
mxcsr_invalid:
  .long 0x00011f80
mxcsr_b:
  .long 0x3f80
mxcsr_before:
  .long 0
mxcsr_after:
  .long 0
x87_cw_a:
  .word 0x037f
x87_cw_b:
  .word 0x077f
x87_cw_before:
  .word 0
x87_cw_after:
  .word 0
.word 0
fault_expect_addr:
  .quad 0
first_page_base:
  .quad 0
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
unmapped_page:
  .quad 0

.section .rodata
success_token:
  .ascii "FXRSTOR_MXCSR_GP_OK\n"
.set success_token_len, .-success_token

.macro ARM_FAULT fault_label, after_label, code, address
  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  movl $\code, expected_si_code(%rip)
  movq \address, %r11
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
  stmxcsr mxcsr_before(%rip)
  fnstcw x87_cw_before(%rip)
  movdqu %xmm0, xmm_before(%rip)
.endm

.macro CHECK_STATE_UNCHANGED
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  fnstcw x87_cw_after(%rip)
  movzwl x87_cw_before(%rip), %eax
  cmpw x87_cw_after(%rip), %ax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  leaq xmm_after(%rip), %rsi
  leaq xmm_before(%rip), %rdi
  movl $2, %ecx
  cld
  repe cmpsq
  jne .Lfail
.endm

.section .text
.global _start
.type _start,@function
_start:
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

  # Capture a valid state with a distinctive x87 control word, MXCSR, and XMM0.
  fldcw x87_cw_a(%rip)
  ldmxcsr mxcsr_a(%rip)
  movdqu xmm_a(%rip), %xmm0
  fxsave64 fx_area(%rip)
  movl mxcsr_invalid(%rip), %eax
  movl %eax, fx_area+24(%rip)

  # Invalid MXCSR bits must fault before any saved x87/SSE state is committed.
  fldcw x87_cw_b(%rip)
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  SNAPSHOT_STATE
  ARM_FAULT .Lf_bad_mxcsr, .La_bad_mxcsr, SI_KERNEL, $0
  fxrstor64 fx_area(%rip)
.La_bad_mxcsr:
  CHECK_FAULT
  CHECK_STATE_UNCHANGED

  # The same aligned image succeeds after restoring a valid MXCSR value.
  movl mxcsr_a(%rip), %eax
  movl %eax, fx_area+24(%rip)
  fldcw x87_cw_b(%rip)
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  fxrstor64 fx_area(%rip)
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_a(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  fnstcw x87_cw_after(%rip)
  movzwl x87_cw_a(%rip), %eax
  cmpw x87_cw_after(%rip), %ax
  jne .Lfail
  movdqu %xmm0, xmm_after(%rip)
  leaq xmm_after(%rip), %rsi
  leaq xmm_a(%rip), %rdi
  movl $2, %ecx
  cld
  repe cmpsq
  jne .Lfail

  # Allocate two pages, place the operand across their boundary, store an
  # invalid MXCSR in the readable first page, then remove the second page.
  # Native FXRSTOR reports the full operand's first inaccessible byte before
  # examining the reserved MXCSR bit.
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
  movq %rax, first_page_base(%rip)
  leaq 4064(%rax), %rdi
  movq %rdi, unmapped_page(%rip)
  movl mxcsr_invalid(%rip), %ecx
  movl %ecx, 24(%rdi)
  leaq 511(%rdi), %rax
  movq %rax, fault_expect_addr(%rip)
  leaq 32(%rdi), %rdi
  movl $SYS_munmap, %eax
  movl $4096, %esi
  syscall
  testq %rax, %rax
  jne .Lfail

  # The last-byte probe and MXCSR load are both within the FXRSTOR operand.
  fldcw x87_cw_b(%rip)
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  SNAPSHOT_STATE
  movq unmapped_page(%rip), %rdi
  ARM_FAULT .Lf_bad_memory, .La_bad_memory, SEGV_MAPERR, fault_expect_addr(%rip)
  fxrstor64 (%rdi)
.La_bad_memory:
  CHECK_FAULT
  CHECK_STATE_UNCHANGED

  # Remove the first page instead. The base-byte preflight must fault before
  # the readable second page or MXCSR can affect guest state.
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
  movq %rax, first_page_base(%rip)
  leaq 4064(%rax), %rdi
  movq %rdi, unmapped_page(%rip)
  movq %rdi, fault_expect_addr(%rip)
  movl $SYS_munmap, %eax
  movq first_page_base(%rip), %rdi
  movl $4096, %esi
  syscall
  testq %rax, %rax
  jne .Lfail

  fldcw x87_cw_b(%rip)
  ldmxcsr mxcsr_b(%rip)
  movdqu xmm_b(%rip), %xmm0
  SNAPSHOT_STATE
  movq unmapped_page(%rip), %rdi
  ARM_FAULT .Lf_bad_first_page, .La_bad_first_page, SEGV_MAPERR, fault_expect_addr(%rip)
  fxrstor64 (%rdi)
.La_bad_first_page:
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
