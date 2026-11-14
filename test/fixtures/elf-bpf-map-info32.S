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

  # The outer attr pointer is 32-bit, while bpf_attr.info.info remains the
  # fixed UAPI aligned-u64 pointer.
  movl map_fd, %eax
  movl %eax, map_info_attr
  movl $24, map_info_attr+4
  movl $map_info, map_info_attr+8
  movl $0, map_info_attr+12
  movl $357, %eax
  movl $15, %ebx                  # BPF_OBJ_GET_INFO_BY_FD
  movl $map_info_attr, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  js .Linfo_failed
  cmpl $24, map_info_attr+4
  jne .Linfo_length_failed
  cmpl $1, map_info
  jne .Ltype_failed
  cmpl $0, map_info+4
  jle .Lid_failed
  cmpl $4, map_info+8
  jne .Lkey_size_failed
  cmpl $4, map_info+12
  jne .Lvalue_size_failed
  cmpl $2, map_info+16
  jne .Lmax_entries_failed
  cmpl $0, map_info+20
  jne .Lflags_failed

  movl map_fd, %eax
  movl %eax, short_info_attr
  movl $12, short_info_attr+4
  movl $short_info, short_info_attr+8
  movl $0, short_info_attr+12
  movl $357, %eax
  movl $15, %ebx
  movl $short_info_attr, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  js .Lshort_info_failed
  cmpl $12, short_info_attr+4
  jne .Lshort_length_failed
  cmpl $1, short_info
  jne .Lshort_type_failed
  cmpl $0, short_info+4
  jle .Lshort_id_failed
  cmpl $4, short_info+8
  jne .Lshort_key_size_failed
  cmpl $0xaabbccdd, short_info+12
  jne .Lshort_overwrite_failed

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

.Lcreate_failed:       movl $21, %ebx; jmp .Lexit
.Linfo_failed:         movl $22, %ebx; jmp .Lclose_exit
.Linfo_length_failed:  movl $23, %ebx; jmp .Lclose_exit
.Ltype_failed:         movl $24, %ebx; jmp .Lclose_exit
.Lid_failed:           movl $25, %ebx; jmp .Lclose_exit
.Lkey_size_failed:     movl $26, %ebx; jmp .Lclose_exit
.Lvalue_size_failed:   movl $27, %ebx; jmp .Lclose_exit
.Lmax_entries_failed:  movl $28, %ebx; jmp .Lclose_exit
.Lflags_failed:        movl $29, %ebx; jmp .Lclose_exit
.Lshort_info_failed:   movl $30, %ebx; jmp .Lclose_exit
.Lshort_length_failed: movl $31, %ebx; jmp .Lclose_exit
.Lshort_type_failed:   movl $32, %ebx; jmp .Lclose_exit
.Lshort_id_failed:     movl $33, %ebx; jmp .Lclose_exit
.Lshort_key_size_failed: movl $34, %ebx; jmp .Lclose_exit
.Lshort_overwrite_failed: movl $35, %ebx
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
  .ascii "BPF_MAP_INFO32_OK\n"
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
map_info_attr:
  .zero 16
.align 8
short_info_attr:
  .zero 16
map_info:
  .zero 24
short_info:
  .long 0xaabbccdd
  .long 0xaabbccdd
  .long 0xaabbccdd
  .long 0xaabbccdd
  .long 0xaabbccdd
  .long 0xaabbccdd

.section .note.GNU-stack,"",@progbits
