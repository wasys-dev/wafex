# SPDX-License-Identifier: MIT
# Change one immediate in executable memory and call the function again.
# Link with test/fixtures/elf-smc.ld to map the ELF/program headers and provide
# one RWE PT_LOAD containing the code.
# Build from the prototype root with:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-T,test/fixtures/elf-smc.ld \
#   test/fixtures/elf-smc.S -o /tmp/elf-smc
.section .text.smc,"awx",@progbits
.global _start
_start:
  call value_fn
  cmp $1, %eax
  jne fail

  # value_fn begins with `mov $1, %eax`; replace its immediate with 2.
  movb $2, value_fn+1(%rip)
  call value_fn
  cmp $2, %eax
  jne fail

  xor %edi, %edi
  mov $60, %eax
  syscall

fail:
  mov $1, %edi
  mov $60, %eax
  syscall

.p2align 4
value_fn:
  mov $1, %eax
  ret

.section .note.GNU-stack,"",@progbits
