// SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 4
sswb_low: .short -200, -129, -128, -1, 0, 1, 127, 128
sswb_high: .short 200, 32767, -32768, -300, 42, 55, 99, 100
ssdw_low: .long -2147483648, -32769, 32767, 2147483647
ssdw_high: .long -32768, 32768, 123, -123
uswb_low: .short -1, 0, 1, 254, 255, 256, 127, 32767
uswb_high: .short -32768, -256, 42, 255, 256, 500, 1000, 2
usdw_low: .long -1, 0, 65535, 65536
usdw_high: .long 2147483647, -2147483648, 42, 32768
result: .zero 16

.section .text
_start:
  lea sswb_low(%rip), %rax
  movdqu (%rax), %xmm0
  lea sswb_high(%rip), %rax
  movdqu (%rax), %xmm1
  packsswb %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  lea ssdw_low(%rip), %rax
  movdqu (%rax), %xmm0
  lea ssdw_high(%rip), %rax
  movdqu (%rax), %xmm1
  packssdw %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  lea uswb_low(%rip), %rax
  movdqu (%rax), %xmm0
  lea uswb_high(%rip), %rax
  movdqu (%rax), %xmm1
  packuswb %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  lea usdw_low(%rip), %rax
  movdqu (%rax), %xmm0
  lea usdw_high(%rip), %rax
  movdqu (%rax), %xmm1
  packusdw %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
