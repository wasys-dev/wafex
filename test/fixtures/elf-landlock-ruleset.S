// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-landlock-ruleset.S -o /tmp/elf-landlock-ruleset && /tmp/elf-landlock-ruleset
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_getpid, 39
.equ SYS_write, 1
.equ SYS_mkdirat, 258
.equ SYS_openat, 257
.equ SYS_unlinkat, 263
.equ SYS_landlock_create_ruleset, 444
.equ SYS_landlock_add_rule, 445
.equ SYS_exit, 60

.equ AT_FDCWD, -100
.equ AT_REMOVEDIR, 0x200
.equ O_CLOEXEC, 0x80000
.equ O_DIRECTORY, 0x10000
.equ O_PATH, 0x200000
.equ LANDLOCK_CREATE_RULESET_VERSION, 1
.equ LANDLOCK_RULE_PATH_BENEATH, 1
.equ LANDLOCK_RULE_NET_PORT, 2
.equ LANDLOCK_ACCESS_FS_READ_FILE, (1 << 2)
.equ LANDLOCK_ACCESS_NET_BIND_TCP, (1 << 0)
.equ TEMP_PREFIX_LEN, 18
.equ LANDLOCK_ABI_MIN_NET_PORT, 4

.section .text
_start:
  # Build a private temporary directory name from this process id.
  mov $SYS_getpid, %eax
  syscall
  lea pid_digits_end-1(%rip), %rdi
  movb $0, (%rdi)
  mov $10, %r8d
.Lpid_to_ascii:
  dec %rdi
  xor %edx, %edx
  div %r8
  addb $'0', %dl
  movb %dl, (%rdi)
  test %rax, %rax
  jnz .Lpid_to_ascii
  mov %rdi, %r12

  lea temp_prefix(%rip), %rsi
  lea temp_path(%rip), %rdi
  mov $TEMP_PREFIX_LEN, %ecx
  rep movsb
  mov %r12, %rsi
  lea temp_path+TEMP_PREFIX_LEN(%rip), %rdi
.Lcopy_pid:
  lodsb
  stosb
  test %al, %al
  jnz .Lcopy_pid

  movl $-1, dir_fd(%rip)
  movl $-1, ruleset_fd(%rip)

  mov $SYS_mkdirat, %eax
  mov $AT_FDCWD, %edi
  lea temp_path(%rip), %rsi
  mov $0700, %edx
  syscall
  test %rax, %rax
  jne .Lfail_mkdir

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea temp_path(%rip), %rsi
  mov $(O_PATH|O_DIRECTORY|O_CLOEXEC), %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, dir_fd(%rip)

  # Query the supported ABI before requesting a network access right.
  mov $SYS_landlock_create_ruleset, %eax
  xor %edi, %edi
  xor %esi, %esi
  mov $LANDLOCK_CREATE_RULESET_VERSION, %edx
  syscall
  test %rax, %rax
  js .Lfail_version
  cmp $LANDLOCK_ABI_MIN_NET_PORT, %rax
  jb .Lfail_old_abi
  mov %eax, landlock_version(%rip)

  movq $LANDLOCK_ACCESS_FS_READ_FILE, ruleset_attr(%rip)
  movq $LANDLOCK_ACCESS_NET_BIND_TCP, ruleset_attr+8(%rip)
  movq $0, ruleset_attr+16(%rip)
  mov $SYS_landlock_create_ruleset, %eax
  lea ruleset_attr(%rip), %rdi
  mov $24, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_create
  mov %eax, ruleset_fd(%rip)

  movq $LANDLOCK_ACCESS_FS_READ_FILE, path_rule(%rip)
  mov dir_fd(%rip), %eax
  mov %eax, path_rule+8(%rip)
  mov $SYS_landlock_add_rule, %eax
  mov ruleset_fd(%rip), %edi
  mov $LANDLOCK_RULE_PATH_BENEATH, %esi
  lea path_rule(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_path_rule

  movq $LANDLOCK_ACCESS_NET_BIND_TCP, net_rule(%rip)
  movq $443, net_rule+8(%rip)
  mov $SYS_landlock_add_rule, %eax
  mov ruleset_fd(%rip), %edi
  mov $LANDLOCK_RULE_NET_PORT, %esi
  lea net_rule(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_net_rule

  mov $SYS_close, %eax
  mov ruleset_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_ruleset
  movl $-1, ruleset_fd(%rip)

  mov $SYS_close, %eax
  mov dir_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_directory
  movl $-1, dir_fd(%rip)

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea temp_path(%rip), %rsi
  mov $AT_REMOVEDIR, %edx
  syscall
  test %rax, %rax
  jne .Lfail_rmdir

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_mkdir:             mov $1, %edi; jmp .Lexit
.Lfail_open:              mov $2, %r12d; jmp .Lcleanup
.Lfail_version:           mov $3, %r12d; jmp .Lcleanup
.Lfail_old_abi:           mov $4, %r12d; jmp .Lcleanup
.Lfail_create:            mov $5, %r12d; jmp .Lcleanup
.Lfail_path_rule:         mov $6, %r12d; jmp .Lcleanup
.Lfail_net_rule:          mov $8, %r12d; jmp .Lcleanup
.Lfail_close_ruleset:     mov $9, %r12d; jmp .Lcleanup
.Lfail_close_directory:   mov $10, %r12d; jmp .Lcleanup
.Lfail_rmdir:             mov $11, %r12d
.Lcleanup:
  mov ruleset_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_dirfd
  mov $SYS_close, %eax
  syscall
.Lcleanup_dirfd:
  mov dir_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_rmdir
  mov $SYS_close, %eax
  syscall
.Lcleanup_rmdir:
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea temp_path(%rip), %rsi
  mov $AT_REMOVEDIR, %edx
  syscall
  mov %r12d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
temp_prefix:
  .ascii "/tmp/fex-landlock-"
success:
  .ascii "landlock: ruleset and path/net rules pass\n"
success_end:

.section .data
.balign 8
dir_fd:
  .long -1
ruleset_fd:
  .long -1
landlock_version:
  .long 0
  .long 0
temp_path:
  .zero 64
pid_digits:
  .zero 16
pid_digits_end:
ruleset_attr:
  .quad 0, 0, 0
path_rule:
  .quad 0
  .long -1
net_rule:
  .quad 0, 0

.section .note.GNU-stack,"",@progbits
