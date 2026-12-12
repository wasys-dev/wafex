# SPDX-License-Identifier: MIT
# Real i386 loop exits, aliases, interrupted inputs/outputs and exact restart.
# Build with cc -m32 -static -nostdlib -Wl,--build-id=none test/elf-scalar-loop32.S -o scalar-loop32
# Success prints "scalar edges ok". A failure exits with its stage number.
.equ RT_SIGACTION, 174
.equ RT_SIGRETURN, 173
.equ MPROTECT, 125
.equ SIGSEGV, 11
.equ SEGV_ACCERR, 2
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ UC_EDX, 56
.equ UC_ECX, 60
.equ UC_EAX, 64
.equ UC_EIP, 76

.text
.globl _start
.macro check lhs,rhs
  cmpl \lhs,\rhs
  jne fail
.endm
.macro protect where,prot
  mov $MPROTECT,%eax
  mov $\where,%ebx
  mov $4096,%ecx
  mov $\prot,%edx
  int $0x80
  test %eax,%eax
  jnz fail
.endm
_start:
  mov $RT_SIGACTION,%eax
  mov $SIGSEGV,%ebx
  mov $action,%ecx
  xor %edx,%edx
  mov $8,%esi
  int $0x80
  test %eax,%eax
  jnz fail
  movl $10,stage
  mov $src,%ecx
  mov $src+196608,%edx
  mov $0xa5170b6c,%eax
  call fill
  pushfl
  pop %esi
  and $0x8d5,%esi
  check $0x44,%esi
  check %edx,%ecx
  check $0xa5170b6c,%eax
  check %eax,src
  check %eax,src+196604
  movl $20,stage
  # The last load and comparison must come from a real iteration.
  movl $0x192d275a,src+196604
  mov $src,%ecx
  mov $dst,%edx
  mov $dst+196608,%ebx
  call copy
  pushfl
  pop %esi
  and $0x8d5,%esi
  check $0x44,%esi
  check $src+196608,%ecx
  check %ebx,%edx
  check $0x192d275a,%eax
  check %eax,dst+196604
  check $0xa5170b6c,dst+131072
  movl $30,stage
  # Propagating overlap: the final store reads what the previous store wrote.
  movl $0x71234567,dst
  mov $dst,%ecx
  mov $dst+4,%edx
  mov $dst+8204,%ebx
  call copy
  check $0x71234567,%eax
  check %eax,dst+8200
  movl $40,stage
  movl $0x7ec09157,src+1
  mov $src+1,%ecx
  mov $dst+3,%edx
  mov $dst+8195,%ebx
  call copy
  check $0x7ec09157,dst+3
  check $0x192d275a,dst+196604
  movl $50,stage
  # Same number and size of stores but the last value differs.
  mov $dst,%ecx
  mov $dst+4096,%edx
  mov $0xff11,%eax
  mov $0xaabb,%ebx
  call variant
  check $0xaabb,dst+12
  check $0xaabb,dst+4092
  check $0xff11,dst+4088

  # Fault on the first load of a page. Neither pointer has advanced.
  movl $60,stage
  movl $0x4c55abcd,src+4092
  movl $0x2a18fecd,src+4096
  movl $0xab12e102,dst+4096
  protect src+4096,0
  mov $src,%ecx
  mov $dst,%edx
  mov $dst+8192,%ebx
  call copy
  check $1,seen
  check $0x2a18fecd,dst+4096
  # Fault on the store. Both increments have already retired.
  movl $70,stage
  movl $0x17b2d1c4,dst+4096
  protect dst+4096,1
  mov $src,%ecx
  mov $dst,%edx
  mov $dst+8192,%ebx
  call copy
  check $2,seen
  check $0x2a18fecd,dst+4096
  # Three stores have retired before the fourth touches the next page.
  movl $80,stage
  movl $0x12689fa3,dst+4096
  movl $0x15778c9a,dst+8196
  protect dst+4096,1
  mov $dst+4,%ecx
  mov $dst+8196,%edx
  mov $0xe164ec87,%eax
  call fill
  check $3,seen
  check $0xe164ec87,dst+4096
  check $0xe164ec87,dst+8192
  check $0x15778c9a,dst+8196
  mov $4,%eax
  mov $1,%ebx
  mov $message,%ecx
  mov $message_end-message,%edx
  int $0x80
  mov $1,%eax
  xor %ebx,%ebx
  int $0x80
.p2align 4
copy:
  mov (%ecx),%eax
  add $4,%edx
  add $4,%ecx
copy_store:
  mov %eax,-4(%edx)
  cmp %ebx,%edx
  jne copy
  ret
.p2align 4
fill:
  mov %eax,(%ecx)
  mov %eax,4(%ecx)
  mov %eax,8(%ecx)
fill_last:
  mov %eax,12(%ecx)
  add $16,%ecx
  cmp %edx,%ecx
  jne fill
  ret
.p2align 4
variant:
  mov %eax,(%ecx)
  mov %eax,4(%ecx)
  mov %eax,8(%ecx)
  mov %ebx,12(%ecx)
  add $16,%ecx
  cmp %edx,%ecx
  jne variant
  ret
handler:
  mov 8(%esp),%edi
  mov 12(%esp),%esi
  check $SIGSEGV,4(%esp)
  check $SEGV_ACCERR,8(%edi)
  incl seen
  cmpl $1,seen
  jne second
  incl stage
  check $src+4096,12(%edi)
  check $copy,UC_EIP(%esi)
  incl stage
  check $src+4096,UC_ECX(%esi)
  check $dst+4096,UC_EDX(%esi)
  check $0x4c55abcd,UC_EAX(%esi)
  check $0x4c55abcd,dst+4092
  check $0xab12e102,dst+4096
  protect src+4096,3
  ret
second:
  cmpl $2,seen
  jne third
  incl stage
  check $dst+4096,12(%edi)
  check $copy_store,UC_EIP(%esi)
  incl stage
  check $src+4100,UC_ECX(%esi)
  check $dst+4100,UC_EDX(%esi)
  check $0x2a18fecd,UC_EAX(%esi)
  check $0x17b2d1c4,dst+4096
  protect dst+4096,3
  ret
third:
  check $3,seen
  incl stage
  check $dst+4096,12(%edi)
  check $fill_last,UC_EIP(%esi)
  incl stage
  check $dst+4084,UC_ECX(%esi)
  check $0xe164ec87,UC_EAX(%esi)
  check $0xe164ec87,dst+4092
  check $0x12689fa3,dst+4096
  protect dst+4096,3
  ret
restore:
  mov $RT_SIGRETURN,%eax
  int $0x80
  ud2
fail:
  mov stage,%ebx
  mov $1,%eax
  int $0x80
.data
action: .long handler,SA_SIGINFO_RESTORER,restore,0,0
stage: .long 1
seen: .long 0
message: .ascii "scalar edges ok\n"
message_end:
.bss
.balign 4096
src: .skip 196608
dst: .skip 196608
.section .note.GNU-stack,"",@progbits
