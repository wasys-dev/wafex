# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create a small hash map and insert one key/value pair.
  movl $357, %eax                 # i386 __NR_bpf
  xorl %ebx, %ebx                 # BPF_MAP_CREATE
  movl $map_create_attr, %ecx     # 32-bit outer attr pointer
  movl $20, %edx
  int $0x80
  testl %eax, %eax
  js .Lcreate_failed
  movl %eax, map_fd

  movl map_fd, %eax
  movl %eax, map_update_attr
  movl $key_input, map_update_attr+8
  movl $0, map_update_attr+12
  movl $value_input, map_update_attr+16
  movl $0, map_update_attr+20
  movl $357, %eax
  movl $2, %ebx                   # BPF_MAP_UPDATE_ELEM
  movl $map_update_attr, %ecx
  movl $32, %edx
  int $0x80
  testl %eax, %eax
  js .Lupdate_failed

  # One atomic lookup-and-delete operation through the 32-bit outer pointer.
  movl map_fd, %eax
  movl %eax, map_lookup_delete_attr
  movl $key_input, map_lookup_delete_attr+8
  movl $0, map_lookup_delete_attr+12
  movl $value_output, map_lookup_delete_attr+16
  movl $0, map_lookup_delete_attr+20
  movl $357, %eax
  movl $21, %ebx                  # BPF_MAP_LOOKUP_AND_DELETE_ELEM
  movl $map_lookup_delete_attr, %ecx
  movl $32, %edx
  int $0x80
  testl %eax, %eax
  js .Llookup_delete_failed
  cmpl $0xdeadbeef, value_output
  jne .Lvalue_failed

  # The key is now absent; ENOENT must leave the output value unchanged.
  movl $0xaabbccdd, value_output
  movl map_fd, %eax
  movl %eax, map_lookup_attr
  movl $key_input, map_lookup_attr+8
  movl $0, map_lookup_attr+12
  movl $value_output, map_lookup_attr+16
  movl $0, map_lookup_attr+20
  movl $357, %eax
  movl $1, %ebx                   # BPF_MAP_LOOKUP_ELEM
  movl $map_lookup_attr, %ecx
  movl $32, %edx
  int $0x80
  cmpl $-2, %eax                  # -ENOENT
  jne .Lsecond_lookup_failed
  cmpl $0xaabbccdd, value_output
  jne .Lsecond_value_failed

  movl map_fd, %ebx
  movl $6, %eax                   # __NR_close
  int $0x80
  movl $4, %eax                   # __NR_write
  movl $1, %ebx
  movl $success_token, %ecx
  movl $(success_token_end-success_token), %edx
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
.Llookup_delete_failed:
  movl $23, %ebx
  jmp .Lclose_exit
.Lvalue_failed:
  movl $24, %ebx
  jmp .Lclose_exit
.Lsecond_lookup_failed:
  movl $25, %ebx
  jmp .Lclose_exit
.Lsecond_value_failed:
  movl $26, %ebx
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
  .ascii "BPF_MAP_LOOKUP_DELETE32_OK\n"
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
