# SPDX-License-Identifier: MIT
.text
.global _start
_start:
  fninit
  ldmxcsr sse_up(%rip)
  fldcw x87_down(%rip)
  fldl value(%rip)
  fistpl result(%rip)
  cmpl $1, result(%rip)
  jne fail
  stmxcsr observed(%rip)
  cmpl $0x5f80, observed(%rip)
  jne fail

  movsd value(%rip), %xmm0
  cvtsd2si %xmm0, %eax
  cmp $2, %eax
  jne fail

  fldcw x87_up(%rip)
  fldl value(%rip)
  fisttpl result(%rip)
  cmpl $1, result(%rip)
  jne fail
  stmxcsr observed(%rip)
  mov observed(%rip), %eax
  and $0xe040, %eax
  cmp $0x4000, %eax
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.data
.balign 8
value: .quad 0x3ff8000000000000
sse_up: .long 0x5f80
observed: .long 0
result: .long 0
x87_down: .short 0x077f
x87_up: .short 0x0b7f
.section .note.GNU-stack,"",@progbits
