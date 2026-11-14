// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-process-vm-self.S -o /tmp/elf-process-vm-self && /tmp/elf-process-vm-self
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_getpid, 39
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_gettid, 186
.equ SYS_process_vm_readv, 310
.equ SYS_process_vm_writev, 311
.equ SYS_exit, 60

.equ PROT_READ_WRITE, 3
.equ MAP_FIXED_NOREPLACE_PRIVATE_ANONYMOUS, 0x100022
.equ GUEST_PAGE, 0x400000000000

.section .text
_start:
  movq $0, mapping_base(%rip)
  mov $SYS_getpid, %eax
  syscall
  mov %eax, test_pid(%rip)

  # process_vm_readv: two local buffers consume two remote vectors in order.
  lea read_local_a(%rip), %rax
  mov %rax, local_read_iov(%rip)
  movq $2, local_read_iov+8(%rip)
  lea read_local_b(%rip), %rax
  mov %rax, local_read_iov+16(%rip)
  movq $3, local_read_iov+24(%rip)
  lea read_remote_a(%rip), %rax
  mov %rax, remote_read_iov(%rip)
  movq $2, remote_read_iov+8(%rip)
  lea read_remote_b(%rip), %rax
  mov %rax, remote_read_iov+16(%rip)
  movq $3, remote_read_iov+24(%rip)

  mov $SYS_process_vm_readv, %eax
  mov test_pid(%rip), %edi
  lea local_read_iov(%rip), %rsi
  mov $2, %edx
  lea remote_read_iov(%rip), %r10
  mov $2, %r8d
  xor %r9d, %r9d
  syscall
  cmp $5, %rax
  jne .Lfail_readv
  cmpw $0x6261, read_local_a(%rip)
  jne .Lfail_readv_data
  cmpl $0x00656463, read_local_b(%rip)
  jne .Lfail_readv_data

  # process_vm_writev uses the same two-vector order and accepts the current
  # thread ID as the target process identifier.
  lea write_local_a(%rip), %rax
  mov %rax, local_write_iov(%rip)
  movq $2, local_write_iov+8(%rip)
  lea write_local_b(%rip), %rax
  mov %rax, local_write_iov+16(%rip)
  movq $3, local_write_iov+24(%rip)
  lea write_remote_a(%rip), %rax
  mov %rax, remote_write_iov(%rip)
  movq $2, remote_write_iov+8(%rip)
  lea write_remote_b(%rip), %rax
  mov %rax, remote_write_iov+16(%rip)
  movq $3, remote_write_iov+24(%rip)
  mov $SYS_gettid, %eax
  syscall
  mov %eax, %edi
  lea local_write_iov(%rip), %rsi
  mov $2, %edx
  lea remote_write_iov(%rip), %r10
  mov $2, %r8d
  xor %r9d, %r9d
  mov $SYS_process_vm_writev, %eax
  syscall
  cmp $5, %rax
  jne .Lfail_writev
  cmpw $0x3231, write_remote_a(%rip)
  jne .Lfail_writev_data
  cmpl $0x00353433, write_remote_b(%rip)
  jne .Lfail_writev_data

  # Reserve exactly one guest page at a fixed address for fault-prefix checks.
  mov $SYS_mmap, %eax
  movabs $GUEST_PAGE, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_FIXED_NOREPLACE_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  movabs $GUEST_PAGE, %r12
  cmp %r12, %rax
  jne .Lfail_mmap
  mov %rax, mapping_base(%rip)

  # The read destination crosses into an unmapped second page. The first two
  # bytes are committed and become the successful prefix.
  lea 4094(%r12), %rax
  mov %rax, fault_local_read_iov(%rip)
  movq $4, fault_local_read_iov+8(%rip)
  lea fault_source(%rip), %rax
  mov %rax, fault_remote_read_iov(%rip)
  movq $4, fault_remote_read_iov+8(%rip)
  mov $SYS_process_vm_readv, %eax
  mov test_pid(%rip), %edi
  lea fault_local_read_iov(%rip), %rsi
  mov $1, %edx
  lea fault_remote_read_iov(%rip), %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $2, %rax
  jne .Lfail_read_prefix
  cmpw $0x5857, 4094(%r12)
  jne .Lfail_read_prefix_data

  # For writev, the local source is fully readable but the remote destination
  # faults after two bytes at the next page boundary.
  lea fault_write_source(%rip), %rax
  mov %rax, fault_local_write_iov(%rip)
  movq $4, fault_local_write_iov+8(%rip)
  lea 4094(%r12), %rax
  mov %rax, fault_remote_write_iov(%rip)
  movq $4, fault_remote_write_iov+8(%rip)
  mov $SYS_process_vm_writev, %eax
  mov test_pid(%rip), %edi
  lea fault_local_write_iov(%rip), %rsi
  mov $1, %edx
  lea fault_remote_write_iov(%rip), %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $2, %rax
  jne .Lfail_write_prefix
  cmpw $0x4241, 4094(%r12)
  jne .Lfail_write_prefix_data

  # Flags precede local-vector import, while malformed local vectors fail
  # before remote-vector lookup.
  mov $SYS_process_vm_readv, %eax
  mov $-1, %edi
  mov $1, %rsi
  mov $1, %edx
  mov $1, %r10
  mov $1, %r8d
  mov $1, %r9d
  syscall
  cmp $-22, %rax
  jne .Lfail_flags

  # Both vector-count limits precede reading the corresponding descriptors.
  mov $SYS_process_vm_readv, %eax
  mov $-1, %edi
  mov $1, %rsi
  mov $1025, %edx
  mov $1, %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-22, %rax
  jne .Lfail_local_count

  mov $SYS_process_vm_readv, %eax
  mov test_pid(%rip), %edi
  lea local_read_iov(%rip), %rsi
  mov $2, %edx
  mov $1, %r10
  mov $1025, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-22, %rax
  jne .Lfail_remote_count

  mov $SYS_process_vm_readv, %eax
  mov test_pid(%rip), %edi
  mov $1, %rsi
  mov $1, %edx
  lea remote_read_iov(%rip), %r10
  mov $2, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_iov

  # An empty imported local iterator bypasses remote import and PID lookup.
  movq $1, zero_local_iov(%rip)
  movq $0, zero_local_iov+8(%rip)
  mov $SYS_process_vm_readv, %eax
  mov $-1, %edi
  lea zero_local_iov(%rip), %rsi
  mov $1, %edx
  mov $1, %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  jne .Lfail_zero_local

  # An all-zero remote list also returns before target-PID lookup.
  lea read_local_a(%rip), %rax
  mov %rax, one_local_iov(%rip)
  movq $1, one_local_iov+8(%rip)
  movq $1, zero_remote_iov(%rip)
  movq $0, zero_remote_iov+8(%rip)
  mov $SYS_process_vm_readv, %eax
  mov $-1, %edi
  lea one_local_iov(%rip), %rsi
  mov $1, %edx
  lea zero_remote_iov(%rip), %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  jne .Lfail_zero_remote

  # Local iovec import rejects an x86 user address at TASK_MAX before the
  # empty remote iterator can take its zero-byte fast return.
  movabs $0x0001000000000000, %rax
  mov %rax, bad_local_iov(%rip)
  movq $1, bad_local_iov+8(%rip)
  mov $SYS_process_vm_readv, %eax
  mov test_pid(%rip), %edi
  lea bad_local_iov(%rip), %rsi
  mov $1, %edx
  lea zero_remote_iov(%rip), %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-14, %rax
  jne .Lfail_local_range

  mov $SYS_munmap, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail_munmap
  movq $0, mapping_base(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_readv:             mov $1, %r14d; jmp .Lcleanup
.Lfail_readv_data:        mov $2, %r14d; jmp .Lcleanup
.Lfail_writev:            mov $3, %r14d; jmp .Lcleanup
.Lfail_writev_data:       mov $4, %r14d; jmp .Lcleanup
.Lfail_mmap:              mov $5, %r14d; jmp .Lcleanup
.Lfail_read_prefix:       mov $6, %r14d; jmp .Lcleanup
.Lfail_read_prefix_data:  mov $8, %r14d; jmp .Lcleanup
.Lfail_write_prefix:      mov $9, %r14d; jmp .Lcleanup
.Lfail_write_prefix_data: mov $10, %r14d; jmp .Lcleanup
.Lfail_flags:             mov $11, %r14d; jmp .Lcleanup
.Lfail_local_count:       mov $16, %r14d; jmp .Lcleanup
.Lfail_remote_count:      mov $17, %r14d; jmp .Lcleanup
.Lfail_bad_iov:           mov $12, %r14d; jmp .Lcleanup
.Lfail_zero_local:        mov $13, %r14d; jmp .Lcleanup
.Lfail_zero_remote:       mov $14, %r14d; jmp .Lcleanup
.Lfail_munmap:            mov $15, %r14d; jmp .Lcleanup
.Lfail_local_range:       mov $18, %r14d; jmp .Lcleanup
.Lcleanup:
  mov mapping_base(%rip), %rdi
  test %rdi, %rdi
  jz .Lexit_status
  mov $SYS_munmap, %eax
  mov $4096, %esi
  syscall
.Lexit_status:
  mov %r14d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
read_remote_a:
  .ascii "ab"
read_remote_b:
  .ascii "cde"
write_local_a:
  .ascii "12"
write_local_b:
  .ascii "345"
fault_source:
  .ascii "WXYZ"
fault_write_source:
  .ascii "ABCD"
success:
  .ascii "process_vm self: vectors and partial faults pass\n"
success_end:

.section .data
.balign 8
test_pid:
  .long 0
mapping_base:
  .quad 0
local_read_iov:
  .zero 32
remote_read_iov:
  .zero 32
local_write_iov:
  .zero 32
remote_write_iov:
  .zero 32
fault_local_read_iov:
  .zero 16
fault_remote_read_iov:
  .zero 16
fault_local_write_iov:
  .zero 16
fault_remote_write_iov:
  .zero 16
zero_local_iov:
  .zero 16
one_local_iov:
  .zero 16
zero_remote_iov:
  .zero 16
bad_local_iov:
  .zero 16
read_local_a:
  .zero 2
read_local_b:
  .zero 3
  .zero 1
write_remote_a:
  .zero 2
write_remote_b:
  .zero 3
  .zero 1

.section .note.GNU-stack,"",@progbits
