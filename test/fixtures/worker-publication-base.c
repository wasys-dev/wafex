// SPDX-License-Identifier: MIT
#include <stdatomic.h>

static _Atomic int Value = 41;
static int ConstructorCount;

__attribute__((constructor)) static void InitializePublicationBase(void) {
  ConstructorCount++;
}

int publication_base_value(void) {
  return atomic_load_explicit(&Value, memory_order_relaxed);
}

int publication_base_write(int NewValue) {
  atomic_store_explicit(&Value, NewValue, memory_order_relaxed);
  return NewValue;
}

int publication_base_ctor_count(void) {
  return ConstructorCount;
}
