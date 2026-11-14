# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Create one map and query its id so the program-info map_ids output can be
  # checked against a known, real kernel object.
  mov $321, %eax                  # __NR_bpf
  xor %edi, %edi                  # BPF_MAP_CREATE
  lea map_create_attr(%rip), %rsi
  mov $20, %edx
  syscall
  test %rax, %rax
  js .Lcreate_failed
  mov %eax, map_fd(%rip)

  mov map_fd(%rip), %eax
  mov %eax, map_info_attr(%rip)
  movl $24, map_info_attr+4(%rip)
  lea map_info(%rip), %rax
  mov %rax, map_info_attr+8(%rip)
  mov $321, %eax
  mov $15, %edi                   # BPF_OBJ_GET_INFO_BY_FD
  lea map_info_attr(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  js .Lmap_info_failed
  mov map_info+4(%rip), %eax
  test %eax, %eax
  jle .Lmap_id_failed
  mov %eax, map_id(%rip)

  # Load a socket-filter program which uses map_lookup_elem, keeping a real
  # map reference in the program's used-map list.
  mov map_fd(%rip), %eax
  mov %eax, filter_insns+4(%rip)
  movl $1, prog_load_attr(%rip)   # BPF_PROG_TYPE_SOCKET_FILTER
  movl $8, prog_load_attr+4(%rip)
  lea filter_insns(%rip), %rax
  mov %rax, prog_load_attr+8(%rip)
  lea license(%rip), %rax
  mov %rax, prog_load_attr+16(%rip)
  movl $1, prog_load_attr+24(%rip)
  movl $4096, prog_load_attr+28(%rip)
  lea verifier_log(%rip), %rax
  mov %rax, prog_load_attr+32(%rip)
  movl $0xffffffff, prog_load_attr+140(%rip)

  mov $321, %eax
  mov $5, %edi                    # BPF_PROG_LOAD
  lea prog_load_attr(%rip), %rsi
  mov $144, %edx
  syscall
  test %rax, %rax
  js .Lprog_load_failed
  mov %eax, prog_fd(%rip)

  # Request map_ids and translated instructions. A zero xlated pointer is
  # accepted only as the kernel's raw-dump permission response.
  movl $1, prog_info+52(%rip)     # nr_map_ids capacity
  lea map_ids(%rip), %rax
  mov %rax, prog_info+56(%rip)
  movl $4096, prog_info+20(%rip)  # xlated_prog_len capacity
  lea xlated_insns(%rip), %rax
  mov %rax, prog_info+32(%rip)

  mov prog_fd(%rip), %eax
  mov %eax, prog_info_attr(%rip)
  movl $232, prog_info_attr+4(%rip)
  lea prog_info(%rip), %rax
  mov %rax, prog_info_attr+8(%rip)
  mov $321, %eax
  mov $15, %edi
  lea prog_info_attr(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  js .Lprog_info_failed
  cmpl $232, prog_info_attr+4(%rip)
  jne .Linfo_length_failed
  cmpl $1, prog_info(%rip)       # SOCKET_FILTER
  jne .Linfo_type_failed
  cmpl $0, prog_info+4(%rip)
  jle .Linfo_id_failed
  cmpl $1, prog_info+52(%rip)
  jne .Lmap_count_failed
  mov map_ids(%rip), %eax
  cmp map_id(%rip), %eax
  jne .Lmap_id_output_failed
  lea map_ids(%rip), %rax
  cmp %rax, prog_info+56(%rip)
  jne .Lmap_pointer_failed
  cmpl $8, prog_info+20(%rip)
  jb .Lxlated_length_failed
  cmpl $4096, prog_info+20(%rip)
  ja .Lxlated_length_failed
  mov prog_info+32(%rip), %rax
  test %rax, %rax
  jz .Linfo_ok
  lea xlated_insns(%rip), %rdx
  cmp %rdx, %rax
  jne .Lxlated_pointer_failed
  cmpb $0x18, xlated_insns(%rip) # first instruction is LD_IMM64 map ref
  jne .Lxlated_bytes_failed

.Linfo_ok:
  mov prog_fd(%rip), %edi
  mov $3, %eax
  syscall
  movl $-1, prog_fd(%rip)
  mov map_fd(%rip), %edi
  mov $3, %eax
  syscall
  movl $-1, map_fd(%rip)
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lcreate_failed:          mov $11, %edi; jmp .Lcleanup
.Lmap_info_failed:        mov $12, %edi; jmp .Lcleanup
.Lmap_id_failed:          mov $13, %edi; jmp .Lcleanup
.Lprog_load_failed:       mov $14, %edi; jmp .Lcleanup
.Lprog_info_failed:       mov $15, %edi; jmp .Lcleanup
.Linfo_length_failed:     mov $16, %edi; jmp .Lcleanup
.Linfo_type_failed:       mov $17, %edi; jmp .Lcleanup
.Linfo_id_failed:         mov $18, %edi; jmp .Lcleanup
.Lmap_count_failed:       mov $19, %edi; jmp .Lcleanup
.Lmap_id_output_failed:   mov $20, %edi; jmp .Lcleanup
.Lmap_pointer_failed:     mov $21, %edi; jmp .Lcleanup
.Lxlated_length_failed:   mov $22, %edi; jmp .Lcleanup
.Lxlated_pointer_failed:  mov $23, %edi; jmp .Lcleanup
.Lxlated_bytes_failed:    mov $24, %edi
.Lcleanup:
  mov %edi, exit_code(%rip)
  mov prog_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_map
  mov $3, %eax
  syscall
.Lcleanup_map:
  mov map_fd(%rip), %edi
  test %edi, %edi
  js .Lexit_saved
  mov $3, %eax
  syscall
.Lexit_saved:
  mov exit_code(%rip), %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .data
.align 8
filter_insns:
  .byte 0x18, 0x11, 0, 0        # r1 = map pseudo-FD (patched below)
  .long 0
  .byte 0, 0, 0, 0
  .long 0
  .byte 0x62, 0x0a, 0xfc, 0xff  # *(u32 *)(r10 - 4) = 0
  .long 0
  .byte 0xbf, 0xa2, 0, 0        # r2 = r10
  .long 0
  .byte 0x07, 0x02, 0, 0        # r2 += -4
  .long -4
  .byte 0x85, 0, 0, 0           # call map_lookup_elem
  .long 1
  .byte 0xb7, 0, 0, 0           # r0 = 1
  .long 1
  .byte 0x95, 0, 0, 0           # exit
  .long 0

.section .rodata
license:
  .asciz "MIT"
success_token:
  .ascii "BPF_PROG_INFO_OK\n"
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
