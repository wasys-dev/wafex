# SPDX-License-Identifier: MIT
# Tiny native/Linux x86-64 regression for narrow DIV/IDIV behavior.
# Build and run with:
#   cc -nostdlib -static -no-pie -Wl,--build-id=none test/division-narrow-regression.S -o /tmp/division-narrow-regression
#   /tmp/division-narrow-regression

.global _start
.text
_start:
  # Unsigned byte quotient 255 is the exact non-faulting boundary.
  movw $2550, %ax
  movb $10, %bl
  divb %bl
  cmpb $255, %al
  jne fail
  testb %ah, %ah
  jne fail

  # A second byte divide consumes only the remainder; the quotient is dead.
  movw $1001, %ax
  movb $10, %bl
  divb %bl
  cmpb $1, %ah
  jne fail

  # Signed byte division truncates toward zero; remainder follows dividend.
  movw $-100, %ax
  movb $7, %bl
  idivb %bl
  cmpb $-14, %al
  jne fail
  cmpb $-2, %ah
  jne fail

  # Install an SA_SIGINFO handler so each #DE can verify exact saved RIP,
  # Linux si_code, and that SIGRETURN resumes after the faulting instruction.
  leaq fault_action(%rip), %rdi
  leaq fault_handler(%rip), %rax
  movq %rax, 0(%rdi)
  movq $0x04000004, 8(%rdi) # SA_RESTORER | SA_SIGINFO
  leaq fault_restorer(%rip), %rax
  movq %rax, 16(%rdi)
  movq $0, 24(%rdi)
  movl $13, %eax             # rt_sigaction
  movl $8, %edi              # SIGFPE
  leaq fault_action(%rip), %rsi
  xorl %edx, %edx
  movl $8, %r10d
  syscall
  testq %rax, %rax
  js fail

  # AX / 10 is 256, so DIV r/m8 must fault and leave AX unchanged.
  movw $2560, %ax
  movb $10, %bl
fault_divb_overflow:
  divb %bl
after_divb_overflow:
  cmpw $2560, %ax
  jne fail
  cmpb $1, seen_divb(%rip)
  jne fail
  cmpl $1, fault_code(%rip) # Linux FPE_INTDIV
  jne fail

  # AX is -32768 as a signed word, so its quotient by 1 does not fit a byte.
  movw $0x8000, %ax
  movb $1, %bl
fault_idivb_overflow:
  idivb %bl
after_idivb_overflow:
  cmpw $0x8000, %ax
  jne fail
  cmpb $1, seen_idivb(%rip)
  jne fail
  cmpl $1, fault_code(%rip)
  jne fail

  # DIVW with the quotient register dead: consume only the remainder.
  xorw %dx, %dx
  movw $1001, %ax
  movw $10, %cx
  divw %cx
  cmpw $1, %dx
  jne fail

  # With divisor 65535, dividend 0xfffeffff is one below
  # divisor * 2^16: quotient 65535 is valid and remainder is 65534.
  movw $0xfffe, %dx
  movw $0xffff, %ax
  movw $0xffff, %cx
  divw %cx
  cmpw $0xfffe, %dx
  jne fail

  # The exact threshold 0xffff0000 gives quotient 65536 and must #DE.
  movw $0xffff, %dx
  xorw %ax, %ax
  movw $0xffff, %cx
fault_divw_overflow:
  divw %cx
after_divw_overflow:
  cmpw $0, %ax
  jne fail
  cmpw $0xffff, %dx
  jne fail
  cmpb $1, seen_divw(%rip)
  jne fail
  cmpl $1, fault_code(%rip)
  jne fail

  # DIVL with only the remainder live, first for an ordinary dividend.
  xorl %edx, %edx
  movl $1001, %eax
  movl $10, %ecx
  divl %ecx
  cmpl $1, %edx
  jne fail

  # UINT32_MAX * 2^32 - 1 is the last dividend whose quotient by
  # UINT32_MAX fits in 32 bits. Its remainder is UINT32_MAX - 1.
  movl $0xfffffffe, %edx
  movl $0xffffffff, %eax
  movl $0xffffffff, %ecx
  divl %ecx
  cmpl $0xfffffffe, %edx
  jne fail

  # At the exact threshold 0xffffffff00000000, the quotient is 2^32.
  # This also catches an accidental 32-bit wrap in divisor << 32.
  movl $0xffffffff, %edx
  xorl %eax, %eax
  movl $0xffffffff, %ecx
fault_divl_overflow:
  divl %ecx
after_divl_overflow:
  cmpl $0, %eax
  jne fail
  cmpl $0xffffffff, %edx
  jne fail
  cmpb $1, seen_divl(%rip)
  jne fail
  cmpl $1, fault_code(%rip)
  jne fail

  # +32768 likewise overflows a signed 16-bit quotient.
  xorw %dx, %dx
  movw $0x8000, %ax
  movw $1, %cx
fault_idivw_overflow:
  idivw %cx
after_idivw_overflow:
  cmpw $0x8000, %ax
  jne fail
  cmpw $0, %dx
  jne fail
  cmpb $1, seen_idivw(%rip)
  jne fail
  cmpl $1, fault_code(%rip)
  jne fail

  # The negative signed endpoint is valid and has zero remainder.
  movw $-1, %dx
  movw $0x8000, %ax
  movw $1, %cx
  idivw %cx
  cmpw $0x8000, %ax
  jne fail
  testw %dx, %dx
  jne fail

  xorl %edi, %edi
  jmp exit

fail:
  movl $1, %edi
exit:
  movl $60, %eax
  syscall

fault_handler:
  movl 8(%rsi), %eax       # siginfo_t.si_code
  movl %eax, fault_code(%rip)
  movq 168(%rdx), %rax     # ucontext.gregs[REG_RIP]

  leaq fault_divb_overflow(%rip), %rcx
  cmpq %rcx, %rax
  je resume_divb
  leaq fault_idivb_overflow(%rip), %rcx
  cmpq %rcx, %rax
  je resume_idivb
  leaq fault_divw_overflow(%rip), %rcx
  cmpq %rcx, %rax
  je resume_divw
  leaq fault_divl_overflow(%rip), %rcx
  cmpq %rcx, %rax
  je resume_divl
  leaq fault_idivw_overflow(%rip), %rcx
  cmpq %rcx, %rax
  je resume_idivw

  movl $1, %edi
  movl $60, %eax
  syscall
  ud2

resume_divb:
  movb $1, seen_divb(%rip)
  leaq after_divb_overflow(%rip), %rax
  movq %rax, 168(%rdx)
  ret
resume_idivb:
  movb $1, seen_idivb(%rip)
  leaq after_idivb_overflow(%rip), %rax
  movq %rax, 168(%rdx)
  ret
resume_divw:
  movb $1, seen_divw(%rip)
  leaq after_divw_overflow(%rip), %rax
  movq %rax, 168(%rdx)
  ret
resume_divl:
  movb $1, seen_divl(%rip)
  leaq after_divl_overflow(%rip), %rax
  movq %rax, 168(%rdx)
  ret
resume_idivw:
  movb $1, seen_idivw(%rip)
  leaq after_idivw_overflow(%rip), %rax
  movq %rax, 168(%rdx)
  ret

fault_restorer:
  movl $15, %eax           # rt_sigreturn
  syscall

.bss
.align 8
fault_action:
  .zero 32
fault_code:
  .long 0
seen_divb:
  .byte 0
seen_idivb:
  .byte 0
seen_divw:
  .byte 0
seen_divl:
  .byte 0
seen_idivw:
  .byte 0

.section .note.GNU-stack,"",@progbits
