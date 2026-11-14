# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create a small hash map and insert one key/value pair.
  mov $321, %eax                  # __NR_bpf
  xor %edi, %edi                  # BPF_MAP_CREATE
  lea map_create_attr(%rip), %rsi
  mov $20, %edx
  syscall
  test %rax, %rax
  js .Lcreate_failed
  mov %eax, map_fd(%rip)

  mov map_fd(%rip), %eax
  mov %eax, map_update_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_update_attr+8(%rip)
  lea value_input(%rip), %rcx
  mov %rcx, map_update_attr+16(%rip)
  mov $321, %eax
  mov $2, %edi                    # BPF_MAP_UPDATE_ELEM
  lea map_update_attr(%rip), %rsi
  mov $32, %edx
  syscall
  test %rax, %rax
  js .Lupdate_failed

  # This is one atomic lookup-and-delete operation, not two separate syscalls.
  mov map_fd(%rip), %eax
  mov %eax, map_lookup_delete_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_lookup_delete_attr+8(%rip)
  lea value_output(%rip), %rcx
  mov %rcx, map_lookup_delete_attr+16(%rip)
  mov $321, %eax
  mov $21, %edi                    # BPF_MAP_LOOKUP_AND_DELETE_ELEM
  lea map_lookup_delete_attr(%rip), %rsi
  mov $32, %edx
  syscall
  test %rax, %rax
  js .Llookup_delete_failed
  cmpl $0xdeadbeef, value_output(%rip)
  jne .Lvalue_failed

  # The key is now absent. A failed lookup must leave the output value alone.
  movl $0xaabbccdd, value_output(%rip)
  mov map_fd(%rip), %eax
  mov %eax, map_lookup_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_lookup_attr+8(%rip)
  lea value_output(%rip), %rcx
  mov %rcx, map_lookup_attr+16(%rip)
  mov $321, %eax
  mov $1, %edi                    # BPF_MAP_LOOKUP_ELEM
  lea map_lookup_attr(%rip), %rsi
  mov $32, %edx
  syscall
  cmp $-2, %rax                   # -ENOENT
  jne .Lsecond_lookup_failed
  cmpl $0xaabbccdd, value_output(%rip)
  jne .Lsecond_value_failed

  mov map_fd(%rip), %edi
  mov $3, %eax                    # __NR_close
  syscall
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lcreate_failed:
  mov $11, %edi
  jmp .Lexit
.Lupdate_failed:
  mov $12, %edi
  jmp .Lclose_exit
.Llookup_delete_failed:
  mov $13, %edi
  jmp .Lclose_exit
.Lvalue_failed:
  mov $14, %edi
  jmp .Lclose_exit
.Lsecond_lookup_failed:
  mov $15, %edi
  jmp .Lclose_exit
.Lsecond_value_failed:
  mov $16, %edi
.Lclose_exit:
  mov %edi, exit_code(%rip)
  mov map_fd(%rip), %edi
  test %edi, %edi
  js .Lexit_saved
  mov $3, %eax
  syscall
.Lexit_saved:
  mov exit_code(%rip), %edi
.Lexit:
  mov $60, %eax
  syscall

.size _start, .-_start

.section .rodata
success_token:
  .ascii "BPF_MAP_LOOKUP_DELETE_OK\n"
success_token_end:

.section .data
.align 8
map_fd:
  .long -1
exit_code:
  .long 0
map_create_attr:
  .long 1                         # BPF_MAP_TYPE_HASH
  .long 4                         # key_size
  .long 4                         # value_size
  .long 2                         # max_entries
  .long 0                         # map_flags
.align 8
map_update_attr:
  .zero 32
.align 8
map_lookup_delete_attr:
  .zero 32
.align 8
map_lookup_attr:
  .zero 32
key_input:
  .long 0x1234
value_input:
  .long 0xdeadbeef
value_output:
  .long 0

.section .note.GNU-stack,"",@progbits
