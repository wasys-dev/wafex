# SPDX-License-Identifier: MIT
# A reserved LDMXCSR bit must raise #GP(0) before guest MXCSR changes.
# Function pointers are installed with RIP-relative LEA so this static PIE has
# no unresolved relocations.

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
valid_mxcsr:
  .long 0x1f80
reserved_mxcsr:
  .long 0x00011f80
mxcsr_before:
  .long 0
mxcsr_after:
  .long 0

.section .rodata
success_token:
  .ascii "LDMXCSR_RESERVED_GP_OK\n"
.set success_token_len, .-success_token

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

  # A valid value is accepted, and is the state that must survive the fault.
  ldmxcsr valid_mxcsr(%rip)
  stmxcsr mxcsr_before(%rip)

  movl $0, fault_seen(%rip)
  movl $0, handler_failure(%rip)
  leaq fault_site(%rip), %rax
  movq %rax, expected_rip(%rip)
  leaq after_fault(%rip), %rax
  movq %rax, resume_rip(%rip)
.global fault_site
fault_site:
  ldmxcsr reserved_mxcsr(%rip)
after_fault:
  cmpl $1, fault_seen(%rip)
  jne .Lfail
  cmpl $0, handler_failure(%rip)
  jne .Lfail

  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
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
