# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-flags-lahf.S -o /tmp/elf-flags-lahf && /tmp/elf-flags-lahf
.text
.global _start
_start:
  # Load an x87 environment with every stack slot empty, then save it again.
  # This drives FEX's full-tag-word to abridged-tag conversion.
  fldenv x87_env_in(%rip)
  fnstenv x87_env_out(%rip)
  cmpw $0xffff, x87_env_out+8(%rip)
  jne .Lfail

  # ROR's immediate-one path reconstructs OF from the result's top bits.
  # SAHF seeds CF/PF/AF/ZF/SF so LAHF can verify the unchanged flags plus CF.
  xor %eax, %eax
  mov $0x02, %ah
  sahf
  mov $0x80000001, %eax
  ror $1, %eax
  pushfq
  pop %r9
  mov %eax, %edx
  lahf
  mov %ah, %bl
  cmp $0x03, %bl
  jne .Lfail
  test $0x800, %r9
  jne .Lfail
  cmp $0xc0000000, %edx
  jne .Lfail

  # This input makes ROR set OF while retaining all five SAHF flags.
  mov $0xff, %ah
  sahf
  mov $1, %eax
  ror $1, %eax
  pushfq
  pop %r9
  mov %eax, %edx
  lahf
  mov %ah, %bl
  cmp $0xd7, %bl
  jne .Lfail
  test $0x800, %r9
  jz .Lfail
  cmp $0x80000000, %edx
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
x87_env_in:
  .long 0x0000037f
  .long 0
  .long 0x0000ffff
  .long 0
  .long 0
  .long 0
  .long 0
x87_env_out:
  .zero 28

.section .note.GNU-stack,"",@progbits
