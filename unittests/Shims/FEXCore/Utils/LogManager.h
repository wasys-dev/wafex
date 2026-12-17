// SPDX-License-Identifier: MIT
/*
$info$
tags: protosubset|utils
desc: Minimal LogManager subset with a sink hook so the wasm64 build can route
logs to a host import instead of stderr. Spellings match upstream FEXCore.
$end_info$
*/
#pragma once
#include <cstdint>
#include <cstdarg>

namespace FEXCore::Utils {
// Implemented per-build: host prints to stderr, wasm64 target routes to a
// WJS-style host import (or drops). Never returns on Fatal.
void LogMessage(char const* Level, char const* Message);
[[noreturn]] void LogFatal(char const* Message);
}

// Format-string variants kept FEX-spelled so call sites survive the merge.
#define LOGMAN_MSG_A_FMT(...) ::FEXCore::Utils::LogMessage("Error", ::FEXCore::Utils::FormatInto(__VA_ARGS__))
#define LOGMAN_THROW_A_FMT(cond, ...)      \
  do {                                     \
    if (!(cond)) {                         \
      ::FEXCore::Utils::LogFatal(::FEXCore::Utils::FormatInto(__VA_ARGS__)); \
    }                                      \
  } while (0)
#define LOGMAN_UNIMPLEMENTED_FMT(...) ::FEXCore::Utils::LogMessage("Unimplemented", ::FEXCore::Utils::FormatInto(__VA_ARGS__))
#define LOGMAN_UNIMPLEMENTED() ::FEXCore::Utils::LogMessage("Unimplemented", "Hit unimplemented code path")

namespace FEXCore::Utils {
// Tiny formatting helper: returns a thread_local buffer with vsnprintf output.
// Host and wasm64 builds provide the same semantics.
char const* FormatInto(char const* Fmt, ...) __attribute__((format(printf, 1, 2)));
}
