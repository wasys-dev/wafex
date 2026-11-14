# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-x87-load-stack.S -o /tmp/elf-x87-load-stack && /tmp/elf-x87-load-stack
.global _start
.section .text
_start:
  mov $0x12345678, %rbp
  mov %rsp, %r15
  lea f80_low(%rip), %rdi
  xor %esi, %esi
  xor %edx, %edx
  call .Lload_argument
  cmp %r15, %rsp
  jne .Lstack_failed
  cmp $0x12345678, %rbp
  jne .Lstack_failed

  fstpt f80_result(%rip)
  mov f80_result(%rip), %rax
  movabs $0x8000000000000000, %rdx
  cmp %rdx, %rax
  jne .Lvalue_failed
  cmpw $0x3fff, f80_result+8(%rip)
  jne .Lvalue_failed

  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lstack_failed:
  lea stack_token(%rip), %rsi
  mov $stack_token_len, %edx
  mov $1, %r10d
  jmp .Lwrite_failure
.Lvalue_failed:
  lea value_token(%rip), %rsi
  mov $value_token_len, %edx
  mov $2, %r10d
.Lwrite_failure:
  mov $1, %eax
  mov $1, %edi
  syscall
  mov $60, %eax
  mov %r10d, %edi
  syscall

.Lload_argument:
  push %rbp
  add $0x3fff, %si
  shl $15, %edx
  and $0x7fff, %si
  or %edx, %esi
  mov %rsp, %rbp
  mov %si, -8(%rbp)
  mov (%rdi), %rax
  mov %rax, -16(%rbp)
  fldt -16(%rbp)
  pop %rbp
  ret

.section .rodata
success_token: .ascii "X87_LOAD_STACK_OK\n"
.set success_token_len, .-success_token
stack_token: .ascii "X87_LOAD_STACK_FAIL\n"
.set stack_token_len, .-stack_token
value_token: .ascii "X87_LOAD_VALUE_FAIL\n"
.set value_token_len, .-value_token

.section .data
.balign 16
f80_low: .quad 0x8000000000000000

.section .bss
.balign 16
f80_result: .zero 16
