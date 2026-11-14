# SPDX-License-Identifier: MIT
# Build with:
#   as --32 test/fixtures/elf-fcntl-setfl32.S -o /tmp/elf-fcntl-setfl32.o
#   ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-fcntl-setfl32 /tmp/elf-fcntl-setfl32.o
#   /tmp/elf-fcntl-setfl32
.section .text
.global _start
.type _start, @function
_start:
  # Start from a known file state.
  movl $10, %eax                 # __NR_unlink
  movl $path, %ebx
  int $0x80

  movl $5, %eax                  # __NR_open
  movl $path, %ebx
  movl $0x242, %ecx              # O_CREAT | O_TRUNC | O_RDWR
  movl $0600, %edx
  int $0x80
  testl %eax, %eax
  js .Lopen_failed
  movl %eax, %esi

  # F_SETFL through fcntl, followed by F_GETFL.
  movl $55, %eax                 # __NR_fcntl
  movl %esi, %ebx
  movl $4, %ecx                  # F_SETFL
  movl $0x400, %edx              # O_APPEND
  int $0x80
  testl %eax, %eax
  js .Lsetfl_failed

  movl $55, %eax
  movl %esi, %ebx
  movl $3, %ecx                  # F_GETFL
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lgetfl_set_failed
  testl $0x400, %eax
  jz .Lappend_not_set

  # Clear O_APPEND through fcntl64 and verify through fcntl64 as well.
  movl $221, %eax                # __NR_fcntl64
  movl %esi, %ebx
  movl $4, %ecx                  # F_SETFL
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lclear_failed

  movl $221, %eax
  movl %esi, %ebx
  movl $3, %ecx                  # F_GETFL
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lgetfl_clear_failed
  testl $0x400, %eax
  jnz .Lappend_not_cleared

  movl $6, %eax                  # __NR_close
  movl %esi, %ebx
  int $0x80
  movl $10, %eax                 # __NR_unlink
  movl $path, %ebx
  int $0x80

  movl $4, %eax                  # __NR_write
  movl $1, %ebx
  movl $success_message, %ecx
  movl $(success_message_end-success_message), %edx
  int $0x80
  movl $1, %eax                  # __NR_exit
  movl $7, %ebx
  int $0x80
  ud2

.Lopen_failed:          movl $21, %ebx; jmp .Lexit
.Lsetfl_failed:         movl $22, %ebx; jmp .Lclose_exit
.Lgetfl_set_failed:     movl $23, %ebx; jmp .Lclose_exit
.Lappend_not_set:       movl $24, %ebx; jmp .Lclose_exit
.Lclear_failed:         movl $25, %ebx; jmp .Lclose_exit
.Lgetfl_clear_failed:   movl $26, %ebx; jmp .Lclose_exit
.Lappend_not_cleared:   movl $27, %ebx
.Lclose_exit:
  pushl %ebx
  movl $6, %eax
  movl %esi, %ebx
  int $0x80
  popl %ebx
.Lexit:
  movl $1, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
path:
  .asciz "/tmp/fex-fcntl-setfl32.tmp"
success_message:
  .ascii "FCNTL_SETFL32_OK\n"
success_message_end:

.section .note.GNU-stack,"",@progbits
