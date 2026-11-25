// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *   test/fixtures/elf-copy-file-range-implicit-output-source.c -o /tmp/elf-copy-file-range-implicit-output-source
 */
// Exercise copy_file_range mapping coherence with an implicit output offset.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PageSize = 4096 };

static int fail(const char* stage) {
  fprintf(stderr, "COPY_RANGE_NULL_OUTPUT_SOURCE_SYNC_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

static int read_equals(int fd, const char* expected, size_t length) {
  char bytes[64];
  if (length > sizeof(bytes) || pread(fd, bytes, length, 0) != (ssize_t)length) {
    return 0;
  }
  return memcmp(bytes, expected, length) == 0;
}

static const char* check_mapped_destination(int source, char* source_mapping, int destination, const char* destination_path) {
  enum { SourceOffset = 24, DestinationOffset = 16, DirtyOffset = 32 };
  // x86 mov eax, imm32; ret
  static const unsigned char OldCode[] = {0xb8, 17, 0, 0, 0, 0xc3};
  static const unsigned char NewCode[] = {0xb8, 41, 0, 0, 0, 0xc3};
  unsigned char* shared = MAP_FAILED;
  unsigned char* executable = MAP_FAILED;
  unsigned char* clean_private = MAP_FAILED;
  unsigned char* cow_private = MAP_FAILED;
  int write_only = -1;
  int position_alias = -1;
  const char* stage = "seed mapped destination";

  if (ftruncate(destination, PageSize) != 0 || pwrite(destination, OldCode, sizeof(OldCode), DestinationOffset) != sizeof(OldCode)) {
    goto cleanup;
  }
  stage = "populate destination aliases";
  shared = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_SHARED, destination, 0);
  executable = mmap(NULL, PageSize, PROT_READ | PROT_EXEC, MAP_SHARED, destination, 0);
  clean_private = mmap(NULL, PageSize, PROT_READ, MAP_PRIVATE, destination, 0);
  cow_private = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, destination, 0);
  if (shared == MAP_FAILED || executable == MAP_FAILED || clean_private == MAP_FAILED || cow_private == MAP_FAILED) {
    goto cleanup;
  }
  int (*execute)(void) = (int (*)(void))(executable + DestinationOffset);
  if (execute() != 17 || memcmp(clean_private + DestinationOffset, OldCode, sizeof(OldCode)) != 0) {
    errno = EIO;
    goto cleanup;
  }
  cow_private[DirtyOffset] = 'P';
  shared[DirtyOffset] = 'S';
  memcpy(source_mapping + SourceOffset, NewCode, sizeof(NewCode));

  stage = "create writable OFD and descriptor alias";
  write_only = open(destination_path, O_WRONLY);
  if (write_only < 0 || (position_alias = dup(write_only)) < 0 || lseek(position_alias, DestinationOffset, SEEK_SET) != DestinationOffset) {
    goto cleanup;
  }
  stage = "kernel consumes output OFD exactly once";
  off_t input_offset = SourceOffset;
  const ssize_t copied = copy_file_range(source, &input_offset, write_only, NULL, sizeof(NewCode), 0);
  if (copied < 0) goto cleanup;
  if (copied != sizeof(NewCode) || input_offset != SourceOffset + sizeof(NewCode) ||
      lseek(position_alias, 0, SEEK_CUR) != DestinationOffset + sizeof(NewCode) || lseek(source, 0, SEEK_CUR) != 8) {
    errno = EIO;
    goto cleanup;
  }
  stage = "refresh shared and clean private aliases while preserving COW";
  if (memcmp(shared + DestinationOffset, NewCode, sizeof(NewCode)) != 0 || shared[DirtyOffset] != 'S' ||
      memcmp(clean_private + DestinationOffset, NewCode, sizeof(NewCode)) != 0 ||
      memcmp(cow_private + DestinationOffset, OldCode, sizeof(OldCode)) != 0 || cow_private[DirtyOffset] != 'P') {
    errno = EIO;
    goto cleanup;
  }
  stage = "replace cached executable code";
  if (execute() != 41) {
    errno = EIO;
    goto cleanup;
  }
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (position_alias >= 0) (void)close(position_alias);
    if (write_only >= 0) (void)close(write_only);
    if (cow_private != MAP_FAILED) (void)munmap(cow_private, PageSize);
    if (clean_private != MAP_FAILED) (void)munmap(clean_private, PageSize);
    if (executable != MAP_FAILED) (void)munmap(executable, PageSize);
    if (shared != MAP_FAILED) (void)munmap(shared, PageSize);
    errno = saved_errno;
  }
  return stage;
}

int main(void) {
  char source_path[] = "/tmp/fex-copy-null-source-XXXXXX";
  char destination_path[] = "/tmp/fex-copy-null-destination-XXXXXX";
  static const char Initial[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  int source = -1;
  int destination = -1;
  char* mapping = MAP_FAILED;
  const char* stage = "create source";
  int result = 1;

  source = mkstemp(source_path);
  if (source < 0) goto cleanup;
  if (write(source, Initial, sizeof(Initial) - 1) != (ssize_t)(sizeof(Initial) - 1)) {
    stage = "seed source";
    goto cleanup;
  }
  mapping = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_SHARED, source, 0);
  if (mapping == MAP_FAILED) {
    stage = "map source shared";
    goto cleanup;
  }
  destination = mkstemp(destination_path);
  if (destination < 0) {
    stage = "create unmapped destination";
    goto cleanup;
  }

  // The implicit-input transfer consumes the source OFD position. A dirty
  // byte outside the copied prefix checks that the source sync covers the
  // valid file, rather than just the requested copy length.
  mapping[5] = 'A';
  mapping[20] = 'Z';
  if (lseek(source, 0, SEEK_SET) != 0 || lseek(destination, 0, SEEK_SET) != 0) {
    stage = "seek before implicit-input copy";
    goto cleanup;
  }
  const ssize_t ImplicitCopy = copy_file_range(source, NULL, destination, NULL, 8, 0);
  if (ImplicitCopy != 8) {
    stage = "implicit-input implicit-output copy";
    if (ImplicitCopy >= 0) errno = EIO;
    goto cleanup;
  }
  if (lseek(source, 0, SEEK_CUR) != 8 || lseek(destination, 0, SEEK_CUR) != 8) {
    stage = "implicit offsets consumed once";
    errno = EIO;
    goto cleanup;
  }
  if (!read_equals(destination, "01234A67", 8)) {
    stage = "dirty implicit-input prefix copied";
    errno = EIO;
    goto cleanup;
  }
  char outside_prefix = 0;
  if (pread(source, &outside_prefix, 1, 20) != 1 || outside_prefix != 'Z') {
    stage = "whole-file dirty source writeback";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  // With an explicit source offset and implicit output offset, the source OFD
  // position stays unchanged while another dirty source byte is copied.
  mapping[13] = 'D';
  off_t input_offset = 12;
  if (lseek(destination, 0, SEEK_SET) != 0) {
    stage = "seek before explicit-input copy";
    goto cleanup;
  }
  const ssize_t ExplicitCopy = copy_file_range(source, &input_offset, destination, NULL, 5, 0);
  if (ExplicitCopy != 5 || input_offset != 17 || lseek(source, 0, SEEK_CUR) != 8 ||
      lseek(destination, 0, SEEK_CUR) != 5) {
    stage = "explicit-input implicit-output copy";
    if (ExplicitCopy >= 0) errno = EIO;
    goto cleanup;
  }
  if (!read_equals(destination, "cDefg", 5)) {
    stage = "dirty explicit-input prefix copied";
    errno = EIO;
    goto cleanup;
  }

  stage = check_mapped_destination(source, mapping, destination, destination_path);
  if (stage != NULL) goto cleanup;

  result = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (mapping != MAP_FAILED) (void)munmap(mapping, PageSize);
    if (destination >= 0) (void)close(destination);
    if (source >= 0) (void)close(source);
    (void)unlink(source_path);
    (void)unlink(destination_path);
    errno = saved_errno;
  }
  if (result != 0) return fail(stage != NULL ? stage : "unknown");
  puts("COPY_RANGE_NULL_OUTPUT_SOURCE_SYNC_OK");
  puts("COPY_RANGE_NULL_OUTPUT_ALIAS_SYNC_OK");
  return 0;
}
