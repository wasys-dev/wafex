// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Freestanding log sink for the wasm64 runtime module. The prototype
passes format strings through untouched (call sites log literals); a host
import route lands with the WJS bridge. Fatal paths trap -- the JIT never
continues past a backend invariant failure. Build status: joins the wasm64
link once musl-wasm provides the libc header surface (fextl headers compile
against it); excluded from the current shim-only build.
$end_info$
*/

#include <FEXCore/Utils/LogManager.h>

#include <cstdint>

namespace FEXCore::Utils {

char const* FormatInto(char const* Fmt, ...) {
  // Prototype passthrough: every current call site logs a literal.
  return Fmt;
}

void LogMessage(char const* Level, char const* Message) {
  // Host import route (wjs_log-style) lands with the commit bridge; dropped
  // until then.
  (void)Level;
  (void)Message;
}

void LogFatal(char const* Message) {
  (void)Message;
  __builtin_trap();
}

} // namespace FEXCore::Utils
