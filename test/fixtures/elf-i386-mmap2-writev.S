// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-mmap2-writev.S \
//   -o /tmp/elf-i386-mmap2-writev
// This is an ELF32/EM_386 program: mmap2 a writable page, populate payload and
// two 32-bit iovec entries there, write both vectors, then unmap the page.

.equ SYS_writev, 146
.equ SYS_munmap, 91
.equ SYS_exit, 1
.equ SYS_mmap2, 192
.equ PAGE_SIZE, 4096

.section .text
.globl _start
.type _start,@function
_start:
  # mmap2(NULL, PAGE_SIZE, PROT_READ|PROT_WRITE,
  #       MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $PAGE_SIZE, %ecx
  mov $3, %edx
  mov $0x22, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_mmap
  mov %eax, %ebp

  # Two short payloads add up to the exact success line.
  movl $0x36383349, 0(%ebp)       # "I386"
  movl $0x414d4d5f, 4(%ebp)       # "_MMA"
  movl $0x005f3250, 8(%ebp)       # "P2_\0"
  movl $0x54495257, 16(%ebp)      # "WRIT"
  movl $0x4f5f5645, 20(%ebp)      # "EV_O"
  movl $0x00000a4b, 24(%ebp)      # "K\n"

  # iovec[0] = {page, 11}; iovec[1] = {page + 16, 10}.
  mov %ebp, %eax
  mov %eax, 64(%ebp)
  movl $11, 68(%ebp)
  add $16, %eax
  mov %eax, 72(%ebp)
  movl $10, 76(%ebp)

  mov $SYS_writev, %eax
  mov $1, %ebx
  lea 64(%ebp), %ecx
  mov $2, %edx
  int $0x80
  cmp $21, %eax
  jne .Lfail_writev

  mov $SYS_munmap, %eax
  mov %ebp, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_munmap

  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_mmap:
  mov $11, %ebx
  jmp .Lexit
.Lfail_writev:
  mov $12, %ebx
  jmp .Lexit
.Lfail_munmap:
  mov $13, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
