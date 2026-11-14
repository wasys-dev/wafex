# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-groups.S -o /tmp/elf-groups && /tmp/elf-groups
.section .text
.global _start
.type _start,@function
_start:
  # A zero-size query ignores even an invalid guest pointer.
  mov $115, %eax                 # __NR_getgroups
  xor %edi, %edi
  mov $-1, %rsi
  syscall
  test %rax, %rax
  js fail_query
  cmp $65536, %rax
  ja fail_query_count
  mov %eax, groups_count(%rip)

  # Copy the reported groups and preserve a sentinel immediately after them.
  mov groups_count(%rip), %eax
  lea groups_first(%rip), %rdi
  lea (%rdi,%rax,4), %rdi
  movl $0x6d5a39c7, (%rdi)
  mov $115, %eax
  mov groups_count(%rip), %edi
  lea groups_first(%rip), %rsi
  syscall
  cmp groups_count(%rip), %eax
  jne fail_first_count
  mov groups_count(%rip), %eax
  lea groups_first(%rip), %rdi
  lea (%rdi,%rax,4), %rdi
  cmpl $0x6d5a39c7, (%rdi)
  jne fail_first_tail

  # A second owned output must contain the same returned gid_t array.
  mov groups_count(%rip), %eax
  lea groups_second(%rip), %rdi
  lea (%rdi,%rax,4), %rdi
  movl $0x4b2e17d3, (%rdi)
  mov $115, %eax
  mov groups_count(%rip), %edi
  lea groups_second(%rip), %rsi
  syscall
  cmp groups_count(%rip), %eax
  jne fail_second_count
  mov groups_count(%rip), %ecx
  lea groups_first(%rip), %rsi
  lea groups_second(%rip), %rdi
  cld
  repe cmpsl
  jne fail_group_values
  mov groups_count(%rip), %eax
  lea groups_second(%rip), %rdi
  lea (%rdi,%rax,4), %rdi
  cmpl $0x4b2e17d3, (%rdi)
  jne fail_second_tail

  # A count above NGROUPS_MAX is legal; the kernel returns its actual group
  # count without requiring a correspondingly oversized host allocation.
  lea groups_large+262144(%rip), %rdi
  movl $0x21c4a86e, (%rdi)
  mov $115, %eax
  mov $65537, %edi
  lea groups_large(%rip), %rsi
  syscall
  cmp groups_count(%rip), %eax
  jne fail_large_count
  cmpl $0x21c4a86e, groups_large+262144(%rip)
  jne fail_large_tail

  # Negative counts are rejected before the pointer is inspected.
  mov $115, %eax
  mov $-1, %edi
  mov $-1, %rsi
  syscall
  cmp $-22, %rax                 # -EINVAL
  jne fail_negative_count

  # A high invalid address must fault if there are groups to copy. If the
  # process has no supplementary groups, Linux correctly leaves it untouched.
  mov groups_count(%rip), %edi
  test %edi, %edi
  jnz .Lbad_pointer_count_ready
  mov $1, %edi
.Lbad_pointer_count_ready:
  mov $115, %eax
  mov $-1, %rsi                 # UINT64_MAX, not a low sentinel address
  syscall
  cmpl $0, groups_count(%rip)
  je .Lexpect_empty_bad_pointer
  cmp $-14, %rax                # -EFAULT from the checked guest copy
  jne fail_bad_pointer
  jmp .Lsuccess
.Lexpect_empty_bad_pointer:
  test %rax, %rax
  jne fail_bad_pointer

.Lsuccess:
  mov $1, %eax                  # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                 # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_query:            mov $21, %edi; jmp .Lfail
fail_query_count:      mov $22, %edi; jmp .Lfail
fail_first_count:      mov $23, %edi; jmp .Lfail
fail_first_tail:       mov $24, %edi; jmp .Lfail
fail_second_count:     mov $25, %edi; jmp .Lfail
fail_group_values:     mov $26, %edi; jmp .Lfail
fail_second_tail:      mov $27, %edi; jmp .Lfail
fail_large_count:      mov $28, %edi; jmp .Lfail
fail_large_tail:       mov $29, %edi; jmp .Lfail
fail_negative_count:   mov $30, %edi; jmp .Lfail
fail_bad_pointer:      mov $31, %edi
.Lfail:
  mov %edi, %r12d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r12d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "GROUPS_OK\n"
success_message_end:
failure_message:
  .ascii "GROUPS_FAIL\n"
failure_message_end:

.section .bss
.align 16
groups_first:
  .skip 262148
groups_second:
  .skip 262148
groups_large:
  .skip 262148
groups_count:
  .long 0
