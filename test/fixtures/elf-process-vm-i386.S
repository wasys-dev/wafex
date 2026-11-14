// SPDX-License-Identifier: MIT
// Exercise the i386 process_vm_* iovec ABI and partial remote-vector transfers.
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-process-vm-i386.S \
//   -o /tmp/elf-process-vm-i386
.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_getpid, 20
.equ SYS_munmap, 91
.equ SYS_mmap2, 192
.equ SYS_process_vm_readv, 347
.equ SYS_process_vm_writev, 348

.section .data
.balign 4
read_target:
  .long 0
write_target:
  .long 0
read_local_iov:
  .long read_target
  .long 4
read_remote_iov:
  .long read_source
  .long 4
write_local_iov:
  .long write_source
  .long 4
write_remote_iov:
  .long write_target
  .long 4
partial_local_iov:
  .long read_target
  .long 8
partial_remote_iov:
  .long read_source
  .long 4
  .long 0
  .long 4
partial_fault_page:
  .long 0
read_source:
  .long 0x13579bdf
write_source:
  .long 0x2468ace0

.section .rodata
success_token:
  .ascii "PROCESS_VM_I386_OK\n"
.set success_token_len, .-success_token

.section .text
.global _start
.type _start,@function
_start:
  mov $SYS_getpid, %eax
  int $0x80
  test %eax, %eax
  js .Lfail
  mov %eax, %ebx
  mov $SYS_process_vm_readv, %eax
  mov $read_local_iov, %ecx
  mov $1, %edx
  mov $read_remote_iov, %esi
  mov $1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $4, %eax
  jne .Lfail
  cmpl $0x13579bdf, read_target
  jne .Lfail

  mov $SYS_getpid, %eax
  int $0x80
  mov %eax, %ebx
  mov $SYS_process_vm_writev, %eax
  mov $write_local_iov, %ecx
  mov $1, %edx
  mov $write_remote_iov, %esi
  mov $1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $4, %eax
  jne .Lfail
  cmpl $0x2468ace0, write_target
  jne .Lfail

  // Make the second remote segment reliably unreadable instead of relying on
  // a numerically high address that may happen to be mapped by the loader.
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $4096, %ecx
  xor %edx, %edx
  mov $0x22, %esi                 // MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail
  mov %eax, partial_fault_page
  mov %eax, partial_remote_iov+8

  // The first remote segment is copied, then the PROT_NONE page faults.
  // Linux returns the transferred prefix rather than discarding it.
  movl $0xdeadbeef, read_target
  mov $SYS_getpid, %eax
  int $0x80
  mov %eax, %ebx
  mov $SYS_process_vm_readv, %eax
  mov $partial_local_iov, %ecx
  mov $1, %edx
  mov $partial_remote_iov, %esi
  mov $2, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $4, %eax
  jne .Lfail
  cmpl $0x13579bdf, read_target
  jne .Lfail

  mov $SYS_munmap, %eax
  mov partial_fault_page, %ebx
  mov $4096, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $success_token, %ecx
  mov $success_token_len, %edx
  int $0x80
  cmp $success_token_len, %eax
  jne .Lfail
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80

.Lfail:
  mov $SYS_exit, %eax
  mov $1, %ebx
  int $0x80
.size _start, .-_start
