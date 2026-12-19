#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Mechanical completeness check for PersistentBlockCache canonical IR key hashing.

Parses every op in External/FEX/.../IR.json and Source/Interface/IR/WasmIR.json
(falling back to sibling ../FEX-wasm worktree when External/FEX is not checked out),
and asserts that every `case IR::OP_*:` in Source/Interface/Core/JIT/JIT.cpp hashes
100% of that op's generated non-Header, non-Args struct payload fields.
"""

from __future__ import annotations

import json
import pathlib
import re
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def _load_ir_json_paths() -> list[pathlib.Path]:
    wasm_ir = REPO_ROOT / "Source/Interface/IR/WasmIR.json"
    candidates = [
        REPO_ROOT / "External/FEX/FEXCore/Source/Interface/IR/IR.json",
        REPO_ROOT.parent / "FEX-wasm/FEXCore/Source/Interface/IR/IR.json",
        REPO_ROOT.parent / "swarm-seat-jit-perf-e713a0cc-FEX-wasm/FEXCore/Source/Interface/IR/IR.json",
    ]
    fex_ir = next((p for p in candidates if p.is_file()), None)
    if fex_ir is None:
        raise FileNotFoundError(f"Could not locate FEX IR.json in {candidates}")
    return [fex_ir, wasm_ir]


def _parse_op_fields() -> dict[str, set[str]]:
    """Return OP_UPPER -> set of non-Header/non-Args payload field names."""
    result: dict[str, set[str]] = {}
    for path in _load_ir_json_paths():
        data = json.loads(path.read_text(encoding="utf-8"))
        for ops in data.get("Ops", {}).values():
            if not isinstance(ops, dict):
                continue
            for sig in ops.keys():
                rhs = sig.split("=", 1)[1].strip() if "=" in sig else sig.strip()
                parts = rhs.split(" ", 1)
                op_name = parts[0].strip()
                args_str = parts[1] if len(parts) > 1 else ""
                fields: set[str] = set()
                for tok in (a.strip() for a in args_str.split(",") if a.strip()):
                    m = re.match(r"^([A-Za-z0-9_]+):([#$])([A-Za-z0-9_]+)", tok)
                    if not m:
                        continue
                    ty, sigil, fname = m.group(1), m.group(2), m.group(3)
                    # SSA/GPR/FPR operands are in Header.Args; OpSize:#Size/ElementSize are in Header.
                    if sigil == "#" or ty in ("SSA", "GPR", "FPR"):
                        continue
                    fields.add(fname)
                if fields:
                    result[f"OP_{op_name.upper()}"] = fields
    return result


def _parse_jit_case_blocks(jit_cpp: pathlib.Path) -> dict[str, str]:
    """Extract body text for every `case IR::OP_*:` in JIT.cpp's cache key switch."""
    text = jit_cpp.read_text(encoding="utf-8")
    switch_count = text.count("switch (Header->Op)")
    if switch_count != 1:
        raise AssertionError(f"Expected exactly 1 `switch (Header->Op)` in JIT.cpp, found {switch_count}")
    start = text.find("switch (Header->Op)")
    # Extract until the matching `default:` block's `break;`
    end = text.find("default:", start)
    if end < 0:
        raise AssertionError("Could not find `default:` in JIT.cpp cache key switch")
    block = text[start:end]
    matches = list(re.finditer(r"case\s+IR::(OP_[A-Z0-9_]+)\s*:", block))
    cases: dict[str, str] = {}
    for idx, m in enumerate(matches):
        op = m.group(1)
        body_start = m.end()
        body_end = matches[idx + 1].start() if idx + 1 < len(matches) else len(block)
        cases[op] = block[body_start:body_end]
    return cases


class TestBlockCacheIRFields(unittest.TestCase):
    def test_all_handled_ops_hash_every_payload_field(self) -> None:
        op_fields = _parse_op_fields()
        cases = _parse_jit_case_blocks(REPO_ROOT / "Source/Interface/Core/JIT/JIT.cpp")
        self.assertGreater(len(cases), 50, "Expected at least 50 canonicalized IR ops in JIT.cpp")

        missing: dict[str, list[str]] = {}
        for op, body in sorted(cases.items()):
            fields = op_fields.get(op, set())
            absent = sorted(
                f for f in fields if not re.search(rf"(?:->|\.)\s*{re.escape(f)}\b", body)
            )
            if absent:
                missing[op] = absent

        self.assertEqual(
            missing,
            {},
            f"JIT.cpp PersistentBlockCache key omits IR payload fields: {json.dumps(missing, indent=2, sort_keys=True)}",
        )


if __name__ == "__main__":
    unittest.main()
