// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *   test/fixtures/elf-file-transfer-mapping.c -o /tmp/elf-file-transfer-mapping
 */
// Checks that explicit-offset copy_file_range updates a read-only shared
// mapping of an O_WRONLY destination, including bytes exposed by file growth.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { PAGE_SIZE = 4096, MAP_SIZE = 3 * PAGE_SIZE };

static int fail(const char* stage) {
  fprintf(stderr, "FILE_TRANSFER_MAPPING_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

int main(void) {
  char source_path[] = "/tmp/fex-copy-range-source-XXXXXX";
  char destination_path[] = "/tmp/fex-copy-range-destination-XXXXXX";
  char implicit_destination_path[] = "/tmp/fex-copy-range-implicit-destination-XXXXXX";
  char partial_source_path[] = "/tmp/fex-copy-partial-source-XXXXXX";
  char partial_destination_path[] = "/tmp/fex-copy-partial-destination-XXXXXX";
  const char source_bytes[] = "0123456789abcdef";
  int source_writer = -1;
  int source_shared_fd = -1;
  int source = -1;
  int destination_writer = -1;
  int destination_reader = -1;
  int destination = -1;
  int implicit_destination = -1;
  int partial_source = -1;
  int partial_destination = -1;
  unsigned char* mapping = MAP_FAILED;
  unsigned char* private_mapping = MAP_FAILED;
  unsigned char* source_shared_mapping = MAP_FAILED;
  unsigned char* source_private_mapping = MAP_FAILED;
  unsigned char* partial_source_mapping = MAP_FAILED;
  int status = 1;
  const char* stage = "unknown";

  source_writer = mkstemp(source_path);
  if (source_writer < 0) {
    stage = "create source";
    goto cleanup;
  }
  if (write(source_writer, source_bytes, sizeof(source_bytes) - 1) != (ssize_t)(sizeof(source_bytes) - 1)) {
    stage = "write source";
    goto cleanup;
  }
  if (close(source_writer) != 0) {
    source_writer = -1;
    stage = "close source writer";
    goto cleanup;
  }
  source_writer = -1;
  source_shared_fd = open(source_path, O_RDWR | O_CLOEXEC);
  if (source_shared_fd < 0) {
    stage = "open shared source";
    goto cleanup;
  }
  source = open(source_path, O_RDONLY | O_CLOEXEC);
  if (source < 0) {
    stage = "open source";
    goto cleanup;
  }
  source_shared_mapping = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, source_shared_fd, 0);
  if (source_shared_mapping == MAP_FAILED) {
    stage = "map shared source";
    goto cleanup;
  }
  source_private_mapping = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, source, 0);
  if (source_private_mapping == MAP_FAILED) {
    stage = "map private source";
    goto cleanup;
  }
  if (source_shared_mapping[2] != '2' || source_shared_mapping[3] != '3' || source_private_mapping[2] != '2') {
    stage = "read initial source aliases";
    errno = EIO;
    goto cleanup;
  }
  // A MAP_SHARED store must reach copy_file_range before msync. The private
  // store remains COW and must not be written to the source file.
  source_shared_mapping[2] = 'X';
  source_private_mapping[2] = 'Q';
  if (pwrite(source_shared_fd, "H", 1, 3) != 1) {
    stage = "update clean shared source byte";
    goto cleanup;
  }
  if (source_shared_mapping[2] != 'X' || source_shared_mapping[3] != 'H' || source_private_mapping[2] != 'Q') {
    stage = "preserve dirty shared and private source bytes";
    errno = EIO;
    goto cleanup;
  }

  destination_writer = mkstemp(destination_path);
  if (destination_writer < 0) {
    stage = "create destination";
    goto cleanup;
  }
  if (ftruncate(destination_writer, PAGE_SIZE) != 0) {
    stage = "size destination";
    goto cleanup;
  }
  unsigned char initial[PAGE_SIZE];
  memset(initial, 0x5A, sizeof(initial));
  if (pwrite(destination_writer, initial, sizeof(initial), 0) != (ssize_t)sizeof(initial)) {
    stage = "seed destination";
    goto cleanup;
  }
  if (close(destination_writer) != 0) {
    destination_writer = -1;
    stage = "close destination writer";
    goto cleanup;
  }
  destination_writer = -1;

  // Keep an O_RDONLY file description alive as the mapping's readable owner.
  destination_reader = open(destination_path, O_RDONLY | O_CLOEXEC);
  if (destination_reader < 0) {
    stage = "open mapping owner";
    goto cleanup;
  }
  mapping = mmap(NULL, MAP_SIZE, PROT_READ, MAP_SHARED, destination_reader, 0);
  if (mapping == MAP_FAILED) {
    stage = "map destination read-only";
    goto cleanup;
  }
  private_mapping = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, destination_reader, 0);
  if (private_mapping == MAP_FAILED) {
    stage = "map private destination";
    goto cleanup;
  }
  if (mapping[0] != 0x5A || mapping[PAGE_SIZE - 1] != 0x5A || private_mapping[102] != 0x5A) {
    stage = "read initial mapping";
    errno = EIO;
    goto cleanup;
  }
  private_mapping[102] = 0xE7;

  // The actual transfer descriptor is O_WRONLY. The helper must read back
  // from the mapping's existing readable owner, not from this descriptor.
  destination = open(destination_path, O_WRONLY | O_CLOEXEC);
  if (destination < 0) {
    stage = "open write-only destination";
    goto cleanup;
  }

  off_t input_offset = 2;
  off_t output_offset = 100;
  const ssize_t first = copy_file_range(source, &input_offset, destination, &output_offset, 6, 0);
  if (first != 6 || input_offset != 8 || output_offset != 106) {
    stage = "copy into existing mapped page";
    if (first >= 0) errno = EIO;
    goto cleanup;
  }
  if (memcmp(mapping + 100, "XH4567", 6) != 0 || mapping[99] != 0x5A || mapping[106] != 0x5A) {
    stage = "existing-page mapping bytes";
    errno = EIO;
    goto cleanup;
  }
  if (source_private_mapping[2] != 'Q') {
    stage = "copy does not flush private COW source";
    errno = EIO;
    goto cleanup;
  }
  if (private_mapping[102] != 0xE7 || private_mapping[103] != 0x5A) {
    stage = "preserve private COW page";
    errno = EIO;
    goto cleanup;
  }

  input_offset = 9;
  output_offset = 2 * PAGE_SIZE;
  const ssize_t second = copy_file_range(source, &input_offset, destination, &output_offset, 5, 0);
  if (second != 5 || input_offset != 14 || output_offset != 2 * PAGE_SIZE + 5) {
    stage = "copy extending mapped file";
    if (second >= 0) errno = EIO;
    goto cleanup;
  }
  if (memcmp(mapping + 2 * PAGE_SIZE, "9abcd", 5) != 0) {
    stage = "grown-page mapping bytes";
    errno = EIO;
    goto cleanup;
  }
  for (size_t i = PAGE_SIZE; i < 2 * PAGE_SIZE; ++i) {
    if (mapping[i] != 0) {
      stage = "zero-filled growth hole";
      errno = EIO;
      goto cleanup;
    }
  }

  struct stat file_status;
  if (fstat(destination, &file_status) != 0 || file_status.st_size != 2 * PAGE_SIZE + 5) {
    stage = "grown destination size";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  // The explicit-offset copies above did not move source's OFD position.
  // Dirty a byte beyond the implicit copy length as well: the helper must
  // flush all dirty bytes in the source file but leave the kernel to consume
  // the original NULL-offset f_pos for the actual copy.
  source_shared_mapping[12] = 'Z';
  implicit_destination = mkstemp(implicit_destination_path);
  if (implicit_destination < 0) {
    stage = "create implicit-offset destination";
    goto cleanup;
  }
  off_t implicit_output_offset = 0;
  const ssize_t implicit_copy = copy_file_range(source, NULL, implicit_destination, &implicit_output_offset, 8, 0);
  if (implicit_copy != 8 || implicit_output_offset != 8) {
    stage = "copy with implicit source offset";
    if (implicit_copy >= 0) errno = EIO;
    goto cleanup;
  }
  unsigned char implicit_readback[8];
  if (pread(implicit_destination, implicit_readback, sizeof(implicit_readback), 0) != (ssize_t)sizeof(implicit_readback) ||
      memcmp(implicit_readback, "01XH4567", sizeof(implicit_readback)) != 0) {
    stage = "implicit-offset copy contents";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  unsigned char copied_outside_prefix = 0;
  if (pread(source, &copied_outside_prefix, 1, 12) != 1 || copied_outside_prefix != 'Z') {
    stage = "flush dirty source byte outside copy range";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  // Exercise the partial copyout path: getrandom writes the valid first page
  // of a two-page MAP_SHARED file mapping, then stops at the EOF BusError page.
  // copy_file_range must flush that actual prefix before the host reads it.
  partial_source = mkstemp(partial_source_path);
  if (partial_source < 0) {
    stage = "create partial-copy source";
    goto cleanup;
  }
  if (ftruncate(partial_source, PAGE_SIZE) != 0) {
    stage = "size partial-copy source";
    goto cleanup;
  }
  partial_source_mapping = mmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, partial_source, 0);
  if (partial_source_mapping == MAP_FAILED) {
    stage = "map partial-copy source";
    goto cleanup;
  }
  const ssize_t random_written =
    (ssize_t)syscall(SYS_getrandom, partial_source_mapping, 2 * PAGE_SIZE, 4 /* GRND_INSECURE */);
  if (random_written != PAGE_SIZE) {
    stage = "getrandom partial shared-map prefix";
    if (random_written >= 0) errno = EIO;
    goto cleanup;
  }

  partial_destination = mkstemp(partial_destination_path);
  if (partial_destination < 0) {
    stage = "create partial-copy destination";
    goto cleanup;
  }
  off_t partial_input_offset = 0;
  off_t partial_output_offset = 0;
  const ssize_t partial_copy = copy_file_range(partial_source, &partial_input_offset, partial_destination,
                                                &partial_output_offset, PAGE_SIZE, 0);
  if (partial_copy != PAGE_SIZE || partial_input_offset != PAGE_SIZE || partial_output_offset != PAGE_SIZE) {
    stage = "copy partial usercopy prefix";
    if (partial_copy >= 0) errno = EIO;
    goto cleanup;
  }
  unsigned char partial_readback[PAGE_SIZE];
  if (pread(partial_destination, partial_readback, sizeof(partial_readback), 0) != (ssize_t)sizeof(partial_readback) ||
      memcmp(partial_readback, partial_source_mapping, sizeof(partial_readback)) != 0) {
    stage = "partial usercopy prefix reached source file";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  status = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (private_mapping != MAP_FAILED) (void)munmap(private_mapping, MAP_SIZE);
    if (mapping != MAP_FAILED) (void)munmap(mapping, MAP_SIZE);
    if (source_private_mapping != MAP_FAILED) (void)munmap(source_private_mapping, PAGE_SIZE);
    if (source_shared_mapping != MAP_FAILED) (void)munmap(source_shared_mapping, PAGE_SIZE);
    if (partial_source_mapping != MAP_FAILED) (void)munmap(partial_source_mapping, 2 * PAGE_SIZE);
    if (destination >= 0) (void)close(destination);
    if (implicit_destination >= 0) (void)close(implicit_destination);
    if (destination_reader >= 0) (void)close(destination_reader);
    if (destination_writer >= 0) (void)close(destination_writer);
    if (partial_destination >= 0) (void)close(partial_destination);
    if (partial_source >= 0) (void)close(partial_source);
    if (source >= 0) (void)close(source);
    if (source_shared_fd >= 0) (void)close(source_shared_fd);
    if (source_writer >= 0) (void)close(source_writer);
    (void)unlink(source_path);
    (void)unlink(destination_path);
    (void)unlink(implicit_destination_path);
    (void)unlink(partial_source_path);
    (void)unlink(partial_destination_path);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("FILE_TRANSFER_MAPPING_OK");
#else
  puts("NATIVE_FILE_TRANSFER_MAPPING_OK");
#endif
  return 7;
}
