# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  mov $321, %eax                  # __NR_bpf
  xor %edi, %edi                  # BPF_MAP_CREATE
  lea map_create_attr(%rip), %rsi
  mov $20, %edx
  syscall
  test %rax, %rax
  js .Lcreate_failed
  mov %eax, map_fd(%rip)

  # Request the standard map fields through max_entries and map_flags.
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
  js .Linfo_failed
  cmpl $24, map_info_attr+4(%rip)
  jne .Linfo_length_failed
  cmpl $1, map_info(%rip)         # BPF_MAP_TYPE_HASH
  jne .Ltype_failed
  cmpl $0, map_info+4(%rip)       # map id is assigned and nonzero
  jle .Lid_failed
  cmpl $4, map_info+8(%rip)       # key_size
  jne .Lkey_size_failed
  cmpl $4, map_info+12(%rip)      # value_size
  jne .Lvalue_size_failed
  cmpl $2, map_info+16(%rip)     # max_entries
  jne .Lmax_entries_failed
  cmpl $0, map_info+20(%rip)     # map_flags
  jne .Lflags_failed

  # A short info_len copies only its prefix and returns the effective length.
  mov map_fd(%rip), %eax
  mov %eax, short_info_attr(%rip)
  movl $12, short_info_attr+4(%rip)
  lea short_info(%rip), %rax
  mov %rax, short_info_attr+8(%rip)
  mov $321, %eax
  mov $15, %edi
  lea short_info_attr(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  js .Lshort_info_failed
  cmpl $12, short_info_attr+4(%rip)
  jne .Lshort_length_failed
  cmpl $1, short_info(%rip)
  jne .Lshort_type_failed
  cmpl $0, short_info+4(%rip)
  jle .Lshort_id_failed
  cmpl $4, short_info+8(%rip)
  jne .Lshort_key_size_failed
  cmpl $0xaabbccdd, short_info+12(%rip)
  jne .Lshort_overwrite_failed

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

.Lcreate_failed:       mov $11, %edi; jmp .Lexit
.Linfo_failed:         mov $12, %edi; jmp .Lclose_exit
.Linfo_length_failed:  mov $13, %edi; jmp .Lclose_exit
.Ltype_failed:         mov $14, %edi; jmp .Lclose_exit
.Lid_failed:           mov $15, %edi; jmp .Lclose_exit
.Lkey_size_failed:     mov $16, %edi; jmp .Lclose_exit
.Lvalue_size_failed:   mov $17, %edi; jmp .Lclose_exit
.Lmax_entries_failed:  mov $18, %edi; jmp .Lclose_exit
.Lflags_failed:        mov $19, %edi; jmp .Lclose_exit
.Lshort_info_failed:   mov $20, %edi; jmp .Lclose_exit
.Lshort_length_failed: mov $21, %edi; jmp .Lclose_exit
.Lshort_type_failed:   mov $22, %edi; jmp .Lclose_exit
.Lshort_id_failed:     mov $23, %edi; jmp .Lclose_exit
.Lshort_key_size_failed: mov $24, %edi; jmp .Lclose_exit
.Lshort_overwrite_failed: mov $25, %edi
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
  .ascii "BPF_MAP_INFO_OK\n"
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
