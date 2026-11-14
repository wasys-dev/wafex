// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-execfn-auxv.S \
//   -o /tmp/elf-execfn-auxv
// Run with the private Linux/FEX launcher and --guest-arg execfn-parent.
// The image first re-execs by a relative pathname, then with AT_EMPTY_PATH.
// Each child uses a custom argv[0] and verifies its separate AT_EXECFN value.

.equ SYS_write, 1
.equ SYS_openat, 257
.equ SYS_execve, 59
.equ SYS_execveat, 322
.equ SYS_exit, 60
.equ AT_FDCWD, -100
.equ AT_EMPTY_PATH, 0x1000
.equ AT_NULL, 0
.equ AT_PLATFORM, 15
.equ AT_BASE_PLATFORM, 24
.equ AT_EXECFN, 31

.section .rodata
.Lparent_argument:
  .asciz "execfn-parent"
.Lchild_relative_argument:
  .asciz "execfn-child-relative"
.Lchild_fd_argument:
  .asciz "execfn-child-fd"
.Lchild_argv0:
  .asciz "execfn-custom-argv0"
.Lexec_path:
  .asciz "./x86-write-exit.elf"
.Lempty_path:
  .asciz ""
.Lexpected_execfn_relative:
  .asciz "./x86-write-exit.elf"
.Lexpected_platform:
  .asciz "x86_64"
.Lsuccess:
  .ascii "EXECFN_AUXV_OK\n"
.set SUCCESS_SIZE, .-.Lsuccess

.section .bss
.balign 8
.Lfd_execfn:
  .zero 32

.section .text
.global _start
.type _start,@function
_start:
  mov %rsp, %r12
  cmpq $3, 0(%r12)
  je .Lchild_fd
  cmpq $2, 0(%r12)
  jne .Lbad_argc

  mov 16(%r12), %rdi
  lea .Lchild_relative_argument(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  je .Lchild_relative

  mov 16(%r12), %rdi
  lea .Lparent_argument(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_phase

  // execve the relative pathname with an argv[0] that is intentionally different.
  sub $32, %rsp
  lea .Lchild_argv0(%rip), %rax
  mov %rax, 0(%rsp)
  lea .Lchild_relative_argument(%rip), %rax
  mov %rax, 8(%rsp)
  movq $0, 16(%rsp)
  movq $0, 24(%rsp)
  mov $SYS_execve, %eax
  lea .Lexec_path(%rip), %rdi
  mov %rsp, %rsi
  lea 24(%rsp), %rdx
  syscall
  neg %eax
  add $40, %eax
  mov %eax, %edi
  jmp .Lexit

.Lchild_relative:
  mov 8(%r12), %rdi
  lea .Lchild_argv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv0
  mov 16(%r12), %rdi
  lea .Lchild_relative_argument(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_phase
  lea .Lexpected_execfn_relative(%rip), %r15
  jmp .Lvalidate_auxv

.Lchild_fd:
  mov 8(%r12), %rdi
  lea .Lchild_argv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv0
  mov 16(%r12), %rdi
  lea .Lchild_fd_argument(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_phase
  mov 24(%r12), %r15
  test %r15, %r15
  jz .Lbad_execfn

.Lvalidate_auxv:
  // Find AT_EXECFN after the terminating envp pointer.
  mov 0(%r12), %rcx
  lea 16(%r12,%rcx,8), %r13
.Lskip_envp:
  mov (%r13), %rax
  add $8, %r13
  test %rax, %rax
  jne .Lskip_envp
  mov %r13, %r14
.Lfind_execfn:
  mov 0(%r13), %rax
  cmp $AT_EXECFN, %rax
  je .Lcheck_execfn
  cmp $AT_NULL, %rax
  je .Lbad_execfn
  add $16, %r13
  jmp .Lfind_execfn
.Lcheck_execfn:
  mov 8(%r13), %rdi
  test %rdi, %rdi
  jz .Lbad_execfn
  mov %r15, %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_execfn

  // Both platform entries must point to readable guest strings with the
  // x86-64 platform value. AT_BASE_PLATFORM remains separate from AT_PLATFORM.
  mov %r14, %r13
  xor %ebx, %ebx
.Lfind_platforms:
  mov 0(%r13), %rax
  test %rax, %rax
  je .Lcheck_platforms_complete
  cmp $AT_PLATFORM, %rax
  je .Lcheck_at_platform
  cmp $AT_BASE_PLATFORM, %rax
  je .Lcheck_at_base_platform
  add $16, %r13
  jmp .Lfind_platforms
.Lcheck_at_platform:
  mov 8(%r13), %rdi
  test %rdi, %rdi
  jz .Lbad_platform
  lea .Lexpected_platform(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_platform
  or $1, %bl
  add $16, %r13
  jmp .Lfind_platforms
.Lcheck_at_base_platform:
  mov 8(%r13), %rdi
  test %rdi, %rdi
  jz .Lbad_platform
  lea .Lexpected_platform(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_platform
  or $2, %bl
  add $16, %r13
  jmp .Lfind_platforms
.Lcheck_platforms_complete:
  cmp $3, %bl
  jne .Lbad_platform
  cmpq $3, 0(%r12)
  je .Lsuccess_exit

.Lexec_empty_path:
  // Open the same image and format the original FD name before execveat.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lexec_path(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lbad_open
  mov %eax, %r15d

  // Build /dev/fd/<original caller fd> in writable storage.
  lea .Lfd_execfn(%rip), %rdi
  movabs $0x2f64662f7665642f, %rax
  mov %rax, 0(%rdi)
  lea 31(%rdi), %r8
  movb $0, (%r8)
  mov %r15d, %eax
  mov $10, %ecx
.Lformat_fd_digits:
  xor %edx, %edx
  div %ecx
  add $'0', %dl
  dec %r8
  mov %dl, (%r8)
  test %eax, %eax
  jne .Lformat_fd_digits
  mov %r8, %rsi
  lea 8(%rdi), %r9
.Lshift_fd_digits:
  movb (%rsi), %al
  movb %al, (%r9)
  inc %rsi
  inc %r9
  test %al, %al
  jne .Lshift_fd_digits

  // execveat(fd, "", {custom argv[0], marker, expected path, NULL}, NULL,
  //         AT_EMPTY_PATH). The path string is copied to the new argument block.
  sub $64, %rsp
  lea .Lchild_argv0(%rip), %rax
  mov %rax, 0(%rsp)
  lea .Lchild_fd_argument(%rip), %rax
  mov %rax, 8(%rsp)
  lea 32(%rsp), %rax
  mov %rax, 16(%rsp)
  movq $0, 24(%rsp)
  lea .Lfd_execfn(%rip), %rsi
  lea 32(%rsp), %rdi
.Lcopy_fd_execfn:
  movb (%rsi), %al
  movb %al, (%rdi)
  inc %rsi
  inc %rdi
  test %al, %al
  jne .Lcopy_fd_execfn
  mov %r15d, %edi
  lea .Lempty_path(%rip), %rsi
  mov %rsp, %rdx
  lea 24(%rsp), %r10
  mov $AT_EMPTY_PATH, %r8d
  mov $SYS_execveat, %eax
  syscall
  neg %eax
  add $40, %eax
  mov %eax, %edi
  jmp .Lexit

.Lsuccess_exit:
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $SUCCESS_SIZE, %edx
  syscall
  cmp $SUCCESS_SIZE, %rax
  jne .Lbad_write
  mov $7, %edi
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

.Lbad_argc:
  mov $31, %edi
  jmp .Lexit
.Lbad_phase:
  mov $32, %edi
  jmp .Lexit
.Lbad_argv0:
  mov $33, %edi
  jmp .Lexit
.Lbad_execfn:
  mov $34, %edi
  jmp .Lexit
.Lbad_platform:
  mov $35, %edi
  jmp .Lexit
.Lbad_write:
  mov $36, %edi
  jmp .Lexit
.Lbad_open:
  mov $37, %edi
  jmp .Lexit
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
