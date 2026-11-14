# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-file-handle.S -o /tmp/elf-i386-file-handle.o
#             ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-i386-file-handle /tmp/elf-i386-file-handle.o
# Creates a private test file, checks 32-bit pointer and short-handle behavior,
# obtains both 32-bit and unique 64-bit mount IDs,
# opens the returned handle, and verifies the reopened file contents. A
# filesystem or credential environment without handle support reports the
# explicit unavailable status and exit 77.

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_unlink, 10
.equ SYS_munmap, 91
.equ SYS_getpid, 20
.equ SYS_mmap2, 192
.equ SYS_name_to_handle_at, 341
.equ SYS_open_by_handle_at, 342
.equ AT_FDCWD, -100
.equ AT_HANDLE_MNT_ID_UNIQUE, 1

.section .text
.globl _start
.type _start,@function
_start:
  cld

  # Build a process-unique path suffix without depending on libc.
  movl $SYS_getpid, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail_pid
  movl %eax, %ebx
  movl $.Lfile_path+33, %edi
  movl $10, %ecx
.Lwrite_pid_digits:
  movl %ebx, %eax
  xorl %edx, %edx
  movl $10, %esi
  divl %esi
  addb $'0', %dl
  movb %dl, (%edi)
  movl %eax, %ebx
  decl %edi
  decl %ecx
  jnz .Lwrite_pid_digits

  movl $SYS_open, %eax
  movl $.Lfile_path, %ebx
  movl $0xc2, %ecx                 # O_CREAT | O_EXCL | O_RDWR
  movl $0600, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_create
  movl %eax, .Lsource_fd

  movl $SYS_write, %eax
  movl .Lsource_fd, %ebx
  movl $.Lpayload, %ecx
  movl $(.Lpayload_end-.Lpayload), %edx
  int $0x80
  cmpl $(.Lpayload_end-.Lpayload), %eax
  jne .Lfail_write

  # Create and unmap a fresh guest page. A fixed address near UINT32_MAX may
  # already be a valid guest mapping, so it is not a reliable EFAULT probe.
  movl $SYS_mmap2, %eax
  xorl %ebx, %ebx                # addr = NULL
  movl $4096, %ecx
  movl $3, %edx                  # PROT_READ | PROT_WRITE
  movl $0x22, %esi               # MAP_PRIVATE | MAP_ANONYMOUS
  movl $-1, %edi
  xorl %ebp, %ebp                 # page offset
  int $0x80
  # A valid 32-bit mapping may have its sign bit set. Only Linux's reserved
  # negative errno range denotes failure.
  cmpl $-4095, %eax
  jae .Lfail_path_mmap
  movl %eax, .Lunmapped_path

  movl $SYS_munmap, %eax
  movl .Lunmapped_path, %ebx
  movl $4096, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_path_munmap

  # A genuinely unmapped x32 pathname must be reported as EFAULT.
  movl $128, .Lfile_handle
  movl $0, .Lfile_handle+4
  movl $SYS_name_to_handle_at, %eax
  movl $AT_FDCWD, %ebx
  movl .Lunmapped_path, %ecx
  movl $.Lfile_handle, %edx
  movl $.Lmount_id32, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $-14, %eax                    # EFAULT
  jne .Lfail_guest_path_guard

  # A PATH_MAX-byte pathname without NUL must remain ENAMETOOLONG after the
  # bounded compat copy; successful byte copies alone do not terminate it.
  movl $128, .Lfile_handle
  movl $0, .Lfile_handle+4
  movl $SYS_name_to_handle_at, %eax
  movl $AT_FDCWD, %ebx
  movl $.Lnonterminated_path, %ecx
  movl $.Lfile_handle, %edx
  movl $.Lmount_id32, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $-36, %eax                    # ENAMETOOLONG
  jne .Lfail_long_path

  # An empty handle buffer must report EOVERFLOW and copy back the required
  # handle size/type before the full-capacity retry.
  movl $0, .Lfile_handle
  movl $0, .Lfile_handle+4
  movl $SYS_name_to_handle_at, %eax
  movl $AT_FDCWD, %ebx
  movl $.Lfile_path, %ecx
  movl $.Lfile_handle, %edx
  movl $.Lmount_id32, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $-75, %eax                    # EOVERFLOW
  je .Lshort_handle_updated
  cmpl $-1, %eax                     # EPERM
  je .Lunsupported
  cmpl $-13, %eax                    # EACCES
  je .Lunsupported
  cmpl $-38, %eax                    # ENOSYS
  je .Lunsupported
  cmpl $-95, %eax                    # EOPNOTSUPP
  je .Lunsupported
  jmp .Lfail_short_handle
.Lshort_handle_updated:
  cmpl $0, .Lfile_handle
  jle .Lfail_short_handle_header
  cmpl $128, .Lfile_handle
  ja .Lfail_short_handle_header
  cmpl $0, .Lfile_handle+4
  je .Lfail_short_handle_header

  # name_to_handle_at returns the legacy 4-byte mount ID when flags are zero.
  movl $128, .Lfile_handle
  movl $0, .Lfile_handle+4
  movl $SYS_name_to_handle_at, %eax
  movl $AT_FDCWD, %ebx
  movl $.Lfile_path, %ecx
  movl $.Lfile_handle, %edx
  movl $.Lmount_id32, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  js .Lname_handle_error
  cmpl $0, .Lmount_id32
  jle .Lfail_mount_id32
  call .Lcheck_handle_size

  # The pinned syscall writes an 8-byte unique mount ID for this flag.
  movl $128, .Lfile_handle
  movl $0, .Lfile_handle+4
  movl $SYS_name_to_handle_at, %eax
  movl $AT_FDCWD, %ebx
  movl $.Lfile_path, %ecx
  movl $.Lfile_handle, %edx
  movl $.Lmount_id64, %esi
  movl $AT_HANDLE_MNT_ID_UNIQUE, %edi
  int $0x80
  testl %eax, %eax
  js .Lname_handle_error
  movl .Lmount_id64, %eax
  orl .Lmount_id64+4, %eax
  jz .Lfail_mount_id64
  call .Lcheck_handle_size

  # Use the original file descriptor as a mount anchor, then reopen the
  # encoded object by its kernel file_handle.
  movl $SYS_open_by_handle_at, %eax
  movl .Lsource_fd, %ebx
  movl $.Lfile_handle, %ecx
  movl $0x80000, %edx              # O_CLOEXEC
  int $0x80
  testl %eax, %eax
  js .Lopen_handle_error
  movl %eax, .Lhandle_fd

  movl $SYS_read, %eax
  movl .Lhandle_fd, %ebx
  movl $.Lreadback, %ecx
  movl $(.Lpayload_end-.Lpayload), %edx
  int $0x80
  cmpl $(.Lpayload_end-.Lpayload), %eax
  jne .Lfail_read
  movl $.Lpayload, %esi
  movl $.Lreadback, %edi
  movl $(.Lpayload_end-.Lpayload), %ecx
  repe cmpsb
  jne .Lfail_contents

  movl $SYS_close, %eax
  movl .Lhandle_fd, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_close_handle
  jmp .Lcleanup_success

.Lcheck_handle_size:
  movl .Lfile_handle, %eax
  testl %eax, %eax
  jz .Lfail_handle_size
  cmpl $128, %eax
  ja .Lfail_handle_size
  ret

.Lname_handle_error:
  cmpl $-1, %eax                       # EPERM
  je .Lunsupported
  cmpl $-13, %eax                      # EACCES
  je .Lunsupported
  cmpl $-38, %eax                      # ENOSYS
  je .Lunsupported
  cmpl $-75, %eax                      # EOVERFLOW
  je .Lunsupported
  cmpl $-95, %eax                      # EOPNOTSUPP
  je .Lunsupported
  jmp .Lfail_name_handle

.Lopen_handle_error:
  cmpl $-1, %eax                       # EPERM
  je .Lunsupported
  cmpl $-13, %eax                      # EACCES
  je .Lunsupported
  cmpl $-38, %eax                      # ENOSYS
  je .Lunsupported
  cmpl $-95, %eax                      # EOPNOTSUPP
  je .Lunsupported
  cmpl $-116, %eax                     # ESTALE
  je .Lunsupported
  jmp .Lfail_open_handle

.Lunsupported:
  call .Lclose_source
  call .Lunlink_path
  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lunavailable, %ecx
  movl $(.Lunavailable_end-.Lunavailable), %edx
  int $0x80
  movl $SYS_exit, %eax
  movl $77, %ebx
  int $0x80

.Lcleanup_success:
  call .Lclose_source
  testl %eax, %eax
  js .Lfail_close_source
  call .Lunlink_path
  testl %eax, %eax
  js .Lfail_unlink
  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $(.Lsuccess_end-.Lsuccess), %edx
  int $0x80
  cmpl $(.Lsuccess_end-.Lsuccess), %eax
  jne .Lfail_token
  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80

.Lclose_source:
  movl $SYS_close, %eax
  movl .Lsource_fd, %ebx
  int $0x80
  ret
.Lunlink_path:
  movl $SYS_unlink, %eax
  movl $.Lfile_path, %ebx
  int $0x80
  ret

.Lfail_create:       movl $31, %ebx; jmp .Lexit_fail
.Lfail_pid:          movl $32, %ebx; jmp .Lexit_fail
.Lfail_write:        movl $33, %ebx; jmp .Lexit_fail
.Lfail_guest_path_guard: movl $45, %ebx; jmp .Lexit_fail
.Lfail_short_handle: movl $46, %ebx; jmp .Lexit_fail
.Lfail_short_handle_header: movl $47, %ebx; jmp .Lexit_fail
.Lfail_path_mmap:    movl $48, %ebx; jmp .Lexit_fail
.Lfail_path_munmap:  movl $49, %ebx; jmp .Lexit_fail
.Lfail_long_path:    movl $50, %ebx; jmp .Lexit_fail
.Lfail_mount_id32:   movl $34, %ebx; jmp .Lexit_fail
.Lfail_mount_id64:   movl $35, %ebx; jmp .Lexit_fail
.Lfail_handle_size:  movl $36, %ebx; jmp .Lexit_fail
.Lfail_name_handle:  movl $37, %ebx; jmp .Lexit_fail
.Lfail_open_handle:  movl $38, %ebx; jmp .Lexit_fail
.Lfail_read:         movl $39, %ebx; jmp .Lexit_fail
.Lfail_contents:     movl $40, %ebx; jmp .Lexit_fail
.Lfail_close_handle: movl $41, %ebx; jmp .Lexit_fail
.Lfail_close_source: movl $42, %ebx; jmp .Lexit_fail
.Lfail_unlink:       movl $43, %ebx; jmp .Lexit_fail
.Lfail_token:        movl $44, %ebx
.Lexit_fail:
  movl $SYS_exit, %eax
  int $0x80

.section .data
.Lfile_path:
  .asciz "/mnt/data/fex-handle-32-0000000000"
.Lfile_handle:
  .long 128
  .long 0
  .skip 128
.Lmount_id32:
  .long 0
.align 8
.Lmount_id64:
  .quad 0
.Lsource_fd:
  .long -1
.Lhandle_fd:
  .long -1
.Lunmapped_path:
  .long 0
.Lnonterminated_path:
  .fill 4096, 1, 0x78

.section .rodata
.Lpayload:
  .ascii "filehandle-data"
.Lpayload_end:
.Lsuccess:
  .ascii "I386_FILE_HANDLE_OK\n"
.Lsuccess_end:
.Lunavailable:
  .ascii "I386_FILE_HANDLE_UNAVAILABLE\n"
.Lunavailable_end:

.section .bss
.align 4
.Lreadback:
  .skip 15
