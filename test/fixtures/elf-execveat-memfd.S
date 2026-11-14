// SPDX-License-Identifier: MIT
// Build the child as a static PIE, convert it to a binary object, then link
// this fixture with that object:
//   cc --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//     -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-execveat-memfd-child.S \
//     -o child.elf
//   objcopy -I binary -O elf64-x86-64 -B i386:x86-64 child.elf child_blob.o
//   cc --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//     -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-execveat-memfd.S \
//     child_blob.o -o /tmp/elf-execveat-memfd

.equ SYS_write, 1
.equ SYS_exit, 60
.equ SYS_lseek, 8
.equ SYS_memfd_create, 319
.equ SYS_execveat, 322
.equ MFD_CLOEXEC, 0x0001
.equ MFD_EXEC, 0x0010
.equ AT_EMPTY_PATH, 0x1000

.section .rodata
.Lmemfd_name:
  .asciz "execveat-static-child"
.Lempty_path:
  .byte 0
.Lchild_argv0:
  .asciz "memfd-child"
.Lchild_argument:
  .asciz "child-argument"
.Lchild_environment:
  .asciz "MEMFD_CHILD_ENV=present"
.Lchild_environment_empty:
  .asciz "MEMFD_CHILD_ENV=empty"
.Lchild_environment_null:
  .asciz "MEMFD_CHILD_ENV=null"
.Lmode_empty:
  .asciz "empty"
.Lmode_null:
  .asciz "null"
.Lmode_binfmt:
  .asciz "binfmt"
.Lparent_binfmt_argv0:
  .asciz "binfmt-custom-argv0"

.section .text
.global _start
.type _start,@function
_start:
  // Optional runner argument selects an empty argv vector or a null argv
  // pointer; the default exercises caller-supplied argv[0] and argv[1].
  xor %ebx, %ebx
  cmpq $2, 0(%rsp)
  jb .Lmode_selected
  mov 16(%rsp), %rdi
  lea .Lmode_empty(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Ltry_null_mode
  mov $1, %ebx
  jmp .Lmode_selected
.Ltry_null_mode:
  mov 16(%rsp), %rdi
  lea .Lmode_null(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Ltry_binfmt_mode
  mov $2, %ebx
  jmp .Lmode_selected
.Ltry_binfmt_mode:
  mov 16(%rsp), %rdi
  lea .Lmode_binfmt(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lmode_selected
  mov $3, %ebx
.Lmode_selected:
  cmp $3, %ebx
  jne .Lcreate_memfd
  mov 8(%rsp), %rdi
  lea .Lparent_binfmt_argv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lfail_parent_argv0
.Lcreate_memfd:
  // This is a compact static guest which writes another complete x86-64 ELF
  // to an executable memfd and replaces itself via execveat(AT_EMPTY_PATH).
  mov $SYS_memfd_create, %eax
  lea .Lmemfd_name(%rip), %rdi
  mov $(MFD_CLOEXEC|MFD_EXEC), %esi
  cmp $3, %ebx
  jne .Lcreate_memfd_flags_ready
  mov $MFD_EXEC, %esi
.Lcreate_memfd_flags_ready:
  syscall
  test %rax, %rax
  js .Lfail_memfd
  mov %eax, %r12d

  lea _binary_child_elf_start(%rip), %r13
  lea _binary_child_elf_end(%rip), %r14
  sub %r13, %r14
.Lwrite_child:
  test %r14, %r14
  jz .Lrewind_child
  mov $SYS_write, %eax
  mov %r12d, %edi
  mov %r13, %rsi
  mov %r14, %rdx
  syscall
  test %rax, %rax
  jle .Lfail_write
  add %rax, %r13
  sub %rax, %r14
  jmp .Lwrite_child

.Lrewind_child:
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_seek

  // Keep argv/envp on the existing guest stack; no dynamic host pointers or
  // helper ABI are involved in this test.
  cmp $1, %ebx
  je .Lbuild_empty_argv
  cmp $2, %ebx
  je .Lbuild_null_argv
  sub $40, %rsp
  lea .Lchild_argv0(%rip), %rax
  mov %rax, 0(%rsp)
  lea .Lchild_argument(%rip), %rax
  mov %rax, 8(%rsp)
  movq $0, 16(%rsp)
  lea .Lchild_environment(%rip), %rax
  mov %rax, 24(%rsp)
  movq $0, 32(%rsp)
  mov %rsp, %r15
  lea 24(%rsp), %r14
  jmp .Lexec_child

.Lbuild_empty_argv:
  sub $24, %rsp
  movq $0, 0(%rsp)
  lea .Lchild_environment_empty(%rip), %rax
  mov %rax, 8(%rsp)
  movq $0, 16(%rsp)
  mov %rsp, %r15
  lea 8(%rsp), %r14
  jmp .Lexec_child

.Lbuild_null_argv:
  sub $24, %rsp
  lea .Lchild_environment_null(%rip), %rax
  mov %rax, 8(%rsp)
  movq $0, 16(%rsp)
  xor %r15d, %r15d
  lea 8(%rsp), %r14

.Lexec_child:
  mov $SYS_execveat, %eax
  mov %r12d, %edi
  lea .Lempty_path(%rip), %rsi
  mov %r15, %rdx
  mov %r14, %r10
  mov $AT_EMPTY_PATH, %r8d
  syscall
  // A successful exec never returns. Encode a host errno into the exit status
  // for diagnosis; the expected child exit is 7.
  neg %eax
  add $40, %eax
  mov %eax, %edi
  jmp .Lexit

.Lstrcmp:
  xor %eax, %eax
.Lstrcmp_loop:
  movzbl (%rdi), %ecx
  cmpb (%rsi), %cl
  jne .Lstrcmp_fail
  test %cl, %cl
  jz .Lstrcmp_done
  inc %rdi
  inc %rsi
  jmp .Lstrcmp_loop
.Lstrcmp_fail:
  mov $1, %eax
.Lstrcmp_done:
  ret

.Lfail_memfd:
  mov $20, %edi
  jmp .Lexit
.Lfail_write:
  mov $21, %edi
  jmp .Lexit
.Lfail_seek:
  mov $22, %edi
  jmp .Lexit
.Lfail_parent_argv0:
  mov $23, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
