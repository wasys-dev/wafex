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

  mov map_fd(%rip), %eax
  mov %eax, map_update_attr(%rip)
  lea key(%rip), %rcx
  mov %rcx, map_update_attr+8(%rip)
  lea initial_value(%rip), %rcx
  mov %rcx, map_update_attr+16(%rip)
  mov $321, %eax
  mov $2, %edi                    # BPF_MAP_UPDATE_ELEM
  lea map_update_attr(%rip), %rsi
  mov $32, %edx
  syscall
  test %rax, %rax
  js .Linitial_update_failed

  mov map_fd(%rip), %eax
  mov %eax, map_freeze_attr(%rip)
  mov $321, %eax
  mov $22, %edi                   # BPF_MAP_FREEZE
  lea map_freeze_attr(%rip), %rsi
  mov $4, %edx
  syscall
  test %rax, %rax
  js .Lfreeze_failed

  # Freeze denies userspace writes but leaves lookup available.
  mov map_fd(%rip), %eax
  mov %eax, map_lookup_attr(%rip)
  lea key(%rip), %rcx
  mov %rcx, map_lookup_attr+8(%rip)
  lea value_output(%rip), %rcx
  mov %rcx, map_lookup_attr+16(%rip)
  mov $321, %eax
  mov $1, %edi                    # BPF_MAP_LOOKUP_ELEM
  lea map_lookup_attr(%rip), %rsi
  mov $32, %edx
  syscall
  test %rax, %rax
  js .Llookup_failed
  cmpl $0xdeadbeef, value_output(%rip)
  jne .Llookup_value_failed

  # Both update and delete must reach the kernel and be rejected as EPERM.
  mov map_fd(%rip), %eax
  mov %eax, map_update_attr(%rip)
  lea replacement_value(%rip), %rcx
  mov %rcx, map_update_attr+16(%rip)
  mov $321, %eax
  mov $2, %edi                    # BPF_MAP_UPDATE_ELEM
  lea map_update_attr(%rip), %rsi
  mov $32, %edx
  syscall
  cmp $-1, %rax                   # -EPERM
  jne .Lupdate_not_denied

  mov map_fd(%rip), %eax
  mov %eax, map_delete_attr(%rip)
  lea key(%rip), %rcx
  mov %rcx, map_delete_attr+8(%rip)
  mov $321, %eax
  mov $3, %edi                    # BPF_MAP_DELETE_ELEM
  lea map_delete_attr(%rip), %rsi
  mov $32, %edx
  syscall
  cmp $-1, %rax                   # -EPERM
  jne .Ldelete_not_denied

  # Failed mutations must leave the original entry intact.
  mov map_fd(%rip), %eax
  mov %eax, map_lookup_attr(%rip)
  movl $0, value_output(%rip)
  mov $321, %eax
  mov $1, %edi
  lea map_lookup_attr(%rip), %rsi
  mov $32, %edx
  syscall
  test %rax, %rax
  js .Lfinal_lookup_failed
  cmpl $0xdeadbeef, value_output(%rip)
  jne .Lfinal_value_failed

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

.Lcreate_failed:
  mov $11, %edi
  jmp .Lexit
.Linitial_update_failed:
  mov $12, %edi
  jmp .Lclose_exit
.Lfreeze_failed:
  mov $13, %edi
  jmp .Lclose_exit
.Llookup_failed:
  mov $14, %edi
  jmp .Lclose_exit
.Llookup_value_failed:
  mov $15, %edi
  jmp .Lclose_exit
.Lupdate_not_denied:
  mov $16, %edi
  jmp .Lclose_exit
.Ldelete_not_denied:
  mov $17, %edi
  jmp .Lclose_exit
.Lfinal_lookup_failed:
  mov $18, %edi
  jmp .Lclose_exit
.Lfinal_value_failed:
  mov $19, %edi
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
  .ascii "BPF_MAP_FREEZE_OK\n"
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
