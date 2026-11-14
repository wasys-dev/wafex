# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create a four-entry hash map with 32-bit keys and values.
  mov $321, %eax                  # __NR_bpf
  xor %edi, %edi                  # BPF_MAP_CREATE
  lea map_create_attr(%rip), %rsi
  mov $20, %edx                   # map_type..map_flags
  syscall
  test %rax, %rax
  js .Lcreate_failed
  mov %eax, map_fd(%rip)

  # Insert key 0x1234 -> value 0xdeadbeef.
  mov map_fd(%rip), %eax
  mov %eax, map_update_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_update_attr+8(%rip)
  lea value_input(%rip), %rcx
  mov %rcx, map_update_attr+16(%rip)
  mov $321, %eax
  mov $2, %edi                    # BPF_MAP_UPDATE_ELEM
  lea map_update_attr(%rip), %rsi
  mov $24, %edx
  syscall
  test %rax, %rax
  js .Lupdate_failed

  # Lookup the inserted value into owned guest storage.
  mov map_fd(%rip), %eax
  mov %eax, map_lookup_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_lookup_attr+8(%rip)
  lea value_output(%rip), %rcx
  mov %rcx, map_lookup_attr+16(%rip)
  mov $321, %eax
  mov $1, %edi                    # BPF_MAP_LOOKUP_ELEM
  lea map_lookup_attr(%rip), %rsi
  mov $24, %edx
  syscall
  test %rax, %rax
  js .Llookup_failed
  cmpl $0xdeadbeef, value_output(%rip)
  jne .Llookup_value_failed

  # A NULL input key requests the first key in the map.
  mov map_fd(%rip), %eax
  mov %eax, map_next_attr(%rip)
  movq $0, map_next_attr+8(%rip)
  lea key_output(%rip), %rcx
  mov %rcx, map_next_attr+16(%rip)
  mov $321, %eax
  mov $4, %edi                    # BPF_MAP_GET_NEXT_KEY
  lea map_next_attr(%rip), %rsi
  mov $24, %edx
  syscall
  test %rax, %rax
  js .Lnext_failed
  cmpl $0x1234, key_output(%rip)
  jne .Lnext_value_failed

  # Delete it and confirm that lookup reports ENOENT.
  mov map_fd(%rip), %eax
  mov %eax, map_delete_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_delete_attr+8(%rip)
  mov $321, %eax
  mov $3, %edi                    # BPF_MAP_DELETE_ELEM
  lea map_delete_attr(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  js .Ldelete_failed

  mov map_fd(%rip), %eax
  mov %eax, map_lookup_attr(%rip)
  lea key_input(%rip), %rcx
  mov %rcx, map_lookup_attr+8(%rip)
  lea value_output(%rip), %rcx
  mov %rcx, map_lookup_attr+16(%rip)
  mov $321, %eax
  mov $1, %edi
  lea map_lookup_attr(%rip), %rsi
  mov $24, %edx
  syscall
  cmp $-2, %rax                   # -ENOENT
  jne .Ldelete_lookup_failed

  mov map_fd(%rip), %edi
  mov $3, %eax                    # __NR_close
  syscall
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $11, %edx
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
.Llookup_failed:
  mov $13, %edi
  jmp .Lclose_exit
.Llookup_value_failed:
  mov $14, %edi
  jmp .Lclose_exit
.Lnext_failed:
  mov $15, %edi
  jmp .Lclose_exit
.Lnext_value_failed:
  mov $16, %edi
  jmp .Lclose_exit
.Ldelete_failed:
  mov $17, %edi
  jmp .Lclose_exit
.Ldelete_lookup_failed:
  mov $18, %edi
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
  .ascii "BPF_MAP_OK\n"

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
  .long 4                         # max_entries
  .long 0                         # map_flags
.align 8
map_update_attr:
  .zero 24
.align 8
map_lookup_attr:
  .zero 24
.align 8
map_next_attr:
  .zero 24
.align 8
map_delete_attr:
  .zero 16
key_input:
  .long 0x1234
value_input:
  .long 0xdeadbeef
value_output:
  .long 0
key_output:
  .long 0

.section .note.GNU-stack,"",@progbits
