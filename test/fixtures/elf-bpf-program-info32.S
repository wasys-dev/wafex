# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # i386 int80 BPF uses a 32-bit outer attr pointer; pointers nested in
  # bpf_attr and bpf_prog_info remain fixed aligned-u64 UAPI fields.
  movl $357, %eax                 # __NR_bpf
  xorl %ebx, %ebx                 # BPF_MAP_CREATE
  movl $map_create_attr, %ecx
  movl $20, %edx
  int $0x80
  testl %eax, %eax
  js .Lcreate_failed
  movl %eax, map_fd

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
  js .Lmap_info_failed
  movl map_info+4, %eax
  testl %eax, %eax
  jle .Lmap_id_failed
  movl %eax, map_id

  movl map_fd, %eax
  movl %eax, filter_insns+4
  movl $1, prog_load_attr
  movl $8, prog_load_attr+4
  movl $filter_insns, prog_load_attr+8
  movl $0, prog_load_attr+12
  movl $license, prog_load_attr+16
  movl $0, prog_load_attr+20
  movl $1, prog_load_attr+24
  movl $4096, prog_load_attr+28
  movl $verifier_log, prog_load_attr+32
  movl $0, prog_load_attr+36
  movl $0xffffffff, prog_load_attr+140
  movl $357, %eax
  movl $5, %ebx                  # BPF_PROG_LOAD
  movl $prog_load_attr, %ecx
  movl $144, %edx
  int $0x80
  testl %eax, %eax
  js .Lprog_load_failed
  movl %eax, prog_fd

  movl $1, prog_info+52
  movl $map_ids, prog_info+56
  movl $0, prog_info+60
  movl $4096, prog_info+20
  movl $xlated_insns, prog_info+32
  movl $0, prog_info+36
  movl prog_fd, %eax
  movl %eax, prog_info_attr
  movl $232, prog_info_attr+4
  movl $prog_info, prog_info_attr+8
  movl $0, prog_info_attr+12
  movl $357, %eax
  movl $15, %ebx
  movl $prog_info_attr, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  js .Lprog_info_failed
  cmpl $232, prog_info_attr+4
  jne .Linfo_length_failed
  cmpl $1, prog_info
  jne .Linfo_type_failed
  cmpl $0, prog_info+4
  jle .Linfo_id_failed
  cmpl $1, prog_info+52
  jne .Lmap_count_failed
  movl map_ids, %eax
  cmpl map_id, %eax
  jne .Lmap_id_output_failed
  cmpl $map_ids, prog_info+56
  jne .Lmap_pointer_failed
  cmpl $0, prog_info+60
  jne .Lmap_pointer_failed
  cmpl $8, prog_info+20
  jb .Lxlated_length_failed
  cmpl $4096, prog_info+20
  ja .Lxlated_length_failed
  movl prog_info+32, %eax
  testl %eax, %eax
  jz .Linfo_ok
  cmpl $xlated_insns, %eax
  jne .Lxlated_pointer_failed
  cmpl $0, prog_info+36
  jne .Lxlated_pointer_failed
  cmpb $0x18, xlated_insns
  jne .Lxlated_bytes_failed

.Linfo_ok:
  movl prog_fd, %ebx
  movl $6, %eax
  int $0x80
  movl $-1, prog_fd
  movl map_fd, %ebx
  movl $6, %eax
  int $0x80
  movl $-1, map_fd
  movl $4, %eax                  # __NR_write
  movl $1, %ebx
  movl $success_token, %ecx
  movl $(success_token_end-success_token), %edx
  int $0x80
  movl $1, %eax                  # __NR_exit
  movl $7, %ebx
  int $0x80

.Lcreate_failed:          movl $31, %ebx; jmp .Lcleanup
.Lmap_info_failed:        movl $32, %ebx; jmp .Lcleanup
.Lmap_id_failed:          movl $33, %ebx; jmp .Lcleanup
.Lprog_load_failed:       movl $34, %ebx; jmp .Lcleanup
.Lprog_info_failed:       movl $35, %ebx; jmp .Lcleanup
.Linfo_length_failed:     movl $36, %ebx; jmp .Lcleanup
.Linfo_type_failed:       movl $37, %ebx; jmp .Lcleanup
.Linfo_id_failed:         movl $38, %ebx; jmp .Lcleanup
.Lmap_count_failed:       movl $39, %ebx; jmp .Lcleanup
.Lmap_id_output_failed:   movl $40, %ebx; jmp .Lcleanup
.Lmap_pointer_failed:     movl $41, %ebx; jmp .Lcleanup
.Lxlated_length_failed:   movl $42, %ebx; jmp .Lcleanup
.Lxlated_pointer_failed:  movl $43, %ebx; jmp .Lcleanup
.Lxlated_bytes_failed:    movl $44, %ebx
.Lcleanup:
  movl %ebx, exit_code
  movl prog_fd, %ebx
  testl %ebx, %ebx
  js .Lcleanup_map
  movl $6, %eax
  int $0x80
.Lcleanup_map:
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

.section .data
.align 8
filter_insns:
  .byte 0x18, 0x11, 0, 0
  .long 0
  .byte 0, 0, 0, 0
  .long 0
  .byte 0x62, 0x0a, 0xfc, 0xff
  .long 0
  .byte 0xbf, 0xa2, 0, 0
  .long 0
  .byte 0x07, 0x02, 0, 0
  .long -4
  .byte 0x85, 0, 0, 0
  .long 1
  .byte 0xb7, 0, 0, 0
  .long 1
  .byte 0x95, 0, 0, 0
  .long 0

.section .rodata
license:
  .asciz "MIT"
success_token:
  .ascii "BPF_PROG_INFO32_OK\n"
success_token_end:

.section .data
.align 8
map_fd:          .long -1
prog_fd:         .long -1
map_id:          .long -1
exit_code:       .long 0
map_create_attr: .long 1, 4, 4, 2, 0
.align 8
map_info_attr:   .zero 16
map_info:        .zero 24
prog_info_attr:  .zero 16
prog_info:       .zero 232
map_ids:         .long -1
.align 8
xlated_insns:    .fill 4096, 1, 0xa5
.align 8
prog_load_attr:  .zero 144
verifier_log:    .zero 4096

.section .note.GNU-stack,"",@progbits
