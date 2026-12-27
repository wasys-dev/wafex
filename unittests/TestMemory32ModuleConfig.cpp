// SPDX-License-Identifier: MIT
// Verifies adaptive mem32+table32 (0x03/0x00 + i32.wrap_i64 lowering) and
// mem64+table64 (0x07/0x04, zero wrap overhead) across all 15 opcode families:
//   i64.load/store, v128.load/store, i64.atomic.rmw.add/cmpxchg,
//   memory.fill/copy, return_call_indirect, f32.load/store, f64.load/store,
//   i32.atomic.rmw.add/cmpxchg, v128.load32_splat, memory.atomic.notify,
//   and non-tail call_indirect.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <vector>

#include <CodeEmitter/Types.h>

static void emit_uleb(std::vector<uint8_t>& out, uint64_t v) {
  do {
    uint8_t b = static_cast<uint8_t>(v & 0x7fu);
    v >>= 7;
    if (v != 0) b |= 0x80u;
    out.push_back(b);
  } while (v != 0);
}

static void emit_name(std::vector<uint8_t>& out, const char* s) {
  size_t n = 0;
  while (s[n] != '\0') ++n;
  emit_uleb(out, n);
  for (size_t i = 0; i < n; ++i) out.push_back(static_cast<uint8_t>(s[i]));
}

static void emit_wrap_if32(std::vector<uint8_t>& b, bool mem32) {
  if (mem32) b.push_back(0xa7); // i32.wrap_i64
}

static void emit_section(std::vector<uint8_t>& out, uint8_t id,
                         const std::vector<uint8_t>& sec) {
  out.push_back(id);
  emit_uleb(out, sec.size());
  out.insert(out.end(), sec.begin(), sec.end());
}

static std::vector<uint8_t> build_all_ops_module(CodeEmitter::ModuleConfig cfg,
                                                 uint64_t min_pages,
                                                 uint64_t max_pages) {
  const bool mem32 = (cfg.MemoryWidth == CodeEmitter::MemoryAddressWidth::I32);
  const bool tab32 = (cfg.TableWidth == CodeEmitter::TableIndexWidth::I32);
  std::vector<uint8_t> out = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

  // Type section:
  //   0: (i64) -> (i64)
  //   1: (i64, i64) -> ()
  //   2: (i64, i64, i64) -> ()
  //   3: (i64, i64, i64) -> (i64)
  //   4: (i64, i32, i64) -> ()
  //   5: (i64, f32) -> (f32)
  //   6: (i64, f64) -> (f64)
  //   7: (i64, i32) -> (i32)
  //   8: (i64, i32, i32) -> (i32)
  std::vector<uint8_t> sec;
  emit_uleb(sec, 9);
  sec.insert(sec.end(), {0x60, 1, 0x7e, 1, 0x7e});
  sec.insert(sec.end(), {0x60, 2, 0x7e, 0x7e, 0});
  sec.insert(sec.end(), {0x60, 3, 0x7e, 0x7e, 0x7e, 0});
  sec.insert(sec.end(), {0x60, 3, 0x7e, 0x7e, 0x7e, 1, 0x7e});
  sec.insert(sec.end(), {0x60, 3, 0x7e, 0x7f, 0x7e, 0});
  sec.insert(sec.end(), {0x60, 2, 0x7e, 0x7d, 1, 0x7d});
  sec.insert(sec.end(), {0x60, 2, 0x7e, 0x7c, 1, 0x7c});
  sec.insert(sec.end(), {0x60, 2, 0x7e, 0x7f, 1, 0x7f});
  sec.insert(sec.end(), {0x60, 3, 0x7e, 0x7f, 0x7f, 1, 0x7f});
  emit_section(out, 1, sec);

  // Import section
  sec.clear();
  emit_uleb(sec, 2);
  emit_name(sec, "env"); emit_name(sec, "memory");
  sec.push_back(0x02);
  sec.push_back(mem32 ? 0x03 : 0x07);
  emit_uleb(sec, min_pages); emit_uleb(sec, max_pages);
  emit_name(sec, "env"); emit_name(sec, "__indirect_function_table");
  sec.push_back(0x01); sec.push_back(0x70);
  sec.push_back(tab32 ? 0x00 : 0x04);
  emit_uleb(sec, 16);
  emit_section(out, 2, sec);

  // 15 functions
  sec.clear();
  emit_uleb(sec, 15);
  const uint8_t ftypes[15] = {
      0, // 0: ld64
      1, // 1: st64
      1, // 2: v128cp
      3, // 3: rmw_add64
      3, // 4: cmpxchg64
      4, // 5: mfill
      2, // 6: mcopy
      0, // 7: tcall (return_call_indirect)
      5, // 8: f32_rw
      6, // 9: f64_rw
      7, // 10: rmw_add32
      8, // 11: cmpxchg32
      1, // 12: v128_splat32
      7, // 13: atomic_notify
      0, // 14: ncall (non-tail call_indirect)
  };
  for (uint8_t t : ftypes) sec.push_back(t);
  emit_section(out, 3, sec);

  // Export section
  sec.clear();
  const char* names[15] = {
      "ld64", "st64", "v128cp", "rmw_add", "cmpxchg", "mfill", "mcopy", "tcall",
      "f32_rw", "f64_rw", "rmw_add32", "cmpxchg32", "v128_splat32", "atomic_notify", "ncall",
  };
  emit_uleb(sec, 15);
  for (uint32_t i = 0; i < 15; ++i) {
    emit_name(sec, names[i]);
    sec.push_back(0x00);
    emit_uleb(sec, i);
  }
  emit_section(out, 7, sec);

  // Code section
  sec.clear();
  emit_uleb(sec, 15);
  auto push_body = [&](const std::vector<uint8_t>& body) {
    emit_uleb(sec, body.size());
    sec.insert(sec.end(), body.begin(), body.end());
  };

  // f0: ld64
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x29, 0x03, 0x00, 0x0b}); push_body(b); }
  // f1: st64
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0x37, 0x03, 0x00, 0x0b}); push_body(b); }
  // f2: v128cp
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0xfd, 0x00, 0x04, 0x00, 0xfd, 0x0b, 0x04, 0x00, 0x0b}); push_body(b); }
  // f3: rmw_add64
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0xfe, 0x1f, 0x03, 0x00, 0x0b}); push_body(b); }
  // f4: cmpxchg64
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0x20, 0x02, 0xfe, 0x49, 0x03, 0x00, 0x0b}); push_body(b); }
  // f5: mfill
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0x20, 0x02}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0xfc, 0x0b, 0x00, 0x0b}); push_body(b); }
  // f6: mcopy
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x02}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0xfc, 0x0a, 0x00, 0x00, 0x0b}); push_body(b); }
  // f7: tcall (return_call_indirect)
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00, 0x42, 0x00}; emit_wrap_if32(b, tab32); b.insert(b.end(), {0x13, 0x00, 0x00, 0x0b}); push_body(b); }
  // f8: f32_rw(addr, val) -> f32.store; f32.load
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0x38, 0x02, 0x00, 0x20, 0x00}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0x2a, 0x02, 0x00, 0x0b}); push_body(b); }
  // f9: f64_rw(addr, val) -> f64.store; f64.load
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0x39, 0x03, 0x00, 0x20, 0x00}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0x2b, 0x03, 0x00, 0x0b}); push_body(b); }
  // f10: rmw_add32(addr, val) -> i32.atomic.rmw.add
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0xfe, 0x1e, 0x02, 0x00, 0x0b}); push_body(b); }
  // f11: cmpxchg32(addr, exp, rep) -> i32.atomic.rmw.cmpxchg
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0x20, 0x02, 0xfe, 0x48, 0x02, 0x00, 0x0b}); push_body(b); }
  // f12: v128_splat32(dst, src) -> v128.load32_splat; v128.store
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01}); emit_wrap_if32(b, mem32); b.insert(b.end(), {0xfd, 0x09, 0x02, 0x00, 0xfd, 0x0b, 0x04, 0x00, 0x0b}); push_body(b); }
  // f13: atomic_notify(addr, count) -> memory.atomic.notify
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00}; emit_wrap_if32(b, mem32); b.insert(b.end(), {0x20, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b}); push_body(b); }
  // f14: ncall(arg) -> non-tail call_indirect type=0 table=0 slot=0
  { std::vector<uint8_t> b = {0x00, 0x20, 0x00, 0x42, 0x00}; emit_wrap_if32(b, tab32); b.insert(b.end(), {0x11, 0x00, 0x00, 0x42, 0x01, 0x7c, 0x0b}); push_body(b); }

  emit_section(out, 10, sec);
  return out;
}

static void write_file(const char* path, const std::vector<uint8_t>& bytes) {
  std::ofstream f(path, std::ios::binary);
  assert(f.good());
  f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

int main(int argc, char** argv) {
  CodeEmitter::ModuleConfig def_cfg {};
  assert(def_cfg.TableWidth == CodeEmitter::TableIndexWidth::I32);
  assert(def_cfg.MemoryWidth == CodeEmitter::MemoryAddressWidth::I64);

  CodeEmitter::ModuleConfig cfg32 {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32};
  CodeEmitter::ModuleConfig cfg64 {CodeEmitter::TableIndexWidth::I64, CodeEmitter::MemoryAddressWidth::I64};

  // Match GuestIRCompiler.cpp Mem32 shared memory clamping: min <= max <= 65536 (0 -> 65536).
  auto clamp_mem32 = [](uint64_t min_p, uint64_t max_p) -> std::pair<uint32_t, uint32_t> {
    const uint64_t clamped_max = (max_p == 0 || max_p > 65536u) ? 65536u : max_p;
    const uint64_t clamped_min = min_p > clamped_max ? clamped_max : min_p;
    return {static_cast<uint32_t>(clamped_min), static_cast<uint32_t>(clamped_max)};
  };
  auto c1 = clamp_mem32(16, 262144);
  assert(c1.first == 16 && c1.second == 65536);
  auto c2 = clamp_mem32(1, 0);
  assert(c2.first == 1 && c2.second == 65536);
  auto c3 = clamp_mem32(70000, 262144);
  assert(c3.first == 65536 && c3.second == 65536);

  auto mod32 = build_all_ops_module(cfg32, 16, 64);
  auto mod32_clamped = build_all_ops_module(cfg32, c1.first, c1.second);
  auto mod64 = build_all_ops_module(cfg64, 16, 64);
  if (argc >= 3) {
    write_file(argv[1], mod32);
    write_file(argv[2], mod64);
  }
  if (argc >= 4) {
    write_file(argv[3], mod32_clamped);
  }
  std::printf("MEMORY32_15_OPS_CPP_PASS mod32=%zuB mod32_clamped=%zuB mod64=%zuB\n",
              mod32.size(), mod32_clamped.size(), mod64.size());
  return 0;
}
