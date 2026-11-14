// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-landlock-isolation.S \
//     -o /tmp/elf-i386-landlock-isolation
// Verify i386 Landlock records are copied from guest memory and enforced.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getpid, 20
.equ SYS_prctl, 172
.equ SYS_openat, 295
.equ SYS_mkdirat, 296
.equ SYS_unlinkat, 301
.equ SYS_landlock_create_ruleset, 444
.equ SYS_landlock_add_rule, 445
.equ SYS_landlock_restrict_self, 446

.equ AT_FDCWD, -100
.equ AT_REMOVEDIR, 0x200
.equ O_RDONLY, 0
.equ O_WRONLY, 1
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ O_DIRECTORY, 0x10000
.equ O_PATH, 0x200000
.equ PR_SET_NO_NEW_PRIVS, 38
.equ LANDLOCK_CREATE_RULESET_VERSION, 1
.equ LANDLOCK_RULE_PATH_BENEATH, 1
.equ LANDLOCK_ACCESS_FS_READ_FILE, (1 << 2)
.equ LANDLOCK_ACCESS_FS_REMOVE_DIR, (1 << 4)
.equ LANDLOCK_ACCESS_FS_REMOVE_FILE, (1 << 5)
.equ HANDLED_FS, (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE)
.equ REMOVE_FS, (LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE)
.equ ROOT_PREFIX_LEN, 23
.equ ALLOW_SUFFIX_LEN, 6
.equ ALLOWED_FILE_SUFFIX_LEN, 9
.equ DENIED_FILE_SUFFIX_LEN, 7
.equ SUCCESS_LEN, 17

.section .text
.global _start
.type _start,@function
_start:
  cld

  // Require ABI v1 or newer; this test does not treat unsupported Landlock as
  // a successful skip.
  mov eax, SYS_landlock_create_ruleset
  xor ebx, ebx
  xor ecx, ecx
  mov edx, LANDLOCK_CREATE_RULESET_VERSION
  int 0x80
  test eax, eax
  js .Lfail_version
  test eax, eax
  jz .Lfail_version

  // Generate unique names under /tmp using this process ID.
  mov eax, SYS_getpid
  int 0x80
  test eax, eax
  js .Lfail_pid
  lea edi, pid_digits_end-1
  mov BYTE PTR [edi], 0
  mov ecx, 10
.Lpid_to_ascii:
  dec edi
  xor edx, edx
  div ecx
  add dl, '0'
  mov BYTE PTR [edi], dl
  test eax, eax
  jnz .Lpid_to_ascii
  mov DWORD PTR [pid_start], edi
  mov eax, OFFSET pid_digits_end-1
  sub eax, edi
  mov DWORD PTR [pid_length], eax

  lea esi, root_prefix
  lea edi, root_path
  mov ecx, ROOT_PREFIX_LEN
  rep movsb
  mov esi, DWORD PTR [pid_start]
  mov ecx, DWORD PTR [pid_length]
  rep movsb
  mov BYTE PTR [edi], 0
  mov eax, ROOT_PREFIX_LEN
  add eax, DWORD PTR [pid_length]
  mov DWORD PTR [root_path_length], eax

  lea esi, root_path
  lea edi, allowed_dir
  mov ecx, DWORD PTR [root_path_length]
  rep movsb
  lea esi, allow_suffix
  mov ecx, ALLOW_SUFFIX_LEN
  rep movsb
  mov eax, DWORD PTR [root_path_length]
  add eax, ALLOW_SUFFIX_LEN
  mov DWORD PTR [allowed_dir_length], eax

  lea esi, allowed_dir
  lea edi, allowed_file
  mov ecx, DWORD PTR [allowed_dir_length]
  rep movsb
  lea esi, allowed_file_suffix
  mov ecx, ALLOWED_FILE_SUFFIX_LEN
  rep movsb

  lea esi, root_path
  lea edi, denied_file
  mov ecx, DWORD PTR [root_path_length]
  rep movsb
  lea esi, denied_file_suffix
  mov ecx, DENIED_FILE_SUFFIX_LEN
  rep movsb

  // Create one allowed directory/file and a sibling file outside its rule.
  mov eax, SYS_mkdirat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET root_path
  mov edx, 0700
  int 0x80
  test eax, eax
  jne .Lfail_mkdir_root

  mov eax, SYS_mkdirat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET allowed_dir
  mov edx, 0700
  int 0x80
  test eax, eax
  jne .Lfail_mkdir_allowed

  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET allowed_file
  mov edx, (O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC)
  mov esi, 0600
  int 0x80
  test eax, eax
  js .Lfail_create_allowed
  mov ebx, eax
  mov eax, SYS_write
  mov ecx, OFFSET allowed_payload
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne .Lfail_write_allowed
  mov eax, SYS_close
  int 0x80

  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET denied_file
  mov edx, (O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC)
  mov esi, 0600
  int 0x80
  test eax, eax
  js .Lfail_create_denied
  mov ebx, eax
  mov eax, SYS_write
  mov ecx, OFFSET denied_payload
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne .Lfail_write_denied
  mov eax, SYS_close
  int 0x80

  // Open O_PATH descriptors for /tmp and the allowed directory.
  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET tmp_path
  mov edx, (O_PATH | O_DIRECTORY | O_CLOEXEC)
  xor esi, esi
  int 0x80
  test eax, eax
  js .Lfail_open_tmp
  mov DWORD PTR [tmp_fd], eax

  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET allowed_dir
  mov edx, (O_PATH | O_DIRECTORY | O_CLOEXEC)
  xor esi, esi
  int 0x80
  test eax, eax
  js .Lfail_open_allowed
  mov DWORD PTR [allowed_fd], eax

  // Ruleset attribute's first u64 and PATH_BENEATH's packed 12-byte record
  // have the same offsets in the i386 and x86-64 Linux UAPI.
  mov DWORD PTR [ruleset_attr], HANDLED_FS
  mov DWORD PTR [ruleset_attr+4], 0
  mov eax, SYS_landlock_create_ruleset
  mov ebx, OFFSET ruleset_attr
  mov ecx, 8
  xor edx, edx
  int 0x80
  test eax, eax
  js .Lfail_ruleset
  mov DWORD PTR [ruleset_fd], eax

  // The /tmp rule permits cleanup only. READ_FILE is granted solely below the
  // dedicated allowed directory, so the sibling file remains inaccessible.
  mov DWORD PTR [path_rule], REMOVE_FS
  mov DWORD PTR [path_rule+4], 0
  mov eax, DWORD PTR [tmp_fd]
  mov DWORD PTR [path_rule+8], eax
  mov eax, SYS_landlock_add_rule
  mov ebx, DWORD PTR [ruleset_fd]
  mov ecx, LANDLOCK_RULE_PATH_BENEATH
  mov edx, OFFSET path_rule
  xor esi, esi
  int 0x80
  test eax, eax
  jne .Lfail_rule_tmp

  mov DWORD PTR [path_rule], HANDLED_FS
  mov DWORD PTR [path_rule+4], 0
  mov eax, DWORD PTR [allowed_fd]
  mov DWORD PTR [path_rule+8], eax
  mov eax, SYS_landlock_add_rule
  mov ebx, DWORD PTR [ruleset_fd]
  mov ecx, LANDLOCK_RULE_PATH_BENEATH
  mov edx, OFFSET path_rule
  xor esi, esi
  int 0x80
  test eax, eax
  jne .Lfail_rule_allowed

  mov eax, SYS_close
  mov ebx, DWORD PTR [tmp_fd]
  int 0x80
  mov DWORD PTR [tmp_fd], -1
  mov eax, SYS_close
  mov ebx, DWORD PTR [allowed_fd]
  int 0x80
  mov DWORD PTR [allowed_fd], -1

  mov eax, SYS_prctl
  mov ebx, PR_SET_NO_NEW_PRIVS
  mov ecx, 1
  xor edx, edx
  xor esi, esi
  xor edi, edi
  int 0x80
  test eax, eax
  jne .Lfail_no_new_privs

  mov eax, SYS_landlock_restrict_self
  mov ebx, DWORD PTR [ruleset_fd]
  xor ecx, ecx
  int 0x80
  test eax, eax
  jne .Lfail_restrict
  mov eax, SYS_close
  mov ebx, DWORD PTR [ruleset_fd]
  int 0x80
  mov DWORD PTR [ruleset_fd], -1

  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET allowed_file
  mov edx, (O_RDONLY | O_CLOEXEC)
  xor esi, esi
  int 0x80
  test eax, eax
  js .Lfail_allowed_open
  mov ebx, eax
  mov eax, SYS_read
  mov ecx, OFFSET readback
  mov edx, 1
  int 0x80
  cmp eax, 1
  jne .Lfail_allowed_read
  mov al, BYTE PTR [readback]
  cmp al, BYTE PTR [allowed_payload]
  jne .Lfail_allowed_read
  mov eax, SYS_close
  int 0x80

  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET denied_file
  mov edx, (O_RDONLY | O_CLOEXEC)
  xor esi, esi
  int 0x80
  cmp eax, -13
  jne .Lfail_denied_open

  // Remove only the files and directories created above, then close resources.
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET allowed_file
  xor edx, edx
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET denied_file
  xor edx, edx
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET allowed_dir
  mov edx, AT_REMOVEDIR
  int 0x80
  test eax, eax
  jne .Lfail_cleanup
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  mov ecx, OFFSET root_path
  mov edx, AT_REMOVEDIR
  int 0x80
  test eax, eax
  jne .Lfail_cleanup

  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Lfail_write_success
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_version:            mov ebx, 1; jmp .Lexit
.Lfail_pid:                mov ebx, 2; jmp .Lexit
.Lfail_mkdir_root:         mov ebx, 3; jmp .Lexit
.Lfail_mkdir_allowed:      mov ebx, 4; jmp .Lexit
.Lfail_create_allowed:     mov ebx, 5; jmp .Lexit
.Lfail_write_allowed:      mov ebx, 6; jmp .Lexit
.Lfail_create_denied:      mov ebx, 7; jmp .Lexit
.Lfail_write_denied:       mov ebx, 8; jmp .Lexit
.Lfail_open_tmp:           mov ebx, 9; jmp .Lexit
.Lfail_open_allowed:       mov ebx, 10; jmp .Lexit
.Lfail_ruleset:            mov ebx, 11; jmp .Lexit
.Lfail_rule_tmp:           mov ebx, 12; jmp .Lexit
.Lfail_rule_allowed:       mov ebx, 13; jmp .Lexit
.Lfail_no_new_privs:       mov ebx, 14; jmp .Lexit
.Lfail_restrict:           mov ebx, 15; jmp .Lexit
.Lfail_allowed_open:       mov ebx, 16; jmp .Lexit
.Lfail_allowed_read:       mov ebx, 17; jmp .Lexit
.Lfail_denied_open:        mov ebx, 18; jmp .Lexit
.Lfail_cleanup:            mov ebx, 19; jmp .Lexit
.Lfail_write_success:      mov ebx, 20
.Lexit:
  mov eax, SYS_exit
  int 0x80
.size _start, .-_start

.section .rodata
root_prefix:
  .ascii "/tmp/fex-i386-landlock-"
allow_suffix:
  .ascii "/allow"
allow_suffix_end:
  .byte 0
allowed_file_suffix:
  .ascii "/readable"
allowed_file_suffix_end:
  .byte 0
denied_file_suffix:
  .ascii "/denied"
denied_file_suffix_end:
  .byte 0
tmp_path:
  .asciz "/tmp"
allowed_payload:
  .ascii "A"
denied_payload:
  .ascii "D"
success:
  .ascii "LANDLOCK_I386_OK\n"

.section .data
.balign 8
pid_start:
  .long 0
pid_length:
  .long 0
root_path_length:
  .long 0
allowed_dir_length:
  .long 0
tmp_fd:
  .long -1
allowed_fd:
  .long -1
ruleset_fd:
  .long -1
ruleset_attr:
  .quad 0
path_rule:
  .quad 0
  .long -1
.balign 4
root_path:
  .zero 64
allowed_dir:
  .zero 64
allowed_file:
  .zero 64
denied_file:
  .zero 64
pid_digits:
  .zero 16
pid_digits_end:
  .byte 0

.section .bss
readback:
  .zero 1

.section .note.GNU-stack,"",@progbits
