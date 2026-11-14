/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/keyctl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static const char prime_hex[] =
  "ffffffffffffffffadf85458a2bb4a9aafdc5620273d3cf1d8b9c583ce2d3695"
  "a9e13641146433fbcc939dce249b3ef97d2fe363630c75d8f681b202aec4617"
  "ad3df1ed5d5fd65612433f51f5f066ed0856365553ded1af3b557135e7f57c93"
  "5984f0c70e0e68b77e2a689daf3efe8721df158a136ade73530acca4f483a797"
  "abc0ab182b324fb61d108a94bb2c8e3fbb96adab760d7f4681d4f42a3de394d"
  "f4ae56ede76372bb190b07a7c8ee0a6d709e02fce1cdf7e2ecc03404cd28342"
  "f619172fe9ce98583ff8e4f1232eef28183c3fe3b1b4c6fad733bb5fcbc2ec2"
  "2005c58ef1837d1683b2c6f34a26c1b2effa886b423861285c97ffffffffffffffff";
static const char private_hex[] = "6c805af3e99a43fbb7914fed79d67762dfdc5f7ab5c18807d1ba6be395786eca";
static const char base_hex[] =
  "8d5b4f928ae75f646bf62a600e032a909351fbf82b457c1668469f6912a9e68a"
  "f9157a162baa427f384d95fd2fa12909c9c9d34a249a968ee3fe904d9064df69"
  "1386b70d4c80126b04ade948b237370ba43a406eb2b9029f0b3b3f01ccc571c8"
  "d50ea1e0501ea8d17c43bc5d5004e92ce97aec757cd5dcd7e613b884b28554a1"
  "a43a5c6018a795c21ff8986010bac823bf4d97134635c4aa2dcf39fb7faaea9"
  "3b9dff0ad99b6ce92bc759c5da2946ddd04bd7b17b18e8d8b5ed601004a113bc"
  "72b1706fdeb0acc5c1bc8da88f9571550b9f302260664208bea254b540a5e7ee"
  "7e170dbe06b5dcaf9fad7473bb372ae9d077debf7c56c69c763e55c910b9a4768";
static const char expected_hex[] =
  "9aba79389cc5f04894c0d6c0f46381ccab4a83cc86bde2500617655a65329cd4"
  "26c4200bd8fb0cf40770bcccb50f13930fa59890610c61df482eca6a7a35eea"
  "41aa8ffddc1d6ead8f32f08fecab78e2d31b879a0075e3c39ae8ee11c688958"
  "4f2f59a2f8d06c060d764fd6446cfa22f3eba716f143ff2765582e2847d65922"
  "31949910d6f30b0f4537599969472a5d412c450ef321d94346429de6c3fd0f95"
  "ac1d75002829174292f39ee2d719b698856dbd85221b783849672b681ee708e4"
  "f3bb741af1173e2ab33744386e4bb1aeee1f79ebe9453f1d76b42426dc67ef9f"
  "cfb1f91b2e80e7c7e63bf2e4fb47b1ef59d34eb58c59f235a4278f52e575b5bca2";
static const char expected_kdf_hex[] = "c864cb716e1dc8fcb1a8b7942f22e9e9c4756293e150e697ce90c4a92043f650";

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

static int hex_digit(char value) {
  if (value >= '0' && value <= '9') {
    return value - '0';
  }
  if (value >= 'a' && value <= 'f') {
    return value - 'a' + 10;
  }
  return -1;
}

static size_t decode_hex(const char* input, unsigned char* output, size_t capacity) {
  const size_t length = strlen(input);
  if ((length & 1U) != 0 || length / 2 > capacity) {
    return 0;
  }
  for (size_t index = 0; index < length / 2; ++index) {
    const int high = hex_digit(input[index * 2]);
    const int low = hex_digit(input[index * 2 + 1]);
    if (high < 0 || low < 0) {
      return 0;
    }
    output[index] = (unsigned char)((high << 4) | low);
  }
  return length / 2;
}

static long keyctl(long command, long arg2, long arg3, long arg4, long arg5) {
  return syscall(SYS_keyctl, command, arg2, arg3, arg4, arg5, 0L);
}

static long add_user_key(const char* description, const void* payload, size_t length, long ring) {
  return syscall(SYS_add_key, (long)"user", (long)description, (long)payload, (long)length, ring, 0L);
}

int main(void) {
  unsigned char prime[256];
  unsigned char private_key[32];
  unsigned char base[256];
  unsigned char expected[256];
  unsigned char output[256];
  unsigned char expected_kdf[32];
  unsigned char kdf_output[32];
  unsigned char short_output[255];
  unsigned char oversized_kdf_output[1025];
  unsigned char oversized_otherinfo[65] = {0};
  unsigned char bad_kdf_output[32];
  char unterminated_hash[128];
  static const unsigned char otherinfo[] = {0x4b, 0x44, 0x46, 0x01, 0xa5, 0x00, 0x7e};
  struct keyctl_dh_params params;
  struct keyctl_kdf_params kdf = {0};
  const long ring = keyctl(KEYCTL_JOIN_SESSION_KEYRING, (long)"dh-compute-fixture", 0, 0, 0);
  if (ring < 0) {
    if (errno == EPERM || errno == EACCES || errno == ENOSYS) {
      static const char skipped[] = "KEY_DH_NATIVE_PERMISSION_SKIP\n";
      return write(STDOUT_FILENO, skipped, sizeof(skipped) - 1) == sizeof(skipped) - 1 ? 77 : 78;
    }
    return 10;
  }

  require(decode_hex(prime_hex, prime, sizeof(prime)) == sizeof(prime), 11);
  require(decode_hex(private_hex, private_key, sizeof(private_key)) == sizeof(private_key), 12);
  require(decode_hex(base_hex, base, sizeof(base)) == sizeof(base), 13);
  require(decode_hex(expected_hex, expected, sizeof(expected)) == sizeof(expected), 14);
  require(decode_hex(expected_kdf_hex, expected_kdf, sizeof(expected_kdf)) == sizeof(expected_kdf), 26);

  const long prime_id = add_user_key("dh-vector-prime", prime, sizeof(prime), ring);
  require(prime_id > 0, 15);
  const long private_id = add_user_key("dh-vector-private", private_key, sizeof(private_key), ring);
  require(private_id > 0, 16);
  const long base_id = add_user_key("dh-vector-base", base, sizeof(base), ring);
  require(base_id > 0, 17);

  params.priv = (int32_t)private_id;
  params.prime = (int32_t)prime_id;
  params.base = (int32_t)base_id;

  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, 0, 0, 0) == (long)sizeof(output), 18);
  memset(output, 0, sizeof(output));
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)output, sizeof(output), 0) == (long)sizeof(output), 19);
  require(memcmp(output, expected, sizeof(output)) == 0, 20);

  memset(short_output, 0xa5, sizeof(short_output));
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)short_output, sizeof(short_output), 0) == -1 && errno == EOVERFLOW,
          21);
  require(short_output[0] == 0xa5 && short_output[sizeof(short_output) - 1] == 0xa5, 22);

  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, 0, (long)output, sizeof(output), 0) == -1 && errno == EINVAL, 23);
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, 0, sizeof(output), 0) == -1 && errno == EINVAL, 24);

  kdf.hashname = (char*)"sha256";
  kdf.otherinfo = (char*)otherinfo;
  kdf.otherinfolen = sizeof(otherinfo);
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)kdf_output, sizeof(kdf_output), (long)&kdf) == sizeof(kdf_output), 27);
  require(memcmp(kdf_output, expected_kdf, sizeof(expected_kdf)) == 0, 28);
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, 0, 0, (long)&kdf) == 0, 29);

  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, 0, (long)kdf_output, sizeof(kdf_output), (long)&kdf) == -1 && errno == EINVAL, 30);
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, 0, sizeof(kdf_output), (long)&kdf) == -1 && errno == EINVAL, 31);

  kdf.__spare[0] = 1;
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)kdf_output, sizeof(kdf_output), (long)&kdf) == -1 && errno == EINVAL, 32);
  kdf.__spare[0] = 0;

  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)oversized_kdf_output, sizeof(oversized_kdf_output), (long)&kdf) == -1 &&
            errno == EMSGSIZE,
          33);
  kdf.otherinfo = (char*)oversized_otherinfo;
  kdf.otherinfolen = sizeof(oversized_otherinfo);
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)kdf_output, sizeof(kdf_output), (long)&kdf) == -1 && errno == EMSGSIZE, 34);
  kdf.otherinfo = (char*)otherinfo;
  kdf.otherinfolen = sizeof(otherinfo);

  memset(unterminated_hash, 'x', sizeof(unterminated_hash));
  kdf.hashname = unterminated_hash;
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)kdf_output, sizeof(kdf_output), (long)&kdf) == -1 && errno == EINVAL, 35);
  kdf.hashname = (char*)"sha256";

  memset(bad_kdf_output, 0xa5, sizeof(bad_kdf_output));
  kdf.otherinfo = (char*)UINTPTR_MAX;
  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)bad_kdf_output, sizeof(bad_kdf_output), (long)&kdf) == -1 && errno == EFAULT, 36);
  require(bad_kdf_output[0] == 0xa5 && bad_kdf_output[sizeof(bad_kdf_output) - 1] == 0xa5, 37);
  kdf.otherinfo = (char*)otherinfo;

  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)UINTPTR_MAX, sizeof(kdf_output), (long)&kdf) == -1 && errno == EFAULT, 38);

  errno = 0;
  require(keyctl(KEYCTL_DH_COMPUTE, (long)&params, (long)kdf_output, sizeof(kdf_output), (long)UINTPTR_MAX) == -1 && errno == EFAULT, 39);

  static const char passed[] = "KEY_DH_COMPUTE_OK\n";
  require(write(STDOUT_FILENO, passed, sizeof(passed) - 1) == sizeof(passed) - 1, 25);
  return 7;
}
