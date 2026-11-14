# SPDX-License-Identifier: MIT
# Read-only Linux LSM self-attribute and module-list consumer. The fixture
# never invokes lsm_set_self_attr or changes process security state.
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-lsm-self-attributes.S -o /tmp/elf-lsm-self-attributes
.section .text
.global _start
.type _start,@function
_start:
  # lsm_list_modules(ids, size, flags): a zero-capacity query must report the
  # required byte count before returning E2BIG when modules are active.
  movl $0, list_size(%rip)
  mov $461, %eax
  lea list_ids(%rip), %rdi
  lea list_size(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jns list_empty_or_unexpected
  cmp $-7, %rax
  je list_has_modules
  cmp $-95, %rax
  je unsupported
  cmp $-38, %rax
  je unsupported
  jmp fail_list_query
list_has_modules:
  mov list_size(%rip), %eax
  test $7, %eax
  jnz fail_list_size
  cmp $4096, %eax
  ja fail_list_size

  # Repeat with enough owned guest storage and check the count/size relation.
  movl $4096, list_size(%rip)
  mov $461, %eax
  lea list_ids(%rip), %rdi
  lea list_size(%rip), %rsi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js fail_list_full
  mov %eax, %ecx
  shl $3, %ecx
  cmp list_size(%rip), %ecx
  jne fail_list_count

  # Query LSM_ATTR_CURRENT with a NULL context. This path is read-only and
  # writes the required context-buffer size through the size pointer.
  movl $0, attr_size(%rip)
  mov $459, %eax
  mov $100, %edi
  xor %esi, %esi
  lea attr_size(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jns fail_attr_query_result
  cmp $-7, %rax
  je attr_query_supported
  cmp $-95, %rax
  je unsupported
  cmp $-38, %rax
  je unsupported
  jmp fail_attr_query

attr_query_supported:
  mov attr_size(%rip), %eax
  test $7, %eax
  jnz fail_attr_size
  cmp $32, %eax
  jb fail_attr_size
  cmp $8192, %eax
  ja fail_attr_size
  mov %eax, required_size(%rip)

  # A full-capacity query must return a valid, contiguous lsm_ctx array.
  movl $8192, attr_size(%rip)
  mov $459, %eax
  mov $100, %edi
  lea attr_contexts(%rip), %rsi
  lea attr_size(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js fail_attr_full
  mov %eax, returned_count(%rip)
  mov attr_size(%rip), %eax
  cmp required_size(%rip), %eax
  jne fail_attr_full_size
  mov %eax, parse_size(%rip)
  lea attr_contexts(%rip), %rsi
  call validate_contexts
  test %eax, %eax
  jnz fail_attr_records
  cmp parse_size(%rip), %r8d
  jne fail_attr_records
  cmp returned_count(%rip), %edx
  jne fail_attr_count

  # With one byte less than the queried size, Linux must report E2BIG and
  # update size. Any earlier whole records remain a valid prefix; an
  # incomplete trailing record must not be exposed as a complete record.
  mov required_size(%rip), %eax
  dec %eax
  mov %eax, short_capacity(%rip)
  lea short_contexts(%rip), %rdi
  mov $8192, %ecx
  mov $0xa5, %al
  rep stosb
  mov short_capacity(%rip), %eax
  mov %eax, short_size(%rip)
  mov $459, %eax
  mov $100, %edi
  lea short_contexts(%rip), %rsi
  lea short_size(%rip), %rdx
  xor %r10d, %r10d
  syscall
  cmp $-7, %rax
  jne fail_attr_short
  mov short_size(%rip), %eax
  cmp required_size(%rip), %eax
  jne fail_attr_short_size
  mov short_capacity(%rip), %eax
  mov %eax, parse_size(%rip)
  lea short_contexts(%rip), %rsi
  call validate_contexts
  test %eax, %eax
  jnz fail_attr_prefix
  mov short_capacity(%rip), %ecx
  sub %r8d, %ecx
  lea short_contexts(%rip), %rdi
  add %r8, %rdi
  mov $0xa5, %al
  repe scasb
  test %ecx, %ecx
  jnz fail_attr_prefix

  # Exercise the set syscall's early validation without changing the host
  # process: zero size is rejected before the invalid context pointer is read.
  mov $460, %eax
  mov $100, %edi
  mov $-1, %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  cmp $-22, %rax
  jne fail_set_order

  # x86-64 PAGE_SIZE is 4 KiB even when the host uses 64 KiB pages. An
  # oversized request must be rejected before the invalid context is read.
  mov $460, %eax
  mov $100, %edi
  mov $-1, %rsi
  mov $4097, %edx
  xor %r10d, %r10d
  syscall
  cmp $-7, %rax
  jne fail_set_large

  jmp success

list_empty_or_unexpected:
  # A kernel with no active LSMs reports success and a zero byte count.
  test %eax, %eax
  jnz fail_list_query_result
  cmpq $0, list_size(%rip)
  jne fail_list_size
  jmp unsupported

validate_contexts:
  # Input: RSI = buffer, parse_size = capacity. Output: EAX=0 if all complete
  # records form a valid prefix; EDX=number of complete records. For the
  # short-buffer test, poison or an incomplete suffix terminates the prefix.
  xor %edx, %edx
  xor %r8d, %r8d
validate_next:
  mov parse_size(%rip), %ecx
  sub %r8d, %ecx
  cmp $32, %ecx
  jb validate_done
  mov (%rsi,%r8), %rax
  test %rax, %rax
  jz validate_done
  mov 16(%rsi,%r8), %r9
  cmp $32, %r9
  jb validate_done
  test $7, %r9
  jnz validate_done
  cmp %rcx, %r9
  ja validate_done
  mov 24(%rsi,%r8), %rax
  lea 32(%rax), %rax
  add $7, %rax
  jc validate_bad
  and $-8, %rax
  cmp %r9, %rax
  jne validate_done
  add %r9, %r8
  inc %edx
  jmp validate_next
validate_bad:
  mov $1, %eax
  ret
validate_done:
  mov %r8d, prefix_bytes(%rip)
  xor %eax, %eax
  ret

success:
  mov $1, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  cmp $(success_token_end-success_token), %rax
  jne fail_token
  mov $60, %eax
  mov $7, %edi
  syscall

unsupported:
  mov $1, %eax
  mov $1, %edi
  lea unsupported_token(%rip), %rsi
  mov $(unsupported_token_end-unsupported_token), %edx
  syscall
  mov $60, %eax
  mov $78, %edi
  syscall

fail_list_query:       mov $31, %edi; jmp fail
fail_list_size:        mov $32, %edi; jmp fail
fail_list_full:        mov $33, %edi; jmp fail
fail_list_count:       mov $34, %edi; jmp fail
fail_list_query_result: mov $35, %edi; jmp fail
fail_attr_query:       mov $36, %edi; jmp fail
fail_attr_query_result: mov $37, %edi; jmp fail
fail_attr_size:        mov $38, %edi; jmp fail
fail_attr_full:        mov $39, %edi; jmp fail
fail_attr_full_size:   mov $40, %edi; jmp fail
fail_attr_records:     mov $41, %edi; jmp fail
fail_attr_count:       mov $42, %edi; jmp fail
fail_attr_short:       mov $43, %edi; jmp fail
fail_attr_short_size:  mov $44, %edi; jmp fail
fail_attr_prefix:      mov $45, %edi; jmp fail
fail_token:            mov $46, %edi; jmp fail
fail_set_order:        mov $47, %edi; jmp fail
fail_set_large:        mov $48, %edi; jmp fail
fail:
  mov $60, %eax
  syscall

.section .rodata
success_token:
  .ascii "LSM_SELF_ATTRIBUTES_OK\n"
success_token_end:
unsupported_token:
  .ascii "LSM_SELF_ATTRIBUTES_UNSUPPORTED\n"
unsupported_token_end:

.section .bss
.align 8
list_size:
  .long 0
attr_size:
  .long 0
required_size:
  .long 0
short_capacity:
  .long 0
short_size:
  .long 0
parse_size:
  .long 0
prefix_bytes:
  .long 0
returned_count:
  .long 0
.align 8
list_ids:
  .skip 4096
attr_contexts:
  .skip 8192
short_contexts:
  .skip 8192
