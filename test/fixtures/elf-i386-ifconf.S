# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-ifconf.S -o /tmp/elf-i386-ifconf.o
#            ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-i386-ifconf /tmp/elf-i386-ifconf.o
# Queries only the existing interface list; it does not change host networking.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_ioctl, 54
.equ SYS_socketcall, 102
.equ SYS_SOCKET, 1
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SIOCGIFCONF, 0x8912
.equ EFAULT, 14
.equ EBADF, 9
.equ IFCONF32_SIZE, 8
.equ IFREQ32_SIZE, 32

.section .rodata
.Lsuccess:
  .ascii "I386_IFCONF_OK\n"
.Lsuccess_end:

.section .data
.balign 4
.Lsocket_args:
  .long AF_INET
  .long SOCK_DGRAM
  .long 0
.Lifconf:
  .long 0
  .long 0
.Lshort_ifconf:
  .long IFREQ32_SIZE-1
  .long .Lshort_buffer
.Lzero_ifconf:
  .long 0
  .long 1
.Lbad_fd_ifconf:
  .long IFREQ32_SIZE
  .long 1

.section .bss
.balign 4
.Lrecords:
  .skip IFREQ32_SIZE*128
.Lshort_buffer:
  .skip IFREQ32_SIZE

.section .text
.globl _start
.type _start,@function
_start:
  # socket(AF_INET, SOCK_DGRAM, 0) via i386 socketcall.
  movl $SYS_socketcall, %eax
  movl $SYS_SOCKET, %ebx
  movl $.Lsocket_args, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_socket
  movl %eax, %edi

  # A null ifc_buf requests required size in 32-byte guest records.
  movl $0, .Lifconf
  movl $0, .Lifconf+4
  movl $SYS_ioctl, %eax
  movl %edi, %ebx
  movl $SIOCGIFCONF, %ecx
  movl $.Lifconf, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_size_query
  movl .Lifconf, %eax
  testl %eax, %eax
  jle .Lfail_empty
  testl $(IFREQ32_SIZE-1), %eax
  jnz .Lfail_guest_length

  # A too-short non-null buffer must produce no partial ifreq and must not
  # touch the nested buffer.
  movl $0xa5a55a5a, .Lshort_buffer
  movl $SYS_ioctl, %eax
  movl %edi, %ebx
  movl $SIOCGIFCONF, %ecx
  movl $.Lshort_ifconf, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_short
  cmpl $0, .Lshort_ifconf
  jne .Lfail_short_length
  cmpl $0xa5a55a5a, .Lshort_buffer
  jne .Lfail_short_buffer

  # A zero-length non-null output buffer is not dereferenced.
  movl $SYS_ioctl, %eax
  movl %edi, %ebx
  movl $SIOCGIFCONF, %ecx
  movl $.Lzero_ifconf, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_zero_buffer
  cmpl $0, .Lzero_ifconf
  jne .Lfail_zero_length

  # Copy complete i386 records into owned storage and find the pre-existing
  # loopback IPv4 entry. The guest representation is exactly 32 bytes.
  movl $(IFREQ32_SIZE*128), .Lifconf
  movl $.Lrecords, .Lifconf+4
  movl $SYS_ioctl, %eax
  movl %edi, %ebx
  movl $SIOCGIFCONF, %ecx
  movl $.Lifconf, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_read
  movl .Lifconf, %ecx
  testl %ecx, %ecx
  jle .Lfail_empty
  testl $(IFREQ32_SIZE-1), %ecx
  jnz .Lfail_guest_length
  movl $.Lrecords, %esi
.Lfind_loopback:
  cmpl $IFREQ32_SIZE, %ecx
  jb .Lfail_loopback
  cmpb $'l', 0(%esi)
  jne .Lnext_record
  cmpb $'o', 1(%esi)
  jne .Lnext_record
  cmpw $AF_INET, 16(%esi)       # ifr_addr.sa_family
  je .Lfound_loopback
.Lnext_record:
  addl $IFREQ32_SIZE, %esi
  subl $IFREQ32_SIZE, %ecx
  jmp .Lfind_loopback
.Lfound_loopback:
  # Invalid fd is resolved before the nested ifconf pointer is copied.
  movl $SYS_ioctl, %eax
  movl $-1, %ebx
  movl $SIOCGIFCONF, %ecx
  movl $.Lbad_fd_ifconf, %edx
  int $0x80
  cmpl $-EBADF, %eax
  jne .Lfail_bad_fd_order

  movl $SYS_close, %eax
  movl %edi, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $(.Lsuccess_end-.Lsuccess), %edx
  int $0x80
  cmpl $(.Lsuccess_end-.Lsuccess), %eax
  jne .Lfail_write
  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80
  ud2

.Lfail_socket:          movl $11, %ebx; jmp .Lexit_fail
.Lfail_size_query:      movl $12, %ebx; jmp .Lexit_fail
.Lfail_empty:           movl $13, %ebx; jmp .Lexit_fail
.Lfail_guest_length:    movl $14, %ebx; jmp .Lexit_fail
.Lfail_short:           movl $15, %ebx; jmp .Lexit_fail
.Lfail_short_length:    movl $16, %ebx; jmp .Lexit_fail
.Lfail_short_buffer:    movl $17, %ebx; jmp .Lexit_fail
.Lfail_zero_buffer:     movl $18, %ebx; jmp .Lexit_fail
.Lfail_zero_length:     movl $19, %ebx; jmp .Lexit_fail
.Lfail_read:            movl $20, %ebx; jmp .Lexit_fail
.Lfail_loopback:        movl $21, %ebx; jmp .Lexit_fail
.Lfail_bad_fd_order:    movl $22, %ebx; jmp .Lexit_fail
.Lfail_close:           movl $23, %ebx; jmp .Lexit_fail
.Lfail_write:           movl $24, %ebx
.Lexit_fail:
  movl $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
