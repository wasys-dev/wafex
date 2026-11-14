# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  xor %eax, %eax
  xor %ecx, %ecx
  cpuid
  test %eax, %eax
  jz fail
  test %ebx, %ebx
  jz fail
  test %edx, %edx
  jz fail
  test %ecx, %ecx
  jz fail
  mov $1, %eax
  xor %ecx, %ecx
  cpuid
  test $0x08000000, %ecx
  jz done
  xor %ecx, %ecx
  xgetbv
  test $1, %eax
  jz fail
done:
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
