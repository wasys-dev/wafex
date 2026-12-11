# SPDX-License-Identifier: MIT
# Exercise cooperative dispatcher exits across a guest loop backedge. The
# first instructions at `loop` check CF and ZF left by the prior iteration.
.global _start
.text
_start:
  mov $200, %ecx
  cmp $0, %ecx

loop:
  jz fail
  jc fail
  dec %ecx
  jnz loop

  # The terminating DEC must leave ZF=1 and CF=0.
  jnz fail
  jc fail

  # A single conditional backedge with a fallthrough exit crosses several
  # dispatch budgets. DEC must preserve the incoming carry across re-entry.
  mov $100000, %ecx
  stc
.Lself:
  dec %ecx
  jnz .Lself
  jnc fail
  jnz fail

  mov $1, %edi
  lea message(%rip), %rsi
  mov $(message_end-message), %edx
  mov $1, %eax
  syscall

  xor %edi, %edi
  mov $60, %eax
  syscall

fail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .rodata
message:
  .ascii "cooperative loop ok\n"
message_end:

.section .note.GNU-stack,"",@progbits
