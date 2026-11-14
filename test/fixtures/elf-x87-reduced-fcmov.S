# SPDX-License-Identifier: MIT
.global _start
.text

_start:
  fninit

  # ST0 starts at 29.0 and ST1 at 17.0; CF=0 keeps ST0 unchanged.
  fldl value_a(%rip)
  fldl value_b(%rip)
  clc
  fcmovb %st(1), %st(0)
  fstpl result_cf0(%rip)
  fstp %st(0)
  movabs $0x403d000000000000, %rax
  cmpq result_cf0(%rip), %rax
  jne fail

  # CF=1 selects ST1 into ST0.
  fldl value_a(%rip)
  fldl value_b(%rip)
  stc
  fcmovb %st(1), %st(0)
  fstpl result_cf1(%rip)
  fstp %st(0)
  movabs $0x4031000000000000, %rax
  cmpq result_cf1(%rip), %rax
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
value_a:
  .quad 0x4031000000000000 # 17.0
value_b:
  .quad 0x403d000000000000 # 29.0
result_cf0:
  .quad 0
result_cf1:
  .quad 0

.section .note.GNU-stack,"",@progbits
