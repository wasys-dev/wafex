// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static -no-pie -Wl,--build-id=none \
//   test/fixtures/elf-cache-maintenance.S -o /tmp/elf-cache-maintenance
.global _start
.type _start,@function

.section .bss
.balign 64
cache_target:
  .zero 64

.section .text
_start:
  movabs $0x1122334455667788, %r8
  mov %r8, cache_target(%rip)

  // CLFLUSH is present on most supported x86-64 hosts, but gate the native
  // reference so this fixture can run on a host that lacks the CPUID bit.
  mov $1, %eax
  cpuid
  bt $19, %edx
  jnc .Lcheck_opt_features
  lea cache_target(%rip), %rdi
  .byte 0x0f, 0xae, 0x3f // clflush (%rdi)
  cmpq %r8, cache_target(%rip)
  jne .Lfail_clear

.Lcheck_opt_features:
  mov $0, %eax
  cpuid
  cmp $7, %eax
  jb .Ldone
  mov $7, %eax
  xor %ecx, %ecx
  cpuid

  bt $23, %ebx
  jnc .Lcheck_wb
  lea cache_target(%rip), %rdi
  .byte 0x66, 0x0f, 0xae, 0x3f // clflushopt (%rdi)
  cmpq %r8, cache_target(%rip)
  jne .Lfail_opt

.Lcheck_wb:
  bt $24, %ebx
  jnc .Ldone
  lea cache_target(%rip), %rdi
  .byte 0x66, 0x0f, 0xae, 0x37 // clwb (%rdi)
  cmpq %r8, cache_target(%rip)
  jne .Lfail_wb

.Ldone:
  xor %edi, %edi
  jmp .Lexit
.Lfail_clear:
  mov $1, %edi
  jmp .Lexit
.Lfail_opt:
  mov $2, %edi
  jmp .Lexit
.Lfail_wb:
  mov $3, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
