// SPDX-License-Identifier: MIT
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <sys/resource.h>

namespace FEX::HLE::Wasm {
struct GuestTimeval64 {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};

struct GuestRusage64 {
  GuestTimeval64 UserTime;
  GuestTimeval64 SystemTime;
  std::int64_t MaxRSS;
  std::int64_t IxRSS;
  std::int64_t IdRSS;
  std::int64_t IsRSS;
  std::int64_t MinorFaults;
  std::int64_t MajorFaults;
  std::int64_t Swaps;
  std::int64_t InputBlocks;
  std::int64_t OutputBlocks;
  std::int64_t MessagesSent;
  std::int64_t MessagesReceived;
  std::int64_t SignalsReceived;
  std::int64_t VoluntaryContextSwitches;
  std::int64_t InvoluntaryContextSwitches;
};

struct GuestTimeval32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};

// Pinned x86 compat_rusage layout: two old_timeval32 records followed by
// fourteen compat_long_t counters. Host rusage objects are never copied raw.
struct GuestRusage32 {
  GuestTimeval32 UserTime;
  GuestTimeval32 SystemTime;
  std::int32_t MaxRSS;
  std::int32_t IxRSS;
  std::int32_t IdRSS;
  std::int32_t IsRSS;
  std::int32_t MinorFaults;
  std::int32_t MajorFaults;
  std::int32_t Swaps;
  std::int32_t InputBlocks;
  std::int32_t OutputBlocks;
  std::int32_t MessagesSent;
  std::int32_t MessagesReceived;
  std::int32_t SignalsReceived;
  std::int32_t VoluntaryContextSwitches;
  std::int32_t InvoluntaryContextSwitches;
};

inline std::int32_t NarrowCompatRusageValue(std::int64_t Value) noexcept {
  return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Value));
}

inline GuestRusage64 ToGuestRusage64(const struct rusage& Usage) noexcept {
  return {
    {static_cast<std::int64_t>(Usage.ru_utime.tv_sec), static_cast<std::int64_t>(Usage.ru_utime.tv_usec)},
    {static_cast<std::int64_t>(Usage.ru_stime.tv_sec), static_cast<std::int64_t>(Usage.ru_stime.tv_usec)},
    static_cast<std::int64_t>(Usage.ru_maxrss),
    static_cast<std::int64_t>(Usage.ru_ixrss),
    static_cast<std::int64_t>(Usage.ru_idrss),
    static_cast<std::int64_t>(Usage.ru_isrss),
    static_cast<std::int64_t>(Usage.ru_minflt),
    static_cast<std::int64_t>(Usage.ru_majflt),
    static_cast<std::int64_t>(Usage.ru_nswap),
    static_cast<std::int64_t>(Usage.ru_inblock),
    static_cast<std::int64_t>(Usage.ru_oublock),
    static_cast<std::int64_t>(Usage.ru_msgsnd),
    static_cast<std::int64_t>(Usage.ru_msgrcv),
    static_cast<std::int64_t>(Usage.ru_nsignals),
    static_cast<std::int64_t>(Usage.ru_nvcsw),
    static_cast<std::int64_t>(Usage.ru_nivcsw),
  };
}

inline GuestRusage32 ToGuestRusage32(const GuestRusage64& Usage) noexcept {
  return {
    {NarrowCompatRusageValue(Usage.UserTime.Seconds), NarrowCompatRusageValue(Usage.UserTime.Microseconds)},
    {NarrowCompatRusageValue(Usage.SystemTime.Seconds), NarrowCompatRusageValue(Usage.SystemTime.Microseconds)},
    NarrowCompatRusageValue(Usage.MaxRSS),
    NarrowCompatRusageValue(Usage.IxRSS),
    NarrowCompatRusageValue(Usage.IdRSS),
    NarrowCompatRusageValue(Usage.IsRSS),
    NarrowCompatRusageValue(Usage.MinorFaults),
    NarrowCompatRusageValue(Usage.MajorFaults),
    NarrowCompatRusageValue(Usage.Swaps),
    NarrowCompatRusageValue(Usage.InputBlocks),
    NarrowCompatRusageValue(Usage.OutputBlocks),
    NarrowCompatRusageValue(Usage.MessagesSent),
    NarrowCompatRusageValue(Usage.MessagesReceived),
    NarrowCompatRusageValue(Usage.SignalsReceived),
    NarrowCompatRusageValue(Usage.VoluntaryContextSwitches),
    NarrowCompatRusageValue(Usage.InvoluntaryContextSwitches),
  };
}

inline GuestRusage32 ToGuestRusage32(const struct rusage& Usage) noexcept {
  return ToGuestRusage32(ToGuestRusage64(Usage));
}

static_assert(sizeof(GuestTimeval64) == 16);
static_assert(sizeof(GuestRusage64) == 144 && offsetof(GuestRusage64, InvoluntaryContextSwitches) == 136);
static_assert(sizeof(GuestTimeval32) == 8);
static_assert(sizeof(GuestRusage32) == 72);
static_assert(offsetof(GuestRusage32, UserTime) == 0 && offsetof(GuestRusage32, SystemTime) == 8);
static_assert(offsetof(GuestRusage32, MaxRSS) == 16 && offsetof(GuestRusage32, InvoluntaryContextSwitches) == 68);
} // namespace FEX::HLE::Wasm
