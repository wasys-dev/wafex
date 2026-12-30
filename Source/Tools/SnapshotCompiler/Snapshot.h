// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
bool bind_snapshot(uint64_t pc, const uint8_t* bytes, size_t length);
bool dispatch_snapshot();
bool memory_snapshot();
void request_snapshot_page();
bool isolated_rmw();
void set_isolated_rmw(bool value);
bool isolated_split_store();
void set_isolated_split_store(bool value);
void record_snapshot_marker(uint32_t offset, bool normalizeCarry);
void set_snapshot_marker_carry(uint32_t offset, bool normalizeCarry);
void set_snapshot_marker_base(uint64_t entry_pc);
void reset_snapshot_markers();
unsigned snapshot_prefix(uint64_t rip);
// FEX-decoder-exact NextGuestRIP for the instruction at `rip` (uses offsets[]
// and decoded_end_offset for i == markers - 1 / limit == 1 blocks).
void set_snapshot_decoded_end(uint32_t end_offset);
uint64_t snapshot_next_rip(uint64_t rip);
// True when the guest instruction at `rip` is a CALL (E8 / 9A / FF /2,/3).
bool snapshot_is_call_at(uint64_t rip);
// H2-w393: True iff decoded guest instruction at `rip` is REPE/REPNE CMPS/SCAS
// (F2/F3 + optional legacy/segment/REX prefixes + A6/A7/AE/AF; never LOCK).
bool snapshot_is_rep_cmps_scas_at(uint64_t rip);
bool snapshot_normalize_carry(unsigned prefix);
void report_stage2_carry_trace(uint32_t currentRip, uint32_t completedPrefix,
                               uint32_t markerNormalize, uint32_t pendingCarryInvert,
                               uint32_t nextRip, uint32_t isCall);
void record_snapshot_op(const char* name, size_t length);
