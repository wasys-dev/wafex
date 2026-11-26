// SPDX-License-Identifier: MIT
#include <fenv.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum {
  CONTROL_ALL_MASKED = 0x037f,
  OVERFLOW = 0x0008,
  CONTROL_OVERFLOW_UNMASKED = CONTROL_ALL_MASKED & ~OVERFLOW,
  PENDING_OVERFLOW = 0x8080 | OVERFLOW,
};

static uint16_t control(void) {
  uint16_t result;
  __asm__ volatile("fnstcw %0" : "=m"(result));
  return result;
}

static uint16_t status(void) {
  uint16_t result;
  __asm__ volatile("fnstsw %0" : "=a"(result));
  return result;
}

static int check_environment(void) {
  const uint16_t unmasked = CONTROL_OVERFLOW_UNMASKED;
  fenv_t state, saved;
  __asm__ volatile("fninit; fnstenv %0" : "=m"(state));
  state.__control_word = unmasked;
  state.__status_word = OVERFLOW;
  __asm__ volatile("fldenv %0" : : "m"(state));
  const uint16_t loaded = status();
  __asm__ volatile("fnstenv %0" : "=m"(saved));
  const uint16_t masked = status();
  const uint16_t masked_control = control();
  __asm__ volatile("fldcw %0" : : "m"(unmasked));
  const uint16_t unmasked_again = status();
  __asm__ volatile("fnclex");
  state.__control_word = CONTROL_ALL_MASKED;
  state.__status_word = PENDING_OVERFLOW;
  __asm__ volatile("fldenv %0" : : "m"(state));
  const uint16_t loaded_masked = status();
  __asm__ volatile("fninit");
  return loaded == PENDING_OVERFLOW && saved.__status_word == PENDING_OVERFLOW &&
         saved.__control_word == unmasked && masked == OVERFLOW &&
         masked_control == CONTROL_ALL_MASKED && unmasked_again == PENDING_OVERFLOW &&
         loaded_masked == OVERFLOW;
}

static void set_words(void* target, size_t status_offset, uint16_t cw, uint16_t sw) {
  unsigned char* bytes = target;
  memcpy(bytes, &cw, sizeof(cw));
  memcpy(bytes + status_offset, &sw, sizeof(sw));
}

static int check_saved_registers(void) {
  unsigned char legacy[108];
  _Alignas(16) unsigned char extended[512];
  __asm__ volatile("fninit; fnsave %0; fxsave %1" : "=m"(legacy), "=m"(extended));
  set_words(legacy, 4, CONTROL_OVERFLOW_UNMASKED, OVERFLOW);
  __asm__ volatile("frstor %0" : : "m"(legacy));
  const uint16_t frstor_unmasked = status();
  __asm__ volatile("fninit");
  set_words(legacy, 4, CONTROL_ALL_MASKED, PENDING_OVERFLOW);
  __asm__ volatile("frstor %0" : : "m"(legacy));
  const uint16_t frstor_masked = status();
  __asm__ volatile("fninit");
  set_words(extended, 2, CONTROL_OVERFLOW_UNMASKED, OVERFLOW);
  __asm__ volatile("fxrstor %0" : : "m"(extended));
  const uint16_t fxrstor_unmasked = status();
  __asm__ volatile("fninit");
  set_words(extended, 2, CONTROL_ALL_MASKED, PENDING_OVERFLOW);
  __asm__ volatile("fxrstor %0" : : "m"(extended));
  const uint16_t fxrstor_masked = status();
  __asm__ volatile("fninit");
  return frstor_unmasked == PENDING_OVERFLOW && frstor_masked == OVERFLOW &&
         fxrstor_unmasked == PENDING_OVERFLOW && fxrstor_masked == OVERFLOW;
}

int main(void) {
  if (!check_environment()) return 1;
  if (!check_saved_registers()) return 2;
  return puts("X87_ENV_EXCEPTION_SUMMARY_OK") < 0 ? 3 : 0;
}
