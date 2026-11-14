// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-scheduler-attributes.S -o /tmp/elf-scheduler-attributes
.global _start
.type _start,@function

.section .data
.balign 8
attr_full:
  .zero 56
attr_old:
  .fill 64, 1, 0xa5
attr_future:
  .fill 64, 1, 0
attr_nonzero_tail:
  .fill 64, 1, 0
attr_oversize:
  .zero 4097

.section .rodata
pass_token:
  .ascii "SCHED_ATTR_COPY_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // Query the current task using the complete v1 wire size.
  xor %edi, %edi               // pid 0: current task
  lea attr_full(%rip), %rsi
  mov $56, %edx
  xor %r10d, %r10d
  mov $315, %eax               // __NR_sched_getattr
  syscall
  test %rax, %rax
  jne .Lfail_get_full
  cmpl $56, attr_full(%rip)
  jne .Lfail_full_size

  // An older 48-byte caller receives only the v0 prefix and its requested
  // size. Bytes after the requested structure must remain untouched.
  xor %edi, %edi
  lea attr_old(%rip), %rsi
  mov $48, %edx
  xor %r10d, %r10d
  mov $315, %eax
  syscall
  test %rax, %rax
  jne .Lfail_get_old
  cmpl $48, attr_old(%rip)
  jne .Lfail_old_size
  cmpb $0xa5, attr_old+48(%rip)
  jne .Lfail_old_tail

  // A larger caller gets zeroed bytes beyond the kernel's known v1 struct.
  xor %edi, %edi
  lea attr_future(%rip), %rsi
  mov $64, %edx
  xor %r10d, %r10d
  mov $315, %eax
  syscall
  test %rax, %rax
  jne .Lfail_get_future
  cmpl $56, attr_future(%rip)
  jne .Lfail_future_size
  cmpq $0, attr_future+56(%rip)
  jne .Lfail_future_tail

  // The x86 guest ABI caps the advertised structure size at its 4 KiB page,
  // even though the Wasm host uses a larger page size.
  xor %edi, %edi
  lea attr_oversize(%rip), %rsi
  mov $4097, %edx
  xor %r10d, %r10d
  mov $315, %eax
  syscall
  cmp $-22, %rax               // -EINVAL
  jne .Lfail_get_oversize

  // Reapply the queried attributes to this task itself. This keeps its
  // existing policy and priority unchanged while exercising the set path.
  xor %edi, %edi
  lea attr_full(%rip), %rsi
  xor %edx, %edx
  mov $314, %eax               // __NR_sched_setattr
  syscall
  test %rax, %rax
  jne .Lfail_set_same

  // A future-sized input with a zero extension is accepted, and the raw
  // syscall receives only the fixed owned v1 structure.
  movl $64, attr_future(%rip)
  xor %edi, %edi
  lea attr_future(%rip), %rsi
  xor %edx, %edx
  mov $314, %eax
  syscall
  test %rax, %rax
  jne .Lfail_set_zero_tail

  // An unknown nonzero tail is E2BIG, and sched_copy_attr reports the
  // kernel's required known size through the input size field.
  movl $64, attr_nonzero_tail(%rip)
  movb $1, attr_nonzero_tail+56(%rip)
  xor %edi, %edi
  lea attr_nonzero_tail(%rip), %rsi
  xor %edx, %edx
  mov $314, %eax
  syscall
  cmp $-7, %rax                // -E2BIG
  jne .Lfail_set_tail
  cmpl $56, attr_nonzero_tail(%rip)
  jne .Lfail_set_tail_size

  movl $4097, attr_oversize(%rip)
  xor %edi, %edi
  lea attr_oversize(%rip), %rsi
  xor %edx, %edx
  mov $314, %eax
  syscall
  cmp $-7, %rax                // -E2BIG
  jne .Lfail_set_oversize
  cmpl $56, attr_oversize(%rip)
  jne .Lfail_set_oversize_size

  mov $1, %eax                 // __NR_write
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write
  mov $60, %eax                // __NR_exit
  mov $7, %edi
  syscall

.Lfail_get_full:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_full_size:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_get_old:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_old_size:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_old_tail:
  mov $5, %edi
  jmp .Lexit_failure
.Lfail_get_future:
  mov $6, %edi
  jmp .Lexit_failure
.Lfail_future_size:
  mov $7, %edi
  jmp .Lexit_failure
.Lfail_future_tail:
  mov $8, %edi
  jmp .Lexit_failure
.Lfail_get_oversize:
  mov $9, %edi
  jmp .Lexit_failure
.Lfail_set_same:
  mov $10, %edi
  jmp .Lexit_failure
.Lfail_set_zero_tail:
  mov $11, %edi
  jmp .Lexit_failure
.Lfail_set_tail:
  mov $12, %edi
  jmp .Lexit_failure
.Lfail_set_tail_size:
  mov $13, %edi
  jmp .Lexit_failure
.Lfail_set_oversize:
  mov $14, %edi
  jmp .Lexit_failure
.Lfail_set_oversize_size:
  mov $15, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $16, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
