// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static -no-pie -Wl,--build-id=none \
//   test/fixtures/elf-getcpu.S -o /tmp/elf-getcpu
.global _start
.type _start,@function

.section .text
_start:
  movl $-1, cpu_out(%rip)
  movl $-1, node_out(%rip)

  # The cache pointer is ignored by Linux. A bad non-null value must not be
  # dereferenced by the Wasm adapter either.
  mov $309, %eax                       # SYS_getcpu
  lea cpu_out(%rip), %rdi
  lea node_out(%rip), %rsi
  mov $-1, %rdx
  syscall
  test %rax, %rax
  jne .Lfail_query
  cmpl $-1, cpu_out(%rip)
  je .Lfail_cpu_unchanged
  cmpl $-1, node_out(%rip)
  je .Lfail_node_unchanged

  # Both output pointers are optional.
  mov $309, %eax
  xor %edi, %edi
  xor %esi, %esi
  mov $-1, %rdx
  syscall
  test %rax, %rax
  jne .Lfail_null_outputs

  # Capture the current node separately, then verify that when the two guest
  # pointers alias, the later node copy is the final value at that address.
  # A few retries avoid failing if the process migrates between the two calls.
  mov $8, %r12d
.Lalias_retry:
  movl $-1, expected_node(%rip)
  mov $309, %eax
  xor %edi, %edi
  lea expected_node(%rip), %rsi
  mov $-1, %rdx
  syscall
  test %rax, %rax
  jne .Lfail_expected_node
  cmpl $-1, expected_node(%rip)
  je .Lfail_expected_node_unchanged

  movl $-1, alias_out(%rip)
  mov $309, %eax
  lea alias_out(%rip), %rdi
  mov %rdi, %rsi
  mov $-1, %rdx
  syscall
  test %rax, %rax
  jne .Lfail_alias
  mov alias_out(%rip), %eax
  cmp expected_node(%rip), %eax
  je .Lcheck_bad_pointer
  dec %r12d
  jnz .Lalias_retry
  jmp .Lfail_alias_order

.Lcheck_bad_pointer:
  # An invalid output address must report EFAULT as a negative errno.
  mov $309, %eax
  mov $-1, %rdi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_pointer

  mov $1, %eax                         # SYS_write
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_end-success, %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_query:
  mov $1, %edi
  jmp .Lexit
.Lfail_cpu_unchanged:
  mov $2, %edi
  jmp .Lexit
.Lfail_node_unchanged:
  mov $3, %edi
  jmp .Lexit
.Lfail_null_outputs:
  mov $4, %edi
  jmp .Lexit
.Lfail_expected_node:
  mov $5, %edi
  jmp .Lexit
.Lfail_expected_node_unchanged:
  mov $6, %edi
  jmp .Lexit
.Lfail_alias:
  mov $7, %edi
  jmp .Lexit
.Lfail_alias_order:
  mov $8, %edi
  jmp .Lexit
.Lfail_bad_pointer:
  mov $9, %edi
.Lexit:
  mov $60, %eax                         # SYS_exit
  syscall
.size _start, .-_start

.section .rodata
success:
  .ascii "getcpu: outputs, nulls, alias ordering and EFAULT pass\n"
success_end:

.section .bss
.balign 4
cpu_out:
  .long 0
node_out:
  .long 0
expected_node:
  .long 0
alias_out:
  .long 0

.section .note.GNU-stack,"",@progbits
