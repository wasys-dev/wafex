# SPDX-License-Identifier: MIT
# Multiple call sites share a callee. The popped return address must still
# select the exact continuation, including a deliberately changed address.
.text
.global _start
_start:
  # Seed the callee as a multiblock branch target even on hosts where
  # the frontend does not discover direct CALL targets automatically.
  # A valid Linux process always has a nonzero stack pointer.
  test %rsp, %rsp
  jz .Lleaf
  xor %eax, %eax
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  call .Lleaf
  cmp $12, %eax
  jne .Lfail
  call .Lrewrite
  jmp .Lfail
.Lland:
  cmp $12, %eax
  jne .Lfail
  mov $1, %eax
  mov $1, %edi
  lea .Lmessage(%rip), %rsi
  mov $14, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.Lleaf:
  inc %eax
  ret
.Lrewrite:
  lea .Lland(%rip), %rdx
  mov %rdx, (%rsp)
  ret
.Lfail:
  mov $60, %eax
  mov $1, %edi
  syscall

.section .rodata
.Lmessage:
  .ascii "CALL_FANIN_OK\n"
.section .note.GNU-stack,"",@progbits
