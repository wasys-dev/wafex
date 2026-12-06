// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const HEADER_PATH = path.join(REPO_ROOT, "ThunkLibs", "libvulkan", "VulkanGuestMapAlloc.h");
const GUEST_CPP_PATH = path.join(REPO_ROOT, "ThunkLibs", "libvulkan", "libvulkan_Guest.cpp");

test("VulkanGuestMapAlloc.h compiles as strict C11 without C++ headers and places buffers <4GiB", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "vk-map32-"));
  const cPath = path.join(dir, "harness.c");
  const binPath = path.join(dir, "harness");
  const harness = `
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "VulkanGuestMapAlloc.h"

int main(void) {
  const size_t sizes[4] = {64, 4096, 262144, 4 * 1024 * 1024};
  void* ptrs[4] = {0};
  size_t lens[4] = {0};
  bool used[4] = {false};

  for (int i = 0; i < 4; ++i) {
    ptrs[i] = AllocGuestVkMapBuffer(sizes[i], &lens[i], &used[i]);
    assert(ptrs[i] != NULL);
    assert(used[i]);
    assert(lens[i] >= 4096u);
    uintptr_t u = (uintptr_t)ptrs[i];
    assert((u >> 32) == 0);
    assert(u + lens[i] <= 0x100000000ULL);
    volatile uint8_t* p = (volatile uint8_t*)ptrs[i];
    for (size_t k = 0; k < sizes[i]; k += 4096) {
      assert(p[k] == 0);
    }
    p[0] = (uint8_t)(0xA0 + i);
    p[sizes[i] - 1] = (uint8_t)(0xB0 + i);
    assert(p[0] == (uint8_t)(0xA0 + i));
    assert(p[sizes[i] - 1] == (uint8_t)(0xB0 + i));
  }

  for (int i = 0; i < 4; ++i) {
    FreeGuestVkMapBuffer(ptrs[i], lens[i], used[i]);
  }
  puts("VK_MAP32_OK");
  return 0;
}
`;
  try {
    fs.writeFileSync(cPath, harness, "utf8");
    execFileSync(
      "gcc",
      ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", path.dirname(HEADER_PATH), cPath, "-o", binPath],
      { stdio: "pipe" },
    );
    const out = execFileSync(binPath, { encoding: "utf8" });
    assert.match(out, /VK_MAP32_OK/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("libvulkan_Guest.cpp uses AllocGuestVkMapBuffer for guest_buf and 64-bit mmap for shadow", () => {
  const src = fs.readFileSync(GUEST_CPP_PATH, "utf8");
  assert.match(src, /#include "VulkanGuestMapAlloc\.h"/);
  assert.match(src, /AllocGuestVkMapBuffer\(alloc_bytes, &mmap_len, &used_mmap\)/);
  assert.match(src, /mmap\(nullptr, shadow_len, PROT_READ \| PROT_WRITE, MAP_PRIVATE \| MAP_ANONYMOUS, -1, 0\)/);
  assert.match(src, /FreeGuestVkMapBuffer\(found->shadow, found->mmap_len, true\)/);
  assert.match(src, /FreeGuestVkMapBuffer\(found->ptr, found->mmap_len, found->used_mmap\)/);
});

test("libvulkan_Guest.cpp cleans up g_guest_maps in vkFreeMemory, handles VK_WHOLE_SIZE in vkFlushMappedMemoryRanges, wires vkMapMemory2KHR/vkUnmapMemory2KHR, and avoids libstdc++ headers", () => {
  const src = fs.readFileSync(GUEST_CPP_PATH, "utf8");
  const hdr = fs.readFileSync(HEADER_PATH, "utf8");
  assert.match(src, /FreeGuestVkMapBuffer\(dead_map->shadow, dead_map->mmap_len, true\)/);
  assert.match(src, /FreeGuestVkMapBuffer\(dead_map->ptr, dead_map->mmap_len, dead_map->used_mmap\)/);
  assert.match(src, /upload_sz = \(r\.size == VK_WHOLE_SIZE\) \? avail/);
  assert.match(src, /vkMapMemory2KHR\(/);
  assert.match(src, /vkUnmapMemory2KHR\(/);
  assert.match(src, /"vkMapMemory2KHR"/);
  assert.match(src, /"vkUnmapMemory2KHR"/);
  for (const forbidden of ["<vector>", "<string>", "<memory>", "<iostream>", "<map>", "<unordered_map>"]) {
    assert.ok(!src.includes(forbidden), `libvulkan_Guest.cpp must not include ${forbidden}`);
    assert.ok(!hdr.includes(forbidden), `VulkanGuestMapAlloc.h must not include ${forbidden}`);
  }
});
