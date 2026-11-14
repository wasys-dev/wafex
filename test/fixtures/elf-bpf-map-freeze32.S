# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  movl $357, %eax                 # i386 __NR_bpf
  xorl %ebx, %ebx                 # BPF_MAP_CREATE
  movl $map_create_attr, %ecx
  movl $20, %edx
  int $0x80
  testl %eax, %eax
  js .Lcreate_failed
  movl %eax, map_fd

  movl map_fd, %eax
  movl %eax, map_update_attr
  movl $key, map_update_attr+8
  movl $0, map_update_attr+12
  movl $initial_value, map_update_attr+16
  movl $0, map_update_attr+20
  movl $357, %eax
  movl $2, %ebx                   # BPF_MAP_UPDATE_ELEM
  movl $map_update_attr, %ecx
  movl $32, %edx
  int $0x80
  testl %eax, %eax
  js .Linitial_update_failed

  movl map_fd, %eax
  movl %eax, map_freeze_attr
  movl $357, %eax
  movl $22, %ebx                  # BPF_MAP_FREEZE
  movl $map_freeze_attr, %ecx
  movl $4, %edx
  int $0x80
  testl %eax, %eax
  js .Lfreeze_failed

  # Lookup remains permitted after a userspace freeze.
  movl map_fd, %eax
  movl %eax, map_lookup_attr
  movl $key, map_lookup_attr+8
  movl $0, map_lookup_attr+12
  movl $value_output, map_lookup_attr+16
  movl $0, map_lookup_attr+20
  movl $357, %eax
  movl $1, %ebx                   # BPF_MAP_LOOKUP_ELEM
  movl $map_lookup_attr, %ecx
  movl $32, %edx
  int $0x80
  testl %eax, %eax
  js .Llookup_failed
  cmpl $0xdeadbeef, value_output
  jne .Llookup_value_failed

  # The real kernel must reject both attempted user mutations with EPERM.
  movl map_fd, %eax
  movl %eax, map_update_attr
  movl $replacement_value, map_update_attr+16
  movl $0, map_update_attr+20
  movl $357, %eax
  movl $2, %ebx                   # BPF_MAP_UPDATE_ELEM
  movl $map_update_attr, %ecx
  movl $32, %edx
  int $0x80
  cmpl $-1, %eax                  # -EPERM
  jne .Lupdate_not_denied

  movl map_fd, %eax
  movl %eax, map_delete_attr
  movl $key, map_delete_attr+8
  movl $0, map_delete_attr+12
  movl $357, %eax
  movl $3, %ebx                   # BPF_MAP_DELETE_ELEM
  movl $map_delete_attr, %ecx
  movl $32, %edx
  int $0x80
  cmpl $-1, %eax                  # -EPERM
  jne .Ldelete_not_denied

  movl map_fd, %eax
  movl %eax, map_lookup_attr
  movl $key, map_lookup_attr+8
  movl $0, map_lookup_attr+12
  movl $value_output, map_lookup_attr+16
  movl $0, map_lookup_attr+20
  movl $0, value_output
  movl $357, %eax
  movl $1, %ebx
  movl $map_lookup_attr, %ecx
  movl $32, %edx
  int $0x80
  testl %eax, %eax
  js .Lfinal_lookup_failed
  cmpl $0xdeadbeef, value_output
  jne .Lfinal_value_failed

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
.Linitial_update_failed:
  movl $22, %ebx
  jmp .Lclose_exit
.Lfreeze_failed:
  movl $23, %ebx
  jmp .Lclose_exit
.Llookup_failed:
  movl $24, %ebx
  jmp .Lclose_exit
.Llookup_value_failed:
  movl $25, %ebx
  jmp .Lclose_exit
.Lupdate_not_denied:
  movl $26, %ebx
  jmp .Lclose_exit
.Ldelete_not_denied:
  movl $27, %ebx
  jmp .Lclose_exit
.Lfinal_lookup_failed:
  movl $28, %ebx
  jmp .Lclose_exit
.Lfinal_value_failed:
  movl $29, %ebx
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
  .ascii "BPF_MAP_FREEZE32_OK\n"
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
map_freeze_attr:
  .zero 4
.align 8
map_lookup_attr:
  .zero 32
.align 8
map_delete_attr:
  .zero 32
key:
  .long 0x1234
initial_value:
  .long 0xdeadbeef
replacement_value:
  .long 0xdecafbad
value_output:
  .long 0

.section .note.GNU-stack,"",@progbits
