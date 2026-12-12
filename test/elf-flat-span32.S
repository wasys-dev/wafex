# SPDX-License-Identifier: MIT
# cc -m32 -static -nostdlib -Wl,--build-id=none test/elf-flat-span32.S -o flatspan
# Check access ordering, redefined bases and signal restart in a mixed read/write span.
.equ PROTECT, 125
.equ SIGACTION, 174
.equ SIGRETURN, 173
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ UC_EAX, 64
.equ UC_EDX, 56
.equ UC_ECX, 60
.equ UC_EIP, 76
.macro check expected,actual
  cmpl \expected,\actual
  jne fail
.endm
.macro protect page,perm
  mov $PROTECT,%eax
  mov $\page,%ebx
  mov $4096,%ecx
  mov $\perm,%edx
  int $0x80
  check $0,%eax
.endm
.text
.global _start
_start:
  mov $SIGACTION,%eax
  mov $SIGSEGV,%ebx
  mov $action,%ecx
  xor %edx,%edx
  mov $8,%esi
  int $0x80
  check $0,%eax

  movl $10,stage
  movl $0x4321feda,src
  movl $0x01020304,src+4
  movl $0x87654321,src+8
  movl $0x12131415,src+12
  mov $src,%ecx
  mov $dst,%edx
  call scatter
  check $0x4321feda,dst
  check $0x12131415,dst+12
  movl $11,stage
  # Each subsequent load observes the preceding store.
  mov $src,%ecx
  mov $src+4,%edx
  call scatter
  check $0x4321feda,%eax
  check %eax,src+16

  # A nonconstant base change must not reuse the initial translation.
  movl $12,stage
  movl $0x778899aa,src+256
  mov $src,%ecx
  mov $256,%edi
  call changed
  check $0x778899aa,%eax

  # Warm the second output page before taking write permission away.
  movl $20,stage
  movl $0x1357,dst+4096
  movl $0x2468,dst+4100
  protect dst+4096,1
  mov $src,%ecx
  mov $dst+4088,%edx
  call scatter
  check $1,seen
  check $0x4321feda,dst+4096
  check $0x66335522,dst+4100

  movl $30,stage
  movl $11,src+4088
  movl $22,src+4092
  movl $33,src+4096
  movl $44,src+4100
  movl $0x76543210,dst+8
  protect src+4096,0
  mov $src+4088,%ecx
  mov $dst,%edx
  call scatter
  check $2,seen
  check $33,dst+8
  check $44,dst+12
  check $0xabbacafe,dst

  mov $4,%eax
  mov $1,%ebx
  mov $message,%ecx
  mov $message_end-message,%edx
  int $0x80
  mov $1,%eax
  xor %ebx,%ebx
  int $0x80

.p2align 4
scatter:
  mov (%ecx),%eax
  mov %eax,(%edx)
  mov 4(%ecx),%eax
  mov %eax,4(%edx)
third_load:
  mov 8(%ecx),%eax
third_store:
  mov %eax,8(%edx)
  mov 12(%ecx),%eax
  mov %eax,12(%edx)
  ret
.p2align 4
changed:
  mov (%ecx),%eax
  mov 4(%ecx),%eax
  mov 8(%ecx),%eax
  add %edi,%ecx
  mov (%ecx),%eax
  ret
handler:
  mov 8(%esp),%edi
  mov 12(%esp),%esi
  check $SIGSEGV,4(%esp)
  check $2,8(%edi)
  incl seen
  incl stage
  cmpl $1,seen
  jne read_fault
  check $dst+4096,12(%edi)
  check $third_store,UC_EIP(%esi)
  check $0x4321feda,UC_EAX(%esi)
  check $dst+4088,UC_EDX(%esi)
  incl stage
  check $0x4321feda,dst+4088
  check $0x4321feda,dst+4092
  check $0x1357,dst+4096
  check $0x2468,dst+4100
  movl $0x66335522,src+12
  protect dst+4096,3
  ret
read_fault:
  check $2,seen
  check $src+4096,12(%edi)
  check $third_load,UC_EIP(%esi)
  check $22,UC_EAX(%esi)
  check $src+4088,UC_ECX(%esi)
  incl stage
  check $11,dst
  check $22,dst+4
  check $0x76543210,dst+8
  # Resumption must not replay stores that already retired.
  movl $0xabbacafe,dst
  protect src+4096,3
  ret
restore:
  mov $SIGRETURN,%eax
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
message: .ascii "flat span ok\n"
message_end:
.bss
.balign 4096
src: .skip 8192
dst: .skip 8192
.section .note.GNU-stack,"",@progbits
