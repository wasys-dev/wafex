# SPDX-License-Identifier: MIT
.global _start
.text

.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ RT_SIGACTION, 13
.equ RT_SIGRETURN, 15
.equ EXIT, 60
.equ WRITE, 1
.equ UCONTEXT_RIP, 168
.equ UCONTEXT_ERR, 192
.equ UCONTEXT_TRAPNO, 200
.equ UCONTEXT_CR2, 216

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

  # A user-mode read from address zero should deliver #PF, error=4, CR2=0.
  movl $1, stage(%rip)
  xor %eax, %eax
.Lfaulting_load:
  mov (%rax), %rax
.Lrecover_page_fault:
  cmpl $1, handler_count(%rip)
  jne .Lfail
  cmpl $0, handler_failed(%rip)
  jne .Lfail

  # CMPXCHG16B requires a 16-byte aligned operand. The address is deliberately
  # misaligned so Linux reports the resulting #GP as SIGSEGV/SI_KERNEL.
  movl $2, stage(%rip)
  lea gp_operand+1(%rip), %rsi
  xor %eax, %eax
  xor %edx, %edx
  xor %ebx, %ebx
  xor %ecx, %ecx
.Lfaulting_cmpxchg:
  cmpxchg16b (%rsi)
.Lrecover_general_protection:
  cmpl $2, handler_count(%rip)
  jne .Lfail
  cmpl $0, handler_failed(%rip)
  jne .Lfail

  mov $WRITE, %rax
  mov $1, %rdi
  lea success_token(%rip), %rsi
  mov $success_token_end-success_token, %rdx
  syscall
  mov $EXIT, %rax
  mov $7, %rdi
  syscall

.Lfail:
  mov $WRITE, %rax
  mov $1, %rdi
  lea failure_token(%rip), %rsi
  mov $failure_token_end-failure_token, %rdx
  syscall
  mov $EXIT, %rax
  mov $1, %rdi
  syscall

.type sigsegv_handler,@function
sigsegv_handler:
  incl handler_count(%rip)
  cmpl $SIGSEGV, %edi
  jne .Lhandler_bad
  movl stage(%rip), %ecx
  cmpl $1, %ecx
  je .Lcheck_page_fault
  cmpl $2, %ecx
  je .Lcheck_general_protection
  jmp .Lhandler_bad

.Lcheck_page_fault:
  lea .Lfaulting_load(%rip), %rax
  cmp %rax, UCONTEXT_RIP(%rdx)
  jne .Lhandler_bad
  cmpl $1, 8(%rsi)                 # si_code == SEGV_MAPERR
  jne .Lhandler_bad
  cmpq $0, 16(%rsi)                # si_addr == 0
  jne .Lhandler_bad
  cmpq $4, UCONTEXT_ERR(%rdx)     # user read, non-present page
  jne .Lhandler_bad
  cmpl $14, UCONTEXT_TRAPNO(%rdx) # #PF
  jne .Lhandler_bad
  cmpq $0, UCONTEXT_CR2(%rdx)
  jne .Lhandler_bad
  lea .Lrecover_page_fault(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret

.Lcheck_general_protection:
  lea .Lfaulting_cmpxchg(%rip), %rax
  cmp %rax, UCONTEXT_RIP(%rdx)
  jne .Lhandler_bad
  cmpl $128, 8(%rsi)               # si_code == SI_KERNEL
  jne .Lhandler_bad
  cmpq $0, 16(%rsi)                # kernel reports no userspace address for #GP
  jne .Lhandler_bad
  cmpl $13, UCONTEXT_TRAPNO(%rdx) # #GP
  jne .Lhandler_bad
  lea .Lrecover_general_protection(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret

.Lhandler_bad:
  movl $1, handler_failed(%rip)
  cmpl $1, stage(%rip)
  jne .Lhandler_recover_gp
  lea .Lrecover_page_fault(%rip), %rax
  jmp .Lhandler_set_rip
.Lhandler_recover_gp:
  lea .Lrecover_general_protection(%rip), %rax
.Lhandler_set_rip:
  mov %rax, UCONTEXT_RIP(%rdx)
  ret
.size sigsegv_handler, .-sigsegv_handler

.type signal_restorer,@function
signal_restorer:
  mov $RT_SIGRETURN, %rax
  syscall
  ud2
.size signal_restorer, .-signal_restorer

.section .rodata
success_token:
  .ascii "MEMORY_FAULTS_OK\n"
success_token_end:
failure_token:
  .ascii "MEMORY_FAULTS_FAIL\n"
failure_token_end:

.section .data
.balign 8
sigsegv_action:
  .zero 32
stage:
  .long 0
handler_count:
  .long 0
handler_failed:
  .long 0
.balign 16
gp_operand:
  .quad 0x0123456789abcdef
  .quad 0xfedcba9876543210

.section .note.GNU-stack,"",@progbits
