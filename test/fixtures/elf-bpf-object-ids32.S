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
  js .Lmap_create_failed
  movl %eax, map_fd

  movl map_fd, %eax
  movl %eax, map_info_attr
  movl $8, map_info_attr+4
  movl $map_info, map_info_attr+8
  movl $0, map_info_attr+12
  movl $357, %eax
  movl $15, %ebx                  # BPF_OBJ_GET_INFO_BY_FD
  movl $map_info_attr, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  js .Lmap_info_failed
  cmpl $1, map_info
  jne .Lmap_type_failed
  movl map_info+4, %eax
  testl %eax, %eax
  jz .Lmap_id_failed
  movl %eax, map_id

  movl map_id, %eax
  decl %eax
  movl %eax, map_next_attr
  movl $357, %eax
  movl $12, %ebx                  # BPF_MAP_GET_NEXT_ID
  movl $map_next_attr, %ecx
  movl $8, %edx
  int $0x80
  testl %eax, %eax
  js .Lmap_next_failed
  movl map_next_attr+4, %eax
  cmpl map_id, %eax
  jne .Lmap_next_id_failed

  movl map_id, %eax
  movl %eax, map_get_fd_attr
  movl $357, %eax
  movl $14, %ebx                  # BPF_MAP_GET_FD_BY_ID
  movl $map_get_fd_attr, %ecx
  movl $12, %edx
  int $0x80
  testl %eax, %eax
  js .Lmap_get_fd_failed
  movl %eax, map_by_id_fd

  movl map_by_id_fd, %eax
  movl %eax, map_info_attr
  movl $8, map_info_attr+4
  movl $357, %eax
  movl $15, %ebx
  movl $map_info_attr, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  js .Lmap_by_id_info_failed
  movl map_info+4, %eax
  cmpl map_id, %eax
  jne .Lmap_by_id_mismatch

  # Find the highest existing program ID before loading the fixture program.
  movl $0, prog_cursor
.Lprogram_ids:
  movl prog_cursor, %eax
  movl %eax, prog_next_attr
  movl $357, %eax
  movl $11, %ebx                  # BPF_PROG_GET_NEXT_ID
  movl $prog_next_attr, %ecx
  movl $8, %edx
  int $0x80
  cmpl $-2, %eax                  # -ENOENT
  je .Lprogram_ids_done
  testl %eax, %eax
  js .Lprogram_enum_failed
  movl prog_next_attr+4, %eax
  cmpl prog_cursor, %eax
  jbe .Lprogram_enum_order_failed
  movl %eax, prog_cursor
  jmp .Lprogram_ids

.Lprogram_ids_done:
  movl $1, prog_load_attr
  movl $2, prog_load_attr+4
  movl $filter_insns, prog_load_attr+8
  movl $0, prog_load_attr+12
  movl $license, prog_load_attr+16
  movl $0, prog_load_attr+20
  movl $357, %eax
  movl $5, %ebx                   # BPF_PROG_LOAD
  movl $prog_load_attr, %ecx
  movl $24, %edx
  int $0x80
  testl %eax, %eax
  js .Lprog_load_failed
  movl %eax, prog_fd

  movl prog_cursor, %eax
  movl %eax, prog_next_attr
  movl $357, %eax
  movl $11, %ebx
  movl $prog_next_attr, %ecx
  movl $8, %edx
  int $0x80
  testl %eax, %eax
  js .Lprog_next_failed
  movl prog_next_attr+4, %eax
  cmpl prog_cursor, %eax
  jbe .Lprog_next_id_failed
  movl %eax, prog_id

  movl prog_id, %eax
  movl %eax, prog_get_fd_attr
  movl $357, %eax
  movl $13, %ebx                  # BPF_PROG_GET_FD_BY_ID
  movl $prog_get_fd_attr, %ecx
  movl $4, %edx
  int $0x80
  testl %eax, %eax
  js .Lprog_get_fd_failed
  movl %eax, prog_by_id_fd

  movl map_by_id_fd, %ebx
  movl $6, %eax                   # __NR_close
  int $0x80
  movl prog_fd, %ebx
  movl $6, %eax
  int $0x80
  movl prog_by_id_fd, %ebx
  movl $6, %eax
  int $0x80
  movl map_fd, %ebx
  movl $6, %eax
  int $0x80
  movl $4, %eax                   # __NR_write
  movl $1, %ebx
  movl $success_token, %ecx
  movl $(success_token_end-success_token), %edx
  int $0x80
  movl $1, %eax                   # __NR_exit
  movl $7, %ebx
  int $0x80

.Lmap_create_failed:        movl $21, %ebx; jmp .Lexit
.Lmap_info_failed:           movl $22, %ebx; jmp .Lclose_exit
.Lmap_type_failed:           movl $23, %ebx; jmp .Lclose_exit
.Lmap_id_failed:             movl $24, %ebx; jmp .Lclose_exit
.Lmap_next_failed:           movl $25, %ebx; jmp .Lclose_exit
.Lmap_next_id_failed:        movl $26, %ebx; jmp .Lclose_exit
.Lmap_get_fd_failed:         movl $27, %ebx; jmp .Lclose_exit
.Lmap_by_id_info_failed:     movl $28, %ebx; jmp .Lclose_exit
.Lmap_by_id_mismatch:        movl $29, %ebx; jmp .Lclose_exit
.Lprogram_enum_failed:       movl $30, %ebx; jmp .Lclose_exit
.Lprogram_enum_order_failed: movl $31, %ebx; jmp .Lclose_exit
.Lprog_load_failed:          movl $32, %ebx; jmp .Lclose_exit
.Lprog_next_failed:          movl $33, %ebx; jmp .Lclose_exit
.Lprog_next_id_failed:       movl $34, %ebx; jmp .Lclose_exit
.Lprog_get_fd_failed:        movl $35, %ebx
.Lclose_exit:
  movl %ebx, exit_code
  movl map_fd, %ebx
  testl %ebx, %ebx
  js .Lclose_prog
  movl $6, %eax
  int $0x80
.Lclose_prog:
  movl prog_fd, %ebx
  testl %ebx, %ebx
  js .Lclose_prog_by_id
  movl $6, %eax
  int $0x80
.Lclose_prog_by_id:
  movl prog_by_id_fd, %ebx
  testl %ebx, %ebx
  js .Lclose_map_by_id
  movl $6, %eax
  int $0x80
.Lclose_map_by_id:
  movl map_by_id_fd, %ebx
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
.align 8
filter_insns:
  .byte 0xb7, 0x00, 0x00, 0x00
  .long 1
  .byte 0x95, 0x00, 0x00, 0x00
  .long 0
license:
  .asciz "MIT"
success_token:
  .ascii "BPF_OBJECT_IDS32_OK\n"
success_token_end:

.section .data
.align 8
map_fd:           .long -1
map_by_id_fd:     .long -1
prog_fd:          .long -1
prog_by_id_fd:    .long -1
map_id:           .long 0
prog_id:          .long 0
prog_cursor:      .long 0
exit_code:        .long 0
map_create_attr:
  .long 1
  .long 4
  .long 4
  .long 2
  .long 0
.align 8
map_info_attr:    .zero 16
map_info:         .zero 8
map_next_attr:    .zero 8
map_get_fd_attr:  .zero 12
prog_next_attr:   .zero 8
prog_load_attr:   .zero 24
prog_get_fd_attr: .zero 4

.section .note.GNU-stack,"",@progbits
