# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # The pointer is at the guest task-address limit minus eight bytes, so a
  # 16-byte request overflows the valid numeric range.
  mov $318, %eax                  # __NR_getrandom
  movabs $0x0000fffffffffff8, %rdi
  mov $16, %esi
  mov $0x80000000, %edx           # invalid flags must win over bad address
  syscall
  cmp $-22, %rax                  # -EINVAL
  jne .Lbad_flags_order

  mov $318, %eax
  movabs $0x0000fffffffffff8, %rdi
  mov $16, %esi
  mov $4, %edx                    # GRND_INSECURE
  syscall
  cmp $-14, %rax                  # -EFAULT for the invalid numeric range
  jne .Lbad_range_result

  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lbad_flags_order:
  mov $11, %edi
  jmp .Lexit
.Lbad_range_result:
  mov $12, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .rodata
success_token:
  .ascii "GETRANDOM_RANGE_OK\n"
success_token_end:

.section .note.GNU-stack,"",@progbits
