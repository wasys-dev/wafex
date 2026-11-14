# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create one map and read its assigned ID through map_info.
  mov $321, %eax                  # __NR_bpf
  xor %edi, %edi                  # BPF_MAP_CREATE
  lea map_create_attr(%rip), %rsi
  mov $20, %edx
  syscall
  test %rax, %rax
  js .Lmap_create_failed
  mov %eax, map_fd(%rip)

  mov map_fd(%rip), %eax
  mov %eax, map_info_attr(%rip)
  movl $8, map_info_attr+4(%rip)
  lea map_info(%rip), %rax
  mov %rax, map_info_attr+8(%rip)
  mov $321, %eax
  mov $15, %edi                   # BPF_OBJ_GET_INFO_BY_FD
  lea map_info_attr(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  js .Lmap_info_failed
  cmpl $1, map_info(%rip)
  jne .Lmap_type_failed
  mov map_info+4(%rip), %eax
  test %eax, %eax
  jz .Lmap_id_failed
  mov %eax, map_id(%rip)

  # Start immediately before this map's ID; the kernel returns that ID.
  lea map_next_attr(%rip), %rdi
  mov map_id(%rip), %eax
  dec %eax
  mov %eax, (%rdi)
  mov $321, %eax
  mov $12, %edi                   # BPF_MAP_GET_NEXT_ID
  lea map_next_attr(%rip), %rsi
  mov $8, %edx
  syscall
  test %rax, %rax
  js .Lmap_next_failed
  mov map_next_attr+4(%rip), %eax
  cmp map_id(%rip), %eax
  jne .Lmap_next_id_failed

  mov map_id(%rip), %eax
  mov %eax, map_get_fd_attr(%rip)
  mov $321, %eax
  mov $14, %edi                   # BPF_MAP_GET_FD_BY_ID
  lea map_get_fd_attr(%rip), %rsi
  mov $12, %edx
  syscall
  test %rax, %rax
  js .Lmap_get_fd_failed
  mov %eax, map_by_id_fd(%rip)

  # The returned map FD must name the same object ID.
  mov map_by_id_fd(%rip), %eax
  mov %eax, map_info_attr(%rip)
  movl $8, map_info_attr+4(%rip)
  mov $321, %eax
  mov $15, %edi
  lea map_info_attr(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  js .Lmap_by_id_info_failed
  mov map_info+4(%rip), %eax
  cmp map_id(%rip), %eax
  jne .Lmap_by_id_mismatch

  # Walk the current program ID set before loading this fixture's program.
  # The last observed ID is then the start point for the new program.
  movl $0, prog_cursor(%rip)
.Lprogram_ids:
  mov prog_cursor(%rip), %eax
  mov %eax, prog_next_attr(%rip)
  mov $321, %eax
  mov $11, %edi                   # BPF_PROG_GET_NEXT_ID
  lea prog_next_attr(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $-2, %rax                   # -ENOENT: reached end of IDR
  je .Lprogram_ids_done
  test %rax, %rax
  js .Lprogram_enum_failed
  mov prog_next_attr+4(%rip), %eax
  cmp prog_cursor(%rip), %eax
  jbe .Lprogram_enum_order_failed
  mov %eax, prog_cursor(%rip)
  jmp .Lprogram_ids

.Lprogram_ids_done:
  movl $1, prog_load_attr(%rip)   # BPF_PROG_TYPE_SOCKET_FILTER
  movl $2, prog_load_attr+4(%rip)
  lea filter_insns(%rip), %rax
  mov %rax, prog_load_attr+8(%rip)
  lea license(%rip), %rax
  mov %rax, prog_load_attr+16(%rip)
  mov $321, %eax
  mov $5, %edi                    # BPF_PROG_LOAD
  lea prog_load_attr(%rip), %rsi
  mov $24, %edx
  syscall
  test %rax, %rax
  js .Lprog_load_failed
  mov %eax, prog_fd(%rip)

  mov prog_cursor(%rip), %eax
  mov %eax, prog_next_attr(%rip)
  mov $321, %eax
  mov $11, %edi
  lea prog_next_attr(%rip), %rsi
  mov $8, %edx
  syscall
  test %rax, %rax
  js .Lprog_next_failed
  mov prog_next_attr+4(%rip), %eax
  cmp prog_cursor(%rip), %eax
  jbe .Lprog_next_id_failed
  mov %eax, prog_id(%rip)

  mov prog_id(%rip), %eax
  mov %eax, prog_get_fd_attr(%rip)
  mov $321, %eax
  mov $13, %edi                   # BPF_PROG_GET_FD_BY_ID
  lea prog_get_fd_attr(%rip), %rsi
  mov $4, %edx
  syscall
  test %rax, %rax
  js .Lprog_get_fd_failed
  mov %eax, prog_by_id_fd(%rip)

  mov map_by_id_fd(%rip), %edi
  mov $3, %eax                    # __NR_close
  syscall
  mov prog_fd(%rip), %edi
  mov $3, %eax
  syscall
  mov prog_by_id_fd(%rip), %edi
  mov $3, %eax
  syscall
  mov map_fd(%rip), %edi
  mov $3, %eax
  syscall
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lmap_create_failed:        mov $11, %edi; jmp .Lexit
.Lmap_info_failed:           mov $12, %edi; jmp .Lclose_exit
.Lmap_type_failed:           mov $13, %edi; jmp .Lclose_exit
.Lmap_id_failed:             mov $14, %edi; jmp .Lclose_exit
.Lmap_next_failed:           mov $15, %edi; jmp .Lclose_exit
.Lmap_next_id_failed:        mov $16, %edi; jmp .Lclose_exit
.Lmap_get_fd_failed:         mov $17, %edi; jmp .Lclose_exit
.Lmap_by_id_info_failed:     mov $18, %edi; jmp .Lclose_exit
.Lmap_by_id_mismatch:        mov $19, %edi; jmp .Lclose_exit
.Lprogram_enum_failed:       mov $20, %edi; jmp .Lclose_exit
.Lprogram_enum_order_failed: mov $21, %edi; jmp .Lclose_exit
.Lprog_load_failed:          mov $22, %edi; jmp .Lclose_exit
.Lprog_next_failed:          mov $23, %edi; jmp .Lclose_exit
.Lprog_next_id_failed:       mov $24, %edi; jmp .Lclose_exit
.Lprog_get_fd_failed:        mov $25, %edi
.Lclose_exit:
  mov %edi, exit_code(%rip)
  mov map_fd(%rip), %edi
  test %edi, %edi
  js .Lclose_saved
  mov $3, %eax
  syscall
.Lclose_saved:
  mov prog_fd(%rip), %edi
  test %edi, %edi
  js .Lclose_prog_by_id
  mov $3, %eax
  syscall
.Lclose_prog_by_id:
  mov prog_by_id_fd(%rip), %edi
  test %edi, %edi
  js .Lclose_map_by_id
  mov $3, %eax
  syscall
.Lclose_map_by_id:
  mov map_by_id_fd(%rip), %edi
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
.align 8
filter_insns:
  .byte 0xb7, 0x00, 0x00, 0x00    # BPF_ALU64 | BPF_MOV | BPF_K, r0 = 1
  .long 1
  .byte 0x95, 0x00, 0x00, 0x00    # BPF_JMP | BPF_EXIT
  .long 0
license:
  .asciz "MIT"
success_token:
  .ascii "BPF_OBJECT_IDS_OK\n"
success_token_end:

.section .data
.align 8
map_fd:          .long -1
map_by_id_fd:    .long -1
prog_fd:         .long -1
prog_by_id_fd:   .long -1
map_id:          .long 0
prog_id:         .long 0
prog_cursor:     .long 0
exit_code:       .long 0
map_create_attr:
  .long 1                         # BPF_MAP_TYPE_HASH
  .long 4                         # key_size
  .long 4                         # value_size
  .long 2                         # max_entries
  .long 0                         # map_flags
.align 8
map_info_attr:   .zero 16
map_info:        .zero 8
map_next_attr:   .zero 8
map_get_fd_attr: .zero 12
prog_next_attr:  .zero 8
prog_load_attr:  .zero 24
prog_get_fd_attr:.zero 4

.section .note.GNU-stack,"",@progbits
