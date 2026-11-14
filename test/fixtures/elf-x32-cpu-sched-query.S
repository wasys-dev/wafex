# SPDX-License-Identifier: MIT
# x32 getcpu and scheduler-attribute wire ABI smoke test.
# Build with: clang-18 -m32 -nostdlib -static -Wl,-m,elf_i386 -Wl,-e,_start \
#   test/fixtures/elf-x32-cpu-sched-query.S -o /tmp/elf-x32-cpu-sched-query

.section .text
.global _start
.type _start,@function
_start:
  movl $-1, cpu_out
  movl $-1, node_out

  mov $318, %eax                    # i386 __NR_getcpu
  mov $cpu_out, %ebx
  mov $node_out, %ecx
  mov $-1, %edx                     # cache is ignored by the kernel ABI
  int $0x80
  test %eax, %eax
  jne fail_getcpu
  cmpl $-1, cpu_out
  je fail_cpu_unchanged
  cmpl $-1, node_out
  je fail_node_unchanged

  # Both output pointers are optional; the third argument is ignored.
  mov $318, %eax
  xor %ebx, %ebx
  xor %ecx, %ecx
  mov $-1, %edx
  int $0x80
  test %eax, %eax
  jne fail_getcpu_null

  # The first output is committed before a fault on the second output.
  movl $-1, cpu_out
  mov $318, %eax
  mov $cpu_out, %ebx
  mov $-1, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-14, %eax                    # EFAULT from the node copyout
  jne fail_getcpu_partial_error
  cmpl $-1, cpu_out
  je fail_getcpu_partial_cpu

  # sched_getattr exposes the common 56-byte x86 sched_attr wire layout.
  # The extra requested bytes are zero-filled by the guest adapter.
  mov $352, %eax                    # i386 __NR_sched_getattr
  xor %ebx, %ebx                    # pid 0: current thread
  mov $sched_attr, %ecx
  mov $60, %edx
  xor %esi, %esi                    # flags 0
  int $0x80
  test %eax, %eax
  jne fail_getattr
  cmpl $56, sched_attr
  jne fail_getattr_size
  cmpl $0, sched_attr+56
  jne fail_getattr_tail

  # A size below SCHED_ATTR_SIZE_VER0 is rejected before task access.
  mov $352, %eax
  xor %ebx, %ebx
  mov $sched_attr, %ecx
  mov $47, %edx
  xor %esi, %esi
  int $0x80
  cmp $-22, %eax                    # EINVAL
  jne fail_getattr_short

  # Set the same ordinary attributes just returned for this thread.
  movl $56, sched_attr
  mov $351, %eax                    # i386 __NR_sched_setattr
  xor %ebx, %ebx
  mov $sched_attr, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  jne fail_setattr

  # A zero extension byte beyond the 56-byte structure is accepted.
  movl $57, sched_attr
  movb $0, sched_attr+56
  mov $351, %eax
  xor %ebx, %ebx
  mov $sched_attr, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  jne fail_setattr_zero_tail

  # A nonzero extension byte is rejected and the required size is returned.
  movl $57, sched_attr
  movb $1, sched_attr+56
  mov $351, %eax
  xor %ebx, %ebx
  mov $sched_attr, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-7, %eax                     # E2BIG
  jne fail_setattr_nonzero_tail
  cmpl $56, sched_attr
  jne fail_setattr_required_size

  mov $4, %eax                      # write success token
  mov $1, %ebx
  mov $success_token, %ecx
  mov $(success_token_end-success_token), %edx
  int $0x80
  cmp $(success_token_end-success_token), %eax
  jne fail_token
  mov $1, %eax                      # exit(7), fixture success status
  mov $7, %ebx
  int $0x80

fail_getcpu:                 mov $31, %ebx; jmp fail
fail_cpu_unchanged:          mov $32, %ebx; jmp fail
fail_node_unchanged:         mov $33, %ebx; jmp fail
fail_getcpu_null:            mov $34, %ebx; jmp fail
fail_getcpu_partial_error:   mov $35, %ebx; jmp fail
fail_getcpu_partial_cpu:     mov $36, %ebx; jmp fail
fail_getattr:                mov $37, %ebx; jmp fail
fail_getattr_size:           mov $38, %ebx; jmp fail
fail_getattr_tail:           mov $39, %ebx; jmp fail
fail_getattr_short:          mov $40, %ebx; jmp fail
fail_setattr:                mov $41, %ebx; jmp fail
fail_setattr_zero_tail:      mov $42, %ebx; jmp fail
fail_setattr_nonzero_tail:   mov $43, %ebx; jmp fail
fail_setattr_required_size:  mov $44, %ebx; jmp fail
fail_token:                  mov $45, %ebx
fail:
  mov $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
success_token:
  .ascii "X32_CPU_SCHED_QUERY_OK\n"
success_token_end:

.section .data
.align 4
cpu_out:
  .long 0
node_out:
  .long 0

.section .bss
.align 8
sched_attr:
  .skip 64
