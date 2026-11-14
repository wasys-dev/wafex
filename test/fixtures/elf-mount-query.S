// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-mount-query.S -o /tmp/elf-mount-query && /tmp/elf-mount-query
.global _start
.type _start,@function

.equ SYS_write, 1
.equ SYS_exit, 60
.equ SYS_statmount, 457
.equ SYS_listmount, 458
.equ LSMT_ROOT, -1
.equ STATMOUNT_FS_TYPE, 0x20
.equ STATMOUNT_MNT_POINT, 0x10
.equ MNT_ID_REQ_SIZE_VER1, 32
.equ STATMOUNT_SIZE, 512
.equ STATMOUNT_BUFFER_SIZE, 4096
.equ MOUNT_ID_CAPACITY, 8

.section .text
_start:
  # listmount(LSMT_ROOT) discovers a mount ID in the current namespace.
  movl $24, request(%rip)      # MNT_ID_REQ_SIZE_VER0
  movq $LSMT_ROOT, request+8(%rip)
  movq $0, request+16(%rip)
  movq $0, request+24(%rip)

  # x86 guest size is limited to 4K even though the Wasm host kernel has 64K
  # pages; an unknown nonzero tail must keep Linux's E2BIG result as well.
  movl $4097, request(%rip)
  mov $SYS_listmount, %eax
  lea request(%rip), %rdi
  lea mount_ids(%rip), %rsi
  mov $MOUNT_ID_CAPACITY, %edx
  xor %r10d, %r10d
  syscall
  cmp $-7, %rax               # E2BIG
  jne .Lfail_req_size

  movl $40, request(%rip)
  movq $1, request+32(%rip)
  mov $SYS_listmount, %eax
  lea request(%rip), %rdi
  lea mount_ids(%rip), %rsi
  mov $MOUNT_ID_CAPACITY, %edx
  xor %r10d, %r10d
  syscall
  cmp $-7, %rax               # nonzero future-struct tail
  jne .Lfail_req_tail

  movl $24, request(%rip)
  mov $SYS_listmount, %eax
  lea request(%rip), %rdi
  lea mount_ids(%rip), %rsi
  mov $MOUNT_ID_CAPACITY, %edx
  xor %r10d, %r10d
  syscall
  cmp $-38, %rax              # ENOSYS on a kernel without these syscalls
  je .Lno_syscall
  cmp $-1, %rax               # EPERM in a restricted mount namespace
  je .Lno_permission
  test %rax, %rax
  jle .Lfail_listmount
  cmp $MOUNT_ID_CAPACITY, %rax
  ja .Lfail_listmount

  # Query variable strings for the first returned ID.
  movq mount_ids(%rip), %rax
  movl $MNT_ID_REQ_SIZE_VER1, request(%rip)
  movq %rax, request+8(%rip)
  movq $(STATMOUNT_FS_TYPE|STATMOUNT_MNT_POINT), request+16(%rip)
  mov $SYS_statmount, %eax
  lea request(%rip), %rdi
  lea statmount_buffer(%rip), %rsi
  mov $STATMOUNT_BUFFER_SIZE, %edx
  xor %r10d, %r10d
  syscall
  cmp $-38, %rax
  je .Lno_syscall
  cmp $-1, %rax
  je .Lno_permission
  test %rax, %rax
  js .Lfail_statmount
  cmpl $STATMOUNT_SIZE, statmount_buffer(%rip)
  jbe .Lfail_size
  cmpl $STATMOUNT_BUFFER_SIZE, statmount_buffer(%rip)
  ja .Lfail_size
  movq statmount_buffer+8(%rip), %rax
  and $(STATMOUNT_FS_TYPE|STATMOUNT_MNT_POINT), %eax
  cmp $(STATMOUNT_FS_TYPE|STATMOUNT_MNT_POINT), %eax
  jne .Lfail_mask

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lno_syscall:
  mov $SYS_write, %eax
  mov $1, %edi
  lea no_syscall(%rip), %rsi
  mov $(no_syscall_end-no_syscall), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lno_permission:
  mov $SYS_write, %eax
  mov $1, %edi
  lea no_permission(%rip), %rsi
  mov $(no_permission_end-no_permission), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_listmount: mov $1, %edi; jmp .Lexit
.Lfail_statmount: mov $2, %edi; jmp .Lexit
.Lfail_size:      mov $3, %edi; jmp .Lexit
.Lfail_mask:      mov $4, %edi; jmp .Lexit
.Lfail_req_size:  mov $5, %edi; jmp .Lexit
.Lfail_req_tail:  mov $6, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
success:
  .ascii "mount query: listmount and statmount fields pass\n"
success_end:
no_syscall:
  .ascii "MOUNT_QUERY_NATIVE_NO_SYSCALL\n"
no_syscall_end:
no_permission:
  .ascii "MOUNT_QUERY_NATIVE_NO_PERMISSION\n"
no_permission_end:

.section .data
.balign 8
request:
  .long 24
  .long 0
  .quad LSMT_ROOT
  .quad 0
  .quad 0
  .quad 0

.section .bss
.balign 8
mount_ids:
  .zero 8 * MOUNT_ID_CAPACITY
.balign 8
statmount_buffer:
  .zero STATMOUNT_BUFFER_SIZE

.section .note.GNU-stack,"",@progbits
