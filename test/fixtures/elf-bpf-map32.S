# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create a four-entry hash map with 32-bit keys and values.
  movl $357, %eax                 # i386 __NR_bpf
  xorl %ebx, %ebx                 # BPF_MAP_CREATE
  movl $map_create_attr, %ecx     # 32-bit outer attr pointer
  movl $20, %edx
  int $0x80
  testl %eax, %eax
  js .Lcreate_failed
  movl %eax, map_fd

  # Insert key 0x1234 -> value 0xdeadbeef. The UAPI's nested pointers remain
  # eight-byte fields; their upper halves are explicitly zero-extended.
  movl map_fd, %eax
  movl %eax, map_update_attr
  movl $key_input, map_update_attr+8
  movl $0, map_update_attr+12
  movl $value_input, map_update_attr+16
  movl $0, map_update_attr+20
  movl $357, %eax
  movl $2, %ebx                  # BPF_MAP_UPDATE_ELEM
  movl $map_update_attr, %ecx
  movl $24, %edx
  int $0x80
  testl %eax, %eax
  js .Lupdate_failed

  # Lookup the inserted value and verify the adjacent canaries.
  movl map_fd, %eax
  movl %eax, map_lookup_attr
  movl $key_input, map_lookup_attr+8
  movl $0, map_lookup_attr+12
  movl $value_output, map_lookup_attr+16
  movl $0, map_lookup_attr+20
  movl $357, %eax
  movl $1, %ebx                  # BPF_MAP_LOOKUP_ELEM
  movl $map_lookup_attr, %ecx
  movl $24, %edx
  int $0x80
  testl %eax, %eax
  js .Llookup_failed
  cmpl $0xdeadbeef, value_output
  jne .Llookup_value_failed
  cmpl $0x5a17c0de, value_guard_before
  jne .Llookup_guard_failed
  cmpl $0x13579bdf, value_guard_after
  jne .Llookup_guard_failed

  # A NULL input key requests the first key in the map.
  movl map_fd, %eax
  movl %eax, map_next_attr
  movl $0, map_next_attr+8
  movl $0, map_next_attr+12
  movl $key_output, map_next_attr+16
  movl $0, map_next_attr+20
  movl $357, %eax
  movl $4, %ebx                  # BPF_MAP_GET_NEXT_KEY
  movl $map_next_attr, %ecx
  movl $24, %edx
  int $0x80
  testl %eax, %eax
  js .Lnext_failed
  cmpl $0x1234, key_output
  jne .Lnext_value_failed
  cmpl $0x31415926, key_guard_before
  jne .Lnext_guard_failed
  cmpl $0x2468ace0, key_guard_after
  jne .Lnext_guard_failed

  # Delete it and confirm that lookup reports ENOENT.
  movl map_fd, %eax
  movl %eax, map_delete_attr
  movl $key_input, map_delete_attr+8
  movl $0, map_delete_attr+12
  movl $357, %eax
  movl $3, %ebx                  # BPF_MAP_DELETE_ELEM
  movl $map_delete_attr, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  js .Ldelete_failed

  movl map_fd, %eax
  movl %eax, map_lookup_attr
  movl $key_input, map_lookup_attr+8
  movl $0, map_lookup_attr+12
  movl $value_output, map_lookup_attr+16
  movl $0, map_lookup_attr+20
  movl $357, %eax
  movl $1, %ebx
  movl $map_lookup_attr, %ecx
  movl $24, %edx
  int $0x80
  cmpl $-2, %eax                  # -ENOENT
  jne .Ldelete_lookup_failed

  movl map_fd, %ebx
  movl $6, %eax                   # __NR_close
  int $0x80
  movl $4, %eax                   # __NR_write
  movl $1, %ebx
  movl $success_token, %ecx
  movl $13, %edx
  int $0x80
  movl $1, %eax                   # __NR_exit
  movl $7, %ebx
  int $0x80

.Lcreate_failed:
  movl $21, %ebx
  jmp .Lexit
.Lupdate_failed:
  movl $22, %ebx
  jmp .Lclose_exit
.Llookup_failed:
  movl $23, %ebx
  jmp .Lclose_exit
.Llookup_value_failed:
  movl $24, %ebx
  jmp .Lclose_exit
.Llookup_guard_failed:
  movl $25, %ebx
  jmp .Lclose_exit
.Lnext_failed:
  movl $26, %ebx
  jmp .Lclose_exit
.Lnext_value_failed:
  movl $27, %ebx
  jmp .Lclose_exit
.Lnext_guard_failed:
  movl $28, %ebx
  jmp .Lclose_exit
.Ldelete_failed:
  movl $29, %ebx
  jmp .Lclose_exit
.Ldelete_lookup_failed:
  movl $30, %ebx
.Lclose_exit:
  movl %ebx, exit_code
  movl map_fd, %ebx
  testl %ebx, %ebx
  js .Lexit_saved
  movl $6, %eax
  int $0x80
.Lexit_saved:
  movl exit_code, %ebx
.Lexit:
  movl $1, %eax
  int $0x80

.size _start, .-_start

.section .rodata
success_token:
  .ascii "BPF_MAP32_OK\n"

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
value_guard_before:
  .long 0x5a17c0de
value_output:
  .long 0
value_guard_after:
  .long 0x13579bdf
key_guard_before:
  .long 0x31415926
key_output:
  .long 0
key_guard_after:
  .long 0x2468ace0

.section .note.GNU-stack,"",@progbits
