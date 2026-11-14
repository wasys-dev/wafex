# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  # A byte divide has a 16-bit AX dividend. The following cases deliberately
  # consume only one half of AX after DIV so the other IR result may be dead.
  movw $1000, %ax
  movb $10, %bl
  divb %bl
  cmpb $100, %al
  jne fail

  movw $1001, %ax
  movb $10, %bl
  divb %bl
  cmpb $1, %ah
  jne fail

  # Unsigned and signed 32-bit dividends formed from DX:AX exercise masking
  # and sign extension of both 16-bit halves.
  movw $1, %dx
  xorw %ax, %ax
  movw $3, %cx
  divw %cx
  cmpw $0x5555, %ax
  jne fail
  cmpw $1, %dx
  jne fail

  movw $0xfffe, %dx
  movw $0x7960, %ax
  movw $7, %cx
  idivw %cx
  cmpw $-14285, %ax
  jne fail
  cmpw $-5, %dx
  jne fail

  # Recover from #DE to confirm the nonzero-divisor check remains observable
  # even when the outputs are not consumed.
  leaq divide_fault_action(%rip), %rdi
  leaq divide_fault_handler(%rip), %rax
  movq %rax, 0(%rdi)
  movq $0x04000000, 8(%rdi) # SA_RESTORER
  leaq divide_fault_restorer(%rip), %rax
  movq %rax, 16(%rdi)
  movq $0, 24(%rdi)
  movl $13, %eax             # rt_sigaction
  movl $8, %edi              # SIGFPE
  leaq divide_fault_action(%rip), %rsi
  xorl %edx, %edx
  movl $8, %r10d
  syscall
  testq %rax, %rax
  js fail

  movw $1, %ax
  xorw %dx, %dx
  xorw %bx, %bx
faulting_divide:
  divw %bx
after_faulting_divide:
  cmpb $1, divide_fault_seen(%rip)
  jne fail

  movl $7, %edi
  jmp exit
fail:
  movl $1, %edi
exit:
  movl $60, %eax
  syscall

divide_fault_handler:
  movb $1, divide_fault_seen(%rip)
  leaq after_faulting_divide(%rip), %rax
  movq %rax, 168(%rdx)       # ucontext_t.gregs[REG_RIP]
  ret

divide_fault_restorer:
  movl $15, %eax             # rt_sigreturn
  syscall

.bss
.align 8
divide_fault_action:
  .zero 32
divide_fault_seen:
  .byte 0

.section .note.GNU-stack,"",@progbits
