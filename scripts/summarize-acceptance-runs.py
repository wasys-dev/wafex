#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Aggregate saved --json-out acceptance summaries into a concise Markdown report."""

from __future__ import annotations

import argparse
import glob
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import sys
import tempfile


def _atomic_write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.tmp.", dir=str(path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
        os.replace(tmp_path, path)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def _safe_int_or(val: object, default: int = 0) -> int:
    if isinstance(val, bool) or val is None:
        return default
    if isinstance(val, int):
        return val
    if isinstance(val, float):
        return int(val) if math.isfinite(val) else default
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return default
        try:
            return int(s)
        except ValueError:
            try:
                f = float(s)
                return int(f) if math.isfinite(f) else default
            except ValueError:
                return default
    return default


def _safe_float_or(val: object, default: float = 0.0) -> float:
    if isinstance(val, bool) or val is None:
        return default
    if isinstance(val, (int, float)):
        f = float(val)
        return f if math.isfinite(f) else default
    if isinstance(val, str):
        s = val.strip()
        if not s:
            return default
        try:
            f = float(s)
            return f if math.isfinite(f) else default
        except ValueError:
            return default
    return default


def _fmt_val(val: object, default: str = "-") -> str:
    return default if val is None else str(val)


def _extract_non_bg_count(summary: dict[str, object]) -> str:
    rounds = summary.get("rounds")
    if isinstance(rounds, list) and len(rounds) > 0:
        vals: list[str] = []
        any_present = False
        for r in rounds:
            if isinstance(r, dict) and r.get("nonBgCount") is not None:
                vals.append(str(r["nonBgCount"]))
                any_present = True
            else:
                vals.append("-")
        return ",".join(vals) if any_present else "-"
    if summary.get("nonBgCount") is not None:
        return str(summary["nonBgCount"])
    return "-"


def _extract_round_details(summary: dict[str, object]) -> list[dict[str, object]]:
    rounds = summary.get("rounds")
    if not isinstance(rounds, list):
        return []
    details: list[dict[str, object]] = []
    for idx, r in enumerate(rounds):
        if not isinstance(r, dict):
            continue
        bbox = r.get("nonBgBBox")
        px_ok = r.get("pixel_ok")
        px_dict = r.get("pixel_check") if isinstance(r.get("pixel_check"), dict) else {}
        colors_ok_raw = r.get("colorsOk", px_dict.get("colorsOk"))
        present_colors_raw = r.get("presentColors", px_dict.get("presentColors"))
        present_colors = [str(c) for c in present_colors_raw] if isinstance(present_colors_raw, list) else None
        round_num = _safe_int_or(r.get("round"), idx + 1)
        if round_num <= 0:
            round_num = idx + 1
        detail: dict[str, object] = {
            "round": round_num,
            "gpu_presents": _fmt_val(r.get("gpu_presents")),
            "app_exit": _fmt_val(r.get("app_exit")),
            "nonBgCount": _fmt_val(r.get("nonBgCount")),
            "nonBgBBox": json.dumps(bbox) if isinstance(bbox, list) else "-",
            "pixel_ok": "PASS" if px_ok is True else ("FAIL" if px_ok is False else "-"),
            "colorsOk": "PASS" if colors_ok_raw is True else ("FAIL" if colors_ok_raw is False else "-"),
            "presentColors": present_colors,
        }
        cc_stats = r.get("codeCacheStats") if r.get("codeCacheStats") is not None else r.get("code_cache_stats")
        if isinstance(cc_stats, list):
            cc_stats = _aggregate_cc_entries_for_round(cc_stats, round_num)
        if isinstance(cc_stats, dict):
            detail["codeCacheStats"] = cc_stats
        details.append(detail)
    return details


def _aggregate_cc_entries_for_round(entries: list[object], round_num: int) -> dict[str, object] | None:
    has_round_tags = any(isinstance(e, dict) and isinstance(e.get("round"), int) and not isinstance(e.get("round"), bool) for e in entries)
    selected: list[dict[str, object]] = []
    if has_round_tags:
        inferred = 1
        for e in entries:
            if not isinstance(e, dict):
                continue
            rv = e.get("round")
            if isinstance(rv, int) and not isinstance(rv, bool) and rv > 0:
                inferred = rv
            if inferred == round_num:
                selected.append(e)
            if e.get("phase") == "post-round" and isinstance(rv, int):
                inferred = rv + 1
    else:
        selected = [e for e in entries if isinstance(e, dict)]
    if not selected:
        return None
    live = [e for e in selected if e.get("phase") == "live"]
    post = [e for e in selected if e.get("phase") == "post-round"]
    src = live if live else selected
    hits = sum(_safe_int_or(e.get("hits")) for e in src)
    misses = sum(_safe_int_or(e.get("misses")) for e in src)
    stores = sum(_safe_int_or(e.get("stores")) for e in src)
    compile_ms = round(sum(_safe_float_or(e.get("totalCompileMs")) for e in src), 2)
    lazy_mat = sum(_safe_int_or(e.get("lazyMaterializations")) for e in src)
    lazy_ms = round(sum(_safe_float_or(e.get("lazyMaterializeMs")) for e in src), 2)
    bytes_saved = sum(_safe_int_or(e.get("bytesSaved")) for e in src)
    hyd_entries = max((_safe_int_or(e.get("hydratedEntries")) for e in live), default=0) if live else 0
    if hyd_entries == 0 and post:
        hyd_entries = max((_safe_int_or(e.get("hydratedEntries")) for e in post), default=0)
    hyd_ms = round(max((_safe_float_or(e.get("hydratedMs")) for e in live), default=0.0), 2) if live else 0.0
    if hyd_ms == 0.0 and post:
        hyd_ms = round(max((_safe_float_or(e.get("hydratedMs")) for e in post), default=0.0), 2)
    entries_count = max((_safe_int_or(e.get("entries")) for e in (post or src)), default=0)
    return {
        "round": round_num,
        "workers": len(live),
        "hits": hits,
        "misses": misses,
        "stores": stores,
        "entries": entries_count,
        "totalCompileMs": compile_ms,
        "lazyMaterializations": lazy_mat,
        "lazyMaterializeMs": lazy_ms,
        "hydratedEntries": hyd_entries,
        "hydratedMs": hyd_ms,
        "bytesSaved": bytes_saved,
    }


def _extract_code_cache_peaks(
    summary: dict[str, object],
    cc_stats: object,
    cc_summary: object,
) -> dict[str, object]:
    entries: list[dict[str, object]] = []
    seen_entry_ids: set[int] = set()
    for candidate in (
        summary.get("codeCacheStats"),
        summary.get("code_cache_stats"),
        cc_stats,
        cc_summary,
    ):
        if isinstance(candidate, dict):
            if id(candidate) not in seen_entry_ids:
                seen_entry_ids.add(id(candidate))
                entries.append(candidate)
        elif isinstance(candidate, list):
            for e in candidate:
                if isinstance(e, dict) and id(e) not in seen_entry_ids:
                    seen_entry_ids.add(id(e))
                    entries.append(e)
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if not isinstance(r, dict):
                continue
            r_cc = r.get("codeCacheStats") if r.get("codeCacheStats") is not None else r.get("code_cache_stats")
            if isinstance(r_cc, dict):
                if id(r_cc) not in seen_entry_ids:
                    seen_entry_ids.add(id(r_cc))
                    entries.append(r_cc)
            elif isinstance(r_cc, list):
                for e in r_cc:
                    if isinstance(e, dict) and id(e) not in seen_entry_ids:
                        seen_entry_ids.add(id(e))
                        entries.append(e)

    hit_rates: list[float] = []
    lazy_mats: list[int] = []
    lazy_ms: list[float] = []
    compile_ms: list[float] = []
    retained: list[int] = []
    gc_nudges: list[int] = []
    gc_uncollected: list[int] = []
    gc_idle_drops: list[int] = []
    shared_mod_hits: list[int] = []
    for e in entries:
        hr = e.get("hitRate")
        if isinstance(hr, (int, float)) and not isinstance(hr, bool):
            hit_rates.append(float(hr))
        lm = e.get("lazyMaterializations")
        if isinstance(lm, (int, float)) and not isinstance(lm, bool):
            lazy_mats.append(int(lm))
        lms = e.get("lazyMaterializeMs")
        if isinstance(lms, (int, float)) and not isinstance(lms, bool):
            lazy_ms.append(float(lms))
        cms = e.get("totalCompileMs")
        if isinstance(cms, (int, float)) and not isinstance(cms, bool):
            compile_ms.append(float(cms))
        rb = e.get("retainedBytes")
        if isinstance(rb, (int, float)) and not isinstance(rb, bool):
            retained.append(int(rb))
        gs = e.get("gcStats")
        if isinstance(gs, dict):
            if isinstance(gs.get("nudges"), (int, float)) and not isinstance(gs.get("nudges"), bool):
                gc_nudges.append(int(gs["nudges"]))
            if isinstance(gs.get("uncollected"), (int, float)) and not isinstance(gs.get("uncollected"), bool):
                gc_uncollected.append(int(gs["uncollected"]))
            if isinstance(gs.get("idleModuleDrops"), (int, float)) and not isinstance(gs.get("idleModuleDrops"), bool):
                gc_idle_drops.append(int(gs["idleModuleDrops"]))
        smh = e.get("sharedModuleHits")
        if isinstance(smh, (int, float)) and not isinstance(smh, bool):
            shared_mod_hits.append(int(smh))

    out: dict[str, object] = {}
    if hit_rates:
        out["max_hit_rate"] = round(max(hit_rates), 4)
    if lazy_mats:
        out["max_lazy_materializations"] = max(lazy_mats)
    if lazy_ms:
        out["max_lazy_materialize_ms"] = round(max(lazy_ms), 2)
    if compile_ms:
        out["total_compile_ms"] = round(sum(compile_ms), 2)
    if retained:
        out["retained_bytes_mib"] = round(max(retained) / (1024 * 1024), 2)
    if gc_nudges or gc_uncollected or gc_idle_drops:
        gc_out: dict[str, int] = {}
        if gc_nudges:
            gc_out["nudges"] = max(gc_nudges)
        if gc_uncollected:
            gc_out["uncollected"] = max(gc_uncollected)
        if gc_idle_drops:
            gc_out["idleModuleDrops"] = max(gc_idle_drops)
        out["gc_stats"] = gc_out
    if shared_mod_hits:
        out["shared_mod_hits"] = max(shared_mod_hits)
    return out


def _extract_code_cache_by_round(summary: dict[str, object]) -> dict[str, dict[str, object]] | None:
    existing = summary.get("code_cache_by_round")
    if isinstance(existing, dict) and existing:
        out: dict[str, dict[str, object]] = {}
        for k, v in existing.items():
            if isinstance(v, dict):
                out[str(k)] = dict(v)
        if out:
            return out
    rounds = summary.get("rounds")
    by_round: dict[str, dict[str, object]] = {}
    if isinstance(rounds, list):
        for idx, r in enumerate(rounds):
            if not isinstance(r, dict):
                continue
            r_num = _safe_int_or(r.get("round"), idx + 1)
            if r_num <= 0:
                r_num = idx + 1
            r_cc = r.get("codeCacheStats") if r.get("codeCacheStats") is not None else r.get("code_cache_stats")
            if isinstance(r_cc, list):
                agg = _aggregate_cc_entries_for_round(r_cc, r_num)
                if agg:
                    by_round[f"round{r_num}"] = agg
            elif isinstance(r_cc, dict):
                by_round[f"round{r_num}"] = dict(r_cc)
    if by_round:
        return by_round
    top_cc = summary.get("codeCacheStats") if summary.get("codeCacheStats") is not None else summary.get("code_cache_stats")
    if isinstance(top_cc, list) and top_cc:
        round_nums: list[int] = []
        for e in top_cc:
            if isinstance(e, dict) and isinstance(e.get("round"), int) and not isinstance(e.get("round"), bool):
                if e["round"] not in round_nums:
                    round_nums.append(e["round"])
        for r_num in sorted(round_nums or [1]):
            agg = _aggregate_cc_entries_for_round(top_cc, r_num)
            if agg:
                by_round[f"round{r_num}"] = agg
    return by_round or None


_WHDR_DONE_RE = re.compile(r"\b(?:AUDIO_PROBE_)?WHDR_DONE=([01])\b")
_AUDIO_STATUS_LINE_RE = re.compile(r"\bAUDIO_STATUS:\s*(.*)")
_WASM_TRAP_FRAME_RE = re.compile(r"\bat\s+(?:(.+?)\s+\((wasm://wasm/[^\s)]+)\)|(wasm://wasm/[^\s)]+))")
_X_ERROR_RE = re.compile(r"\bX Error of failed request:\s*(.+?)\s*$")
_X_ERROR_OPCODE_RE = re.compile(r"\bMajor opcode of failed request:\s*(.+?)\s*$")
_X_ERROR_RESOURCE_RE = re.compile(r"\bResource id in failed request:\s*(.+?)\s*$")
_FEX_JIT_TRAP_RE = re.compile(r"\[fex-jit-trap\]\s+(.*)")


def _extract_jit_traps(summary: dict[str, object]) -> list[dict[str, object]]:
    existing = summary.get("jit_traps")
    if isinstance(existing, list) and existing:
        out: list[dict[str, object]] = []
        for item in existing:
            if isinstance(item, dict):
                out.append(dict(item))
        if out:
            return out[:8]
    sources: list[str] = []
    failures = summary.get("failures")
    if isinstance(failures, list):
        sources.extend(str(f) for f in failures)
    for k in ("console_text", "console_tail", "log_text"):
        if isinstance(summary.get(k), str):
            sources.append(summary[k])
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict):
                for k in ("console_text", "console_tail"):
                    if isinstance(r.get(k), str):
                        sources.append(r[k])
    traps: list[dict[str, object]] = []
    for src in sources:
        norm_src = src.replace("\\r\\n", "\n").replace("\\n", "\n")
        for line in norm_src.splitlines():
            m = _FEX_JIT_TRAP_RE.search(line)
            if not m:
                continue
            raw_jt = m.group(1).strip()
            prefix, err_sep, err_val = raw_jt.partition(" err=")
            kv = dict(re.findall(r"([a-zA-Z0-9_]+)=([^\s]+)", prefix if err_sep else raw_jt))
            traps.append(
                {
                    "first_slot": int(kv["firstSlot"]) if "firstSlot" in kv and kv["firstSlot"].lstrip("-").isdigit() else None,
                    "ord": int(kv["ord"]) if "ord" in kv and kv["ord"].lstrip("-").isdigit() else None,
                    "funcs": int(kv["funcs"]) if "funcs" in kv and kv["funcs"].lstrip("-").isdigit() else None,
                    "frame": kv.get("frame"),
                    "err": err_val.strip() if err_sep else kv.get("err"),
                    "raw": raw_jt,
                }
            )
            if len(traps) >= 8:
                return traps
    return traps


def _extract_error_lines(summary: dict[str, object], key: str, limit: int = 20) -> list[str]:
    found: list[str] = []
    seen: set[str] = set()
    sources: list[object] = [summary.get(key)]
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict):
                sources.append(r.get(key))
    for src in sources:
        if not isinstance(src, list):
            continue
        for item in src:
            line = str(item).strip()
            if line and line not in seen:
                seen.add(line)
                found.append(line)
                if len(found) >= limit:
                    return found
    return found


def _extract_wine_errors(summary: dict[str, object], limit: int = 20) -> list[str]:
    return _extract_error_lines(summary, "wine_errors", limit=limit)


def _extract_wasm_errors(summary: dict[str, object], limit: int = 20) -> list[str]:
    return _extract_error_lines(summary, "wasm_errors", limit=limit)


def _extract_x_errors(summary: dict[str, object]) -> list[dict[str, object]]:
    existing = summary.get("x_errors")
    if isinstance(existing, list) and existing:
        out: list[dict[str, object]] = []
        for item in existing:
            if isinstance(item, dict) and item.get("error"):
                out.append(
                    {
                        "error": str(item["error"]),
                        "major_opcode": item.get("major_opcode"),
                        "resource_id": item.get("resource_id"),
                    }
                )
        if out:
            return out[:8]
    sources: list[str] = []
    failures = summary.get("failures")
    if isinstance(failures, list):
        sources.extend(str(f) for f in failures)
    for k in ("console_text", "console_tail", "log_text"):
        if isinstance(summary.get(k), str):
            sources.append(summary[k])
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict):
                for k in ("console_text", "console_tail"):
                    if isinstance(r.get(k), str):
                        sources.append(r[k])
    errors: list[dict[str, object]] = []
    current: dict[str, object] | None = None
    for src in sources:
        current = None
        norm_src = src.replace("\\r\\n", "\n").replace("\\n", "\n")
        for line in norm_src.splitlines():
            m = _X_ERROR_RE.search(line)
            if m:
                current = {
                    "error": m.group(1).strip(),
                    "major_opcode": None,
                    "resource_id": None,
                }
                if len(errors) < 8:
                    errors.append(current)
            elif current is not None:
                if mo := _X_ERROR_OPCODE_RE.search(line):
                    current["major_opcode"] = mo.group(1).strip()
                elif mr := _X_ERROR_RESOURCE_RE.search(line):
                    current["resource_id"] = mr.group(1).strip()
                    current = None
                elif not any(tok in line for tok in ("Minor opcode of failed request:", "Serial number of failed request:", "Current serial number in output stream:")):
                    current = None
    return errors


def _extract_wasm_traps(summary: dict[str, object]) -> list[str]:
    sources: list[str] = []
    failures = summary.get("failures")
    if isinstance(failures, list):
        sources.extend(str(f) for f in failures)
    if isinstance(summary.get("console_text"), str):
        sources.append(summary["console_text"])
    if isinstance(summary.get("log_text"), str):
        sources.append(summary["log_text"])
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict) and isinstance(r.get("console_text"), str):
                sources.append(r["console_text"])
    frames: list[str] = []
    seen: set[str] = set()
    for src in sources:
        for line in src.splitlines():
            m = _WASM_TRAP_FRAME_RE.search(line)
            if not m:
                continue
            func_name = m.group(1).strip() if m.group(1) else None
            loc = m.group(2) or m.group(3)
            raw_frame = f"at {func_name} ({loc})" if func_name else f"at {loc}"
            if raw_frame not in seen:
                seen.add(raw_frame)
                frames.append(raw_frame)
                if len(frames) >= 8:
                    return frames
    return frames


def _check_cc_stats_list_timeout(entries: list[object], require_post_hydrated: bool = True) -> dict[str, object] | None:
    dicts = [e for e in entries if isinstance(e, dict)]
    if not dicts:
        return None
    r2_start = None
    for idx, e in enumerate(dicts):
        rnd = e.get("round")
        if isinstance(rnd, int) and not isinstance(rnd, bool) and rnd >= 2:
            r2_start = idx
            break
    scoped = dicts[r2_start:] if r2_start is not None else dicts
    live_entries = [e for e in scoped if e.get("phase") == "live"]
    post_entries = [e for e in scoped if e.get("phase") == "post-round"]
    max_post_hydrated = max((int(e.get("hydratedEntries") or 0) for e in post_entries), default=0)
    if live_entries and post_entries and max_post_hydrated > 0 and all(int(e.get("hydratedEntries") or 0) == 0 for e in live_entries):
        max_post_ms = max((float(e.get("hydratedMs") or 0.0) for e in post_entries), default=0.0)
        return {
            "hydration_timeout": True,
            "live_workers_zero_hydrated": len(live_entries),
            "post_round_hydrated_entries": max_post_hydrated,
            "post_round_hydrated_ms": round(max_post_ms, 1),
            "message": (
                f"warm-cache hydration timeout: {len(live_entries)} live worker(s) had hydratedEntries=0 "
                f"while post-round hydrated {max_post_hydrated} entries in {round(max_post_ms, 1)}ms"
            ),
        }
    hh_list = [e.get("hostHydrateStats") for e in scoped if isinstance(e.get("hostHydrateStats"), dict)]
    if not hh_list:
        hh_list = [e.get("hostHydrateStats") for e in dicts if isinstance(e.get("hostHydrateStats"), dict)]
    max_hh_req = max((int(h.get("requests") or 0) for h in hh_list), default=0)
    max_hh_rows = max((int(h.get("lastRowCount") or 0) for h in hh_list), default=0)
    max_hh_ms = max((float(h.get("lastHydrateMs") or 0.0) for h in hh_list), default=0.0)
    max_entries = max((int(e.get("entries") or 0) for e in scoped), default=0)
    target_entries = live_entries if live_entries else scoped
    if target_entries and all(int(e.get("hydratedEntries") or 0) == 0 for e in target_entries) and (
        max_hh_req > 0 or max_hh_rows > 0 or (not require_post_hydrated and r2_start is not None and max_entries > 0)
    ):
        return {
            "hydration_timeout": True,
            "live_workers_zero_hydrated": len(target_entries),
            "post_round_hydrated_entries": max_hh_rows or max_entries,
            "post_round_hydrated_ms": round(max_hh_ms, 1),
            "host_hydrate_requests": max_hh_req,
            "message": (
                f"warm-cache hydration regression: {len(target_entries)} worker snapshot(s) had hydratedEntries=0 "
                f"while hostHydrateStats.requests={max_hh_req}, lastRowCount={max_hh_rows}, entries={max_entries}"
            ),
        }
    return None


def _detect_warm_cache_hydration_timeout(summary: dict[str, object]) -> dict[str, object] | None:
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        start_idx = 1 if len(rounds) >= 2 else 0
        for r in rounds[start_idx:]:
            if isinstance(r, dict):
                r_cc = r.get("codeCacheStats") if r.get("codeCacheStats") is not None else r.get("code_cache_stats")
                if isinstance(r_cc, list):
                    found = _check_cc_stats_list_timeout(r_cc, require_post_hydrated=False)
                    if found is not None:
                        return found
    top_cc = summary.get("codeCacheStats") if summary.get("codeCacheStats") is not None else summary.get("code_cache_stats")
    if isinstance(top_cc, list):
        found = _check_cc_stats_list_timeout(top_cc, require_post_hydrated=False)
        if found is not None:
            return found
    if isinstance(top_cc, dict):
        hh = summary.get("hostHydrateStats") if isinstance(summary.get("hostHydrateStats"), dict) else top_cc.get("hostHydrateStats")
        hh_req = int(hh.get("requests") or 0) if isinstance(hh, dict) else 0
        hh_rows = int(hh.get("lastRowCount") or 0) if isinstance(hh, dict) else 0
        hyd = int(top_cc.get("hydratedEntries") or 0)
        if hyd == 0 and (hh_req > 0 or hh_rows > 0):
            return {
                "hydration_timeout": True,
                "live_workers_zero_hydrated": 1,
                "post_round_hydrated_entries": hh_rows,
                "post_round_hydrated_ms": round(float(hh.get("lastHydrateMs") or 0.0), 1) if isinstance(hh, dict) else 0.0,
                "host_hydrate_requests": hh_req,
                "message": (
                    f"warm-cache hydration regression: hostHydrateStats.requests={hh_req} "
                    f"(lastRowCount={hh_rows}) while codeCacheStats.hydratedEntries=0"
                ),
            }
    return None


def _detect_input_probe_warning(summary: dict[str, object], row: dict[str, object]) -> dict[str, object] | None:
    profile = str(row.get("profile") or summary.get("profile") or "").strip()
    if profile != "input-probe":
        return None
    console_parts: list[str] = []
    if isinstance(summary.get("console_tail"), str):
        console_parts.append(summary["console_tail"])
    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if isinstance(r, dict) and isinstance(r.get("console_tail"), str):
                console_parts.append(r["console_tail"])
    console_text = "\n".join(console_parts)
    ready_seen = bool(
        summary.get("input_probe_ready") is True
        or ("INPUT_PROBE_READY" in console_text)
    )
    cdp_dispatched = bool(
        summary.get("input_probe_cdp_dispatched") is True
        or ("INPUT_PROBE_CDP_DISPATCHED" in console_text)
    )
    events: int | None = None
    ins = row.get("input_summary")
    if isinstance(ins, dict) and isinstance(ins.get("events"), int) and not isinstance(ins.get("events"), bool):
        events = ins["events"]
    elif isinstance(row.get("input_status"), str):
        m = re.search(r"\bevents=(\d+)\b", row["input_status"])
        if m:
            events = int(m.group(1))
    if (ready_seen and not cdp_dispatched) or events == 0:
        return {
            "input_probe_stall": True,
            "ready_seen": ready_seen,
            "cdp_dispatched": cdp_dispatched,
            "events": events,
            "message": (
                f"input-probe stall: ready_seen={ready_seen}, "
                f"cdp_dispatched={cdp_dispatched}, events={events}"
            ),
        }
    return None


def _extract_wineserver_info(summary: dict[str, object]) -> dict[str, object] | None:
    ws = summary.get("wineserver")
    info: dict[str, object] = dict(ws) if isinstance(ws, dict) else {}
    for src_key, dst_key in (
        ("wineserver_mode", "mode"),
        ("wineserverMode", "mode"),
        ("wineserver_ready", "ready"),
        ("wineserver_ready_ms", "ready_ms"),
        ("wineserver_elapsed_s", "elapsed_s"),
        ("wineserver_pid", "pid"),
        ("wineserver_reason", "reason"),
        ("wineserver_sock", "sock"),
        ("wineserver_wasm64", "wasm64"),
        ("wineserverWasm64", "wasm64"),
    ):
        if dst_key not in info and summary.get(src_key) is not None:
            info[dst_key] = summary[src_key]
    if "ready_ms" not in info and isinstance(summary.get("timing"), dict):
        t_ready_ms = summary["timing"].get("wineserver_ready_ms")
        if isinstance(t_ready_ms, (int, float)) and not isinstance(t_ready_ms, bool):
            info["ready_ms"] = int(t_ready_ms)
    if "exited" not in info:
        diag = summary.get("diag_failures")
        if isinstance(diag, list):
            for entry in diag:
                if isinstance(entry, str) and entry.startswith("DXVK_WINESERVER_EXITED"):
                    info["exited"] = entry
                    break
    return (
        info
        if any(info.get(k) is not None for k in ("mode", "ready", "ready_ms", "elapsed_s", "sock", "reason", "pid", "wasm64", "exited"))
        else None
    )


def _extract_audio_probe_info(summary: dict[str, object]) -> dict[str, object] | None:
    open_ok = False
    write_ok = False
    probe_ok = False
    whdr_done: bool | None = None
    audio_status: str | None = None
    audio_summary: dict[str, object] | None = None
    seen = False

    if isinstance(summary.get("audio_status"), str):
        audio_status = summary["audio_status"].strip()
        seen = True
    if isinstance(summary.get("audio_summary"), dict) and summary["audio_summary"]:
        audio_summary = dict(summary["audio_summary"])
        if "audio_frames" in audio_summary and "frames" not in audio_summary:
            audio_summary["frames"] = audio_summary["audio_frames"]
        seen = True
    if isinstance(summary.get("whdr_done"), bool):
        whdr_done = summary["whdr_done"]
        seen = True
    elif audio_summary is not None and isinstance(audio_summary.get("whdr_done"), bool):
        whdr_done = audio_summary["whdr_done"]

    rounds = summary.get("rounds")
    if isinstance(rounds, list):
        for r in rounds:
            if not isinstance(r, dict):
                continue
            if isinstance(r.get("audio_status"), str) and r["audio_status"].strip():
                audio_status = r["audio_status"].strip()
                seen = True
            if isinstance(r.get("whdr_done"), bool):
                whdr_done = r["whdr_done"]
                seen = True
            markers = r.get("markers")
            if isinstance(markers, list):
                for m in markers:
                    ms = str(m)
                    if ms == "AUDIO_PROBE_OPEN_OK":
                        open_ok = True
                        seen = True
                    elif ms == "AUDIO_PROBE_WRITE_OK":
                        write_ok = True
                        seen = True
                    elif ms == "AUDIO_PROBE_OK":
                        probe_ok = True
                        seen = True
                    elif (wm := _WHDR_DONE_RE.search(ms)):
                        whdr_done = wm.group(1) == "1"
                        seen = True
            console_text = r.get("console_text")
            if isinstance(console_text, str) and console_text:
                if "AUDIO_PROBE_OPEN_OK" in console_text:
                    open_ok = True
                    seen = True
                if "AUDIO_PROBE_WRITE_OK" in console_text:
                    write_ok = True
                    seen = True
                if "AUDIO_PROBE_OK" in console_text:
                    probe_ok = True
                    seen = True
                if (wm := _WHDR_DONE_RE.search(console_text)):
                    whdr_done = wm.group(1) == "1"
                    seen = True
                if audio_status is None and (am := _AUDIO_STATUS_LINE_RE.search(console_text)):
                    audio_status = am.group(1).strip()
                    seen = True

    if not seen:
        return None
    info: dict[str, object] = {
        "open_ok": open_ok,
        "write_ok": write_ok,
        "whdr_done": whdr_done,
        "probe_ok": probe_ok,
    }
    if audio_status is not None:
        info["audio_status"] = audio_status
    if audio_summary is not None:
        info["audio_summary"] = audio_summary
    return info


def extract_run_row(
    summary: dict[str, object],
    label: str,
    include_round_details: bool = False,
) -> dict[str, object]:
    rounds = summary.get("rounds")
    rounds_count = summary.get("rounds_count")
    if not isinstance(rounds_count, int) or isinstance(rounds_count, bool):
        rounds_count = len(rounds) if isinstance(rounds, list) else 0
    failures = summary.get("failures")
    failure_list = [str(f) for f in failures] if isinstance(failures, list) else []
    ok = summary.get("ok") is True
    row: dict[str, object] = {
        "run": label,
        "profile": _fmt_val(summary.get("profile")),
        "mode": _fmt_val(summary.get("mode")),
        "expect_negative": _fmt_val(summary.get("expect_negative")),
        "rounds": rounds_count,
        "app_exit": _fmt_val(summary.get("app_exit")),
        "gpu_presents": _fmt_val(summary.get("gpu_presents")),
        "nonBgCount": _extract_non_bg_count(summary),
        "ok": ok,
        "failures": failure_list,
    }
    if isinstance(summary.get("negative_matched"), bool):
        row["negative_matched"] = summary["negative_matched"]
    if include_round_details:
        row["round_details"] = _extract_round_details(summary)
    timing = summary.get("timing")
    if isinstance(timing, dict):
        row["timing"] = timing
    timing_delta = summary.get("timing_delta")
    if isinstance(timing_delta, dict) and (
        timing_delta.get("explorer_s_speedup") is not None or timing_delta.get("app_s_speedup") is not None
    ):
        row["timing_delta"] = dict(timing_delta)
    cc_summary = summary.get("codeCacheSummary")
    if isinstance(cc_summary, dict):
        row["codeCacheSummary"] = dict(cc_summary)
    host_mem = summary.get("host_mem") if isinstance(summary.get("host_mem"), dict) else summary.get("hostMem")
    if (not isinstance(host_mem, dict) or not host_mem) and isinstance(rounds, list):
        r_rss: list[float] = []
        r_swap: list[float] = []
        r_avail: list[float] = []
        for r in rounds:
            if not isinstance(r, dict):
                continue
            r_hm = r.get("host_mem") if isinstance(r.get("host_mem"), dict) else r.get("hostMem")
            if not isinstance(r_hm, dict):
                continue
            rss_v = r_hm.get("peak_chrome_rss_mib", r_hm.get("chrome_rss_mib"))
            if isinstance(rss_v, (int, float)) and not isinstance(rss_v, bool):
                r_rss.append(float(rss_v))
            swap_v = r_hm.get("peak_swap_used_mib", r_hm.get("swap_used_mib"))
            if isinstance(swap_v, (int, float)) and not isinstance(swap_v, bool):
                r_swap.append(float(swap_v))
            avail_v = r_hm.get("min_mem_available_mib", r_hm.get("mem_available_mib"))
            if isinstance(avail_v, (int, float)) and not isinstance(avail_v, bool):
                r_avail.append(float(avail_v))
        agg_hm: dict[str, object] = {}
        if r_rss:
            agg_hm["peak_chrome_rss_mib"] = max(r_rss)
            if len(r_rss) >= 2:
                agg_hm["chrome_rss_mib_delta"] = round(r_rss[-1] - r_rss[0], 1)
        if r_swap:
            agg_hm["peak_swap_used_mib"] = max(r_swap)
            if len(r_swap) >= 2:
                agg_hm["swap_used_mib_delta"] = round(r_swap[-1] - r_swap[0], 1)
        if r_avail:
            agg_hm["min_mem_available_mib"] = min(r_avail)
        if agg_hm:
            host_mem = agg_hm
    if isinstance(host_mem, dict) and host_mem:
        row["host_mem"] = dict(host_mem)
        rss_peak = host_mem.get("peak_chrome_rss_mib")
        if isinstance(rss_peak, (int, float)) and not isinstance(rss_peak, bool):
            row["peak_chrome_rss_mib"] = float(rss_peak)
        hm_after = host_mem.get("after") if isinstance(host_mem.get("after"), dict) else {}
        hm_samples = host_mem.get("samples") if isinstance(host_mem.get("samples"), list) else []
        r2_rss = hm_after.get("chrome_rss_mib")
        if r2_rss is None and hm_samples and isinstance(hm_samples[-1], dict):
            r2_rss = hm_samples[-1].get("chrome_rss_mib")
        if r2_rss is None and isinstance(rounds, list) and len(rounds) >= 2 and isinstance(rounds[-1], dict):
            r2_hm = rounds[-1].get("host_mem") if isinstance(rounds[-1].get("host_mem"), dict) else rounds[-1].get("hostMem")
            if isinstance(r2_hm, dict):
                r2_rss = r2_hm.get("chrome_rss_mib", r2_hm.get("peak_chrome_rss_mib"))
        if isinstance(r2_rss, (int, float)) and not isinstance(r2_rss, bool):
            row["r2_chrome_rss_mib"] = float(r2_rss)
        swap_delta = host_mem.get("swap_used_mib_delta")
        if isinstance(swap_delta, (int, float)) and not isinstance(swap_delta, bool):
            row["swap_used_mib_delta"] = float(swap_delta)
    cc_stats = summary.get("codeCacheStats") if summary.get("codeCacheStats") is not None else summary.get("code_cache_stats")
    if not isinstance(cc_stats, dict) and isinstance(rounds, list):
        for r in reversed(rounds):
            if isinstance(r, dict):
                r_cc = r.get("codeCacheStats") if r.get("codeCacheStats") is not None else r.get("code_cache_stats")
                if isinstance(r_cc, dict):
                    cc_stats = r_cc
                    break
    if isinstance(cc_stats, dict):
        row["codeCacheStats"] = cc_stats
    cc_by_round = _extract_code_cache_by_round(summary)
    if cc_by_round is not None:
        row["code_cache_by_round"] = cc_by_round
    cc_peaks = _extract_code_cache_peaks(summary, cc_stats, cc_summary)
    row.update(cc_peaks)
    hh_stats = (
        summary.get("hostHydrateStats")
        if isinstance(summary.get("hostHydrateStats"), dict)
        else summary.get("codeCacheHostHydrateStats")
    )
    if not isinstance(hh_stats, dict) and isinstance(cc_summary, dict) and isinstance(cc_summary.get("hostHydrateStats"), dict):
        hh_stats = cc_summary["hostHydrateStats"]
    if not isinstance(hh_stats, dict) and isinstance(cc_by_round, dict):
        for r_val in cc_by_round.values():
            if isinstance(r_val, dict) and isinstance(r_val.get("hostHydrateStats"), dict):
                hh_stats = r_val["hostHydrateStats"]
    if not isinstance(hh_stats, dict) and isinstance(cc_stats, list):
        for item in reversed(cc_stats):
            if isinstance(item, dict) and isinstance(item.get("hostHydrateStats"), dict):
                hh_stats = item["hostHydrateStats"]
                break
    if not isinstance(hh_stats, dict) and isinstance(rounds, list):
        for r in reversed(rounds):
            if isinstance(r, dict):
                r_hh = r.get("hostHydrateStats") if isinstance(r.get("hostHydrateStats"), dict) else r.get("codeCacheHostHydrateStats")
                if isinstance(r_hh, dict):
                    hh_stats = r_hh
                    break
                r_cc = r.get("codeCacheStats") if isinstance(r.get("codeCacheStats"), list) else r.get("code_cache_stats")
                if isinstance(r_cc, list):
                    for item in reversed(r_cc):
                        if isinstance(item, dict) and isinstance(item.get("hostHydrateStats"), dict):
                            hh_stats = item["hostHydrateStats"]
                            break
                    if isinstance(hh_stats, dict):
                        break
    if isinstance(hh_stats, dict) and hh_stats:
        row["hostHydrateStats"] = dict(hh_stats)
        for hh_src, row_dst in (
            ("idbReads", "host_hydrate_idb_reads"),
            ("sharedHits", "host_hydrate_shared_hits"),
            ("ttlEvictions", "host_hydrate_ttl_evictions"),
            ("packedRebuilds", "host_hydrate_packed_rebuilds"),
            ("compiledModuleShares", "host_hydrate_compiled_module_shares"),
            ("compiledModuleFallbacks", "host_hydrate_compiled_module_fallbacks"),
            ("precompiledModules", "host_hydrate_precompiled_modules"),
        ):
            val = hh_stats.get(hh_src)
            if isinstance(val, (int, float)) and not isinstance(val, bool):
                row[row_dst] = int(val)
        pre_ms = hh_stats.get("precompileMs")
        if isinstance(pre_ms, (int, float)) and not isinstance(pre_ms, bool):
            row["host_hydrate_precompile_ms"] = float(pre_ms)
    if "host_hydrate_packed_rebuilds" in row:
        row["packed_rebuilds"] = row["host_hydrate_packed_rebuilds"]
    elif isinstance(cc_summary, dict) and isinstance(cc_summary.get("packedRebuilds"), (int, float)) and not isinstance(cc_summary.get("packedRebuilds"), bool):
        row["packed_rebuilds"] = int(cc_summary["packedRebuilds"])
    if "host_hydrate_compiled_module_shares" in row:
        row["compiled_module_shares"] = row["host_hydrate_compiled_module_shares"]
    elif isinstance(cc_summary, dict) and isinstance(cc_summary.get("compiledModuleShares"), (int, float)) and not isinstance(cc_summary.get("compiledModuleShares"), bool):
        row["compiled_module_shares"] = int(cc_summary["compiledModuleShares"])
    cc_warn = _detect_warm_cache_hydration_timeout(summary)
    if cc_warn is not None:
        row["code_cache_warning"] = cc_warn
    ws_info = _extract_wineserver_info(summary)
    if ws_info is not None:
        row["wineserver"] = ws_info
        if isinstance(ws_info.get("ready_ms"), (int, float)) and not isinstance(ws_info.get("ready_ms"), bool):
            row["wineserver_ready_ms"] = int(ws_info["ready_ms"])
    es_raw = summary.get("explorer_stages")
    if isinstance(es_raw, dict) and es_raw:
        row["explorer_stages"] = dict(es_raw)
        es_r1 = es_raw.get("round1") if isinstance(es_raw.get("round1"), dict) else (
            es_raw.get("1") if isinstance(es_raw.get("1"), dict) else es_raw
        )
        if isinstance(es_r1, dict):
            es_iv: dict[str, int] = {}
            for a, b, dst_k in (
                ("launch", "first_trace", "launch_to_first_trace_ms"),
                ("desktop_create", "display_settings", "desktop_to_display_ms"),
                ("desktop_create", "ready", "desktop_to_ready_ms"),
            ):
                va, vb = es_r1.get(a), es_r1.get(b)
                if (
                    isinstance(va, (int, float))
                    and not isinstance(va, bool)
                    and isinstance(vb, (int, float))
                    and not isinstance(vb, bool)
                    and int(vb) >= int(va)
                ):
                    es_iv[dst_k] = int(vb) - int(va)
            if es_iv:
                row["explorer_stage_intervals"] = es_iv
    audio_info = _extract_audio_probe_info(summary)
    if audio_info is not None:
        row["audio_probe"] = audio_info
        if audio_info.get("whdr_done") is not None:
            row["whdr_done"] = audio_info["whdr_done"]
        aud_sum = audio_info.get("audio_summary")
        if isinstance(aud_sum, dict):
            aud_frames = aud_sum.get("frames", aud_sum.get("audio_frames"))
            if isinstance(aud_frames, (int, float)) and not isinstance(aud_frames, bool):
                row["audio_frames"] = int(aud_frames)
            aud_wait = aud_sum.get("wait_ms")
            if isinstance(aud_wait, (int, float)) and not isinstance(aud_wait, bool):
                row["audio_wait_ms"] = int(aud_wait) if isinstance(aud_wait, int) else float(aud_wait)
    sp = summary.get("startup_split") if isinstance(summary.get("startup_split"), dict) else summary.get("startupSplit")
    if not isinstance(sp, dict) and isinstance(rounds, list):
        for r in reversed(rounds):
            if isinstance(r, dict):
                cand_sp = r.get("startup_split") if isinstance(r.get("startup_split"), dict) else r.get("startupSplit")
                if isinstance(cand_sp, dict) and cand_sp:
                    sp = cand_sp
                    break
    if isinstance(sp, dict) and sp:
        sp_copy = dict(sp)
        noop_v = sp_copy.get("noop_ms")
        win_v = sp_copy.get("win_ms")
        if (
            sp_copy.get("win_overhead_ms") is None
            and isinstance(noop_v, (int, float))
            and not isinstance(noop_v, bool)
            and isinstance(win_v, (int, float))
            and not isinstance(win_v, bool)
        ):
            sp_copy["win_overhead_ms"] = win_v - noop_v
        row["startup_split"] = sp_copy
    sds = summary.get("syscall_dense_summary")
    if not isinstance(sds, dict) and isinstance(summary.get("sample"), dict):
        sds = summary["sample"].get("syscall_dense_summary")
    if isinstance(sds, dict) and sds:
        row["syscall_dense_summary"] = dict(sds)
    wow64_probe = summary.get("wow64_probe")
    if isinstance(wow64_probe, dict) and wow64_probe:
        row["wow64_probe"] = dict(wow64_probe)
    wow64_mode = summary.get("wow64_mode") or summary.get("wow64Mode")
    if (not isinstance(wow64_mode, str) or not wow64_mode.strip()) and isinstance(wow64_probe, dict):
        wow64_mode = wow64_probe.get("mode")
    if isinstance(wow64_mode, str) and wow64_mode.strip():
        row["wow64_mode"] = wow64_mode.strip()
    if summary.get("bc3") is True:
        row["bc3"] = True
    if summary.get("bcn") is True:
        row["bcn"] = True
    if summary.get("dynamicVb") is True or summary.get("dynamic_vb") is True:
        row["dynamicVb"] = True
    if summary.get("input_probe_external") is True:
        row["input_probe_external"] = True
    ip_obj = summary.get("input_probe") if isinstance(summary.get("input_probe"), dict) else summary.get("inputProbe")
    if not isinstance(ip_obj, dict) and isinstance(rounds, list):
        for r in reversed(rounds):
            if isinstance(r, dict):
                cand_ip = r.get("input_probe") if isinstance(r.get("input_probe"), dict) else r.get("inputProbe")
                if isinstance(cand_ip, dict) and cand_ip:
                    ip_obj = cand_ip
                    break
    input_status = summary.get("input_status")
    if (not isinstance(input_status, str) or not input_status.strip()) and isinstance(rounds, list):
        for r in reversed(rounds):
            if isinstance(r, dict) and isinstance(r.get("input_status"), str) and r["input_status"].strip():
                input_status = r["input_status"]
                break
    if (not isinstance(input_status, str) or not input_status.strip()) and isinstance(ip_obj, dict):
        cand_status = ip_obj.get("status")
        if isinstance(cand_status, str) and cand_status.strip():
            input_status = cand_status
    input_summary = summary.get("input_summary")
    if not isinstance(input_summary, dict) and isinstance(rounds, list):
        for r in reversed(rounds):
            if isinstance(r, dict) and isinstance(r.get("input_summary"), dict) and r["input_summary"]:
                input_summary = r["input_summary"]
                break
    if not isinstance(input_summary, dict) and isinstance(ip_obj, dict) and ip_obj:
        input_summary = {k: v for k, v in ip_obj.items() if k in ("events", "state", "rings", "keys", "mouse")}
    if isinstance(input_status, str) and input_status.strip():
        row["input_status"] = input_status.strip()
    if isinstance(input_summary, dict) and input_summary:
        row["input_summary"] = dict(input_summary)
    if (
        isinstance(ip_obj, dict)
        or "input_status" in row
        or "input_summary" in row
        or row.get("input_probe_external") is True
    ):
        ip_out: dict[str, object] = {}
        eff_status = row.get("input_status") or (
            row["input_summary"].get("state") if isinstance(row.get("input_summary"), dict) else None
        )
        if isinstance(eff_status, str) and eff_status.strip():
            ip_out["status"] = eff_status.strip()
        if isinstance(row.get("input_summary"), dict) and row["input_summary"].get("events") is not None:
            ip_out["events"] = row["input_summary"]["events"]
        elif isinstance(ip_obj, dict) and ip_obj.get("events") is not None:
            ip_out["events"] = ip_obj["events"]
        if isinstance(ip_obj, dict) and ip_obj.get("probe_ok") is not None:
            ip_out["probe_ok"] = ip_obj["probe_ok"]
        if row.get("input_probe_external") is True:
            ip_out["external"] = True
        if ip_out:
            row["input_probe"] = ip_out
    ip_warn = _detect_input_probe_warning(summary, row)
    if ip_warn is not None:
        row["input_probe_warning"] = ip_warn
    wasm_traps = _extract_wasm_traps(summary)
    if wasm_traps:
        row["wasm_traps"] = wasm_traps
    x_errors = _extract_x_errors(summary)
    if x_errors:
        row["x_errors"] = x_errors
        first = x_errors[0]
        row["x_error_warning"] = {
            "x_error": True,
            "count": len(x_errors),
            "bad_window": any("BadWindow" in str(e.get("error") or "") for e in x_errors),
            "message": (
                f"X Error detected: count={len(x_errors)}, "
                f"first={first.get('error')} "
                f"(opcode={first.get('major_opcode')}, resource={first.get('resource_id')})"
            ),
        }
    jit_traps = _extract_jit_traps(summary)
    if jit_traps:
        row["jit_traps"] = jit_traps
        first_jt = jit_traps[0]
        row["jit_trap_warning"] = {
            "jit_trap": True,
            "count": len(jit_traps),
            "message": (
                f"JIT trap detected: count={len(jit_traps)}, "
                f"firstSlot={first_jt.get('first_slot')}, ord={first_jt.get('ord')}, "
                f"frame={first_jt.get('frame')}, err={first_jt.get('err')}"
            ),
        }
    wine_errors = _extract_wine_errors(summary)
    if wine_errors:
        row["wine_errors"] = wine_errors
        row["wine_error_count"] = len(wine_errors)
        row["first_wine_error"] = wine_errors[0]
    wasm_errors = _extract_wasm_errors(summary)
    if wasm_errors:
        row["wasm_errors"] = wasm_errors
        row["wasm_error_count"] = len(wasm_errors)
        row["first_wasm_error"] = wasm_errors[0]
    return row


SORT_CHOICES = ("input", "run", "profile", "rounds", "gpu_presents", "ok")


def _int_or_neg1(val: object) -> int:
    if isinstance(val, int) and not isinstance(val, bool):
        return val
    if isinstance(val, str):
        try:
            return int(val)
        except ValueError:
            return -1
    return -1


def sort_rows(rows: list[dict[str, object]], sort_by: str) -> list[dict[str, object]]:
    if sort_by == "input":
        return list(rows)
    if sort_by == "run":
        return sorted(rows, key=lambda r: str(r.get("run", "")))
    if sort_by == "profile":
        return sorted(rows, key=lambda r: (str(r.get("profile", "")), str(r.get("run", ""))))
    if sort_by == "rounds":
        return sorted(rows, key=lambda r: (-_int_or_neg1(r.get("rounds")), str(r.get("run", ""))))
    if sort_by == "gpu_presents":
        return sorted(rows, key=lambda r: (-_int_or_neg1(r.get("gpu_presents")), str(r.get("run", ""))))
    if sort_by == "ok":
        return sorted(rows, key=lambda r: (bool(r.get("ok")), str(r.get("run", ""))))
    raise ValueError(f"unsupported sort_by: {sort_by!r}")


CATEGORY_PROFILES: tuple[tuple[str, set[str]], ...] = (
    ("D3D9 3D", {"d3d9-triangle", "d3d9-cube"}),
    ("D3D11 3D", {"d3d11-probe", "d3d11-triangle", "d3d11-cube", "d3d11-scene"}),
    ("WoW64 / Input / Audio", {"wow64-probe", "input-probe", "audio-probe"}),
    ("Startup Split", {"startup-split"}),
)


def _build_profile_badges(rows: list[dict[str, object]]) -> list[dict[str, object]]:
    by_profile: dict[str, list[dict[str, object]]] = {}
    for r in rows:
        prof = str(r.get("profile") or "-")
        if prof == "-":
            continue
        by_profile.setdefault(prof, []).append(r)
    badges: list[dict[str, object]] = []
    for prof in sorted(by_profile):
        p_rows = by_profile[prof]
        total = len(p_rows)
        passed = sum(1 for r in p_rows if r.get("ok") is True)
        failed = total - passed
        status = "PASS" if failed == 0 else ("FAIL" if passed == 0 else "PARTIAL")
        latest = p_rows[-1]
        details: list[str] = []
        if prof in ("d3d11-scene", "d3d11-cube", "d3d11-triangle", "d3d9-cube", "d3d9-triangle"):
            gp = latest.get("gpu_presents")
            if gp not in (None, "-"):
                details.append(f"presents={gp}")
            nb = latest.get("nonBgCount")
            if nb not in (None, "-"):
                details.append(f"nonBg={nb}")
            if latest.get("bc3") is True:
                details.append("bc3")
            elif latest.get("bcn") is True:
                details.append("bcn")
            if latest.get("dynamicVb") is True:
                details.append("dynamicVb")
            td = latest.get("timing_delta")
            if isinstance(td, dict) and isinstance(td.get("app_s_speedup"), (int, float)) and not isinstance(td.get("app_s_speedup"), bool):
                details.append(f"r2={float(td['app_s_speedup']):.2f}x")
        elif prof == "audio-probe":
            ap_cell = _format_audio_probe_cell(latest.get("audio_probe"))
            if ap_cell != "-":
                details.append(ap_cell)
        elif prof == "input-probe":
            ins = latest.get("input_summary")
            if isinstance(ins, dict) and "events" in ins:
                details.append(f"events={ins['events']}")
            elif isinstance(latest.get("input_status"), str) and latest["input_status"]:
                details.append(latest["input_status"])
            if latest.get("input_probe_external") is True:
                details.append("ext")
        elif prof == "wow64-probe":
            wm = latest.get("wow64_mode")
            if isinstance(wm, str) and wm:
                details.append(f"mode={wm}")
            wp = latest.get("wow64_probe")
            if isinstance(wp, dict) and isinstance(wp.get("compile_fail_count"), int) and wp["compile_fail_count"] > 0:
                details.append(f"cf={wp['compile_fail_count']}")
        elif prof == "startup-split":
            sp_cell = _format_startup_split_cell(latest.get("startup_split"))
            if sp_cell != "-":
                details.append(sp_cell)
        badge = f"{prof}:{status}" + (f"({','.join(details)})" if details else "")
        badges.append(
            {
                "profile": prof,
                "passed": passed,
                "total": total,
                "failed": failed,
                "status": status,
                "badge": badge,
            }
        )
    return badges


def _build_category_entry(cat_name: str, cat_rows: list[dict[str, object]]) -> dict[str, object]:
    total = len(cat_rows)
    passed = sum(1 for r in cat_rows if r.get("ok") is True)
    failed = total - passed
    pass_rate = round((passed / total) * 100.0, 1) if total > 0 else None
    return {
        "category": cat_name,
        "total": total,
        "passed": passed,
        "failed": failed,
        "pass_rate": pass_rate,
        "profiles": sorted({str(r.get("profile")) for r in cat_rows if r.get("profile")}),
        "profile_badges": [b["badge"] for b in _build_profile_badges(cat_rows)],
    }


def summarize_categories(rows: list[dict[str, object]]) -> list[dict[str, object]]:
    boot_rows = [
        r
        for r in rows
        if isinstance(r.get("timing"), dict)
        or isinstance(r.get("wineserver"), dict)
        or isinstance(r.get("codeCacheStats"), dict)
    ]
    categories: list[dict[str, object]] = [
        _build_category_entry("Boot / Wineserver / CodeCache", boot_rows),
    ]
    for cat_name, prof_set in CATEGORY_PROFILES:
        cat_rows = [r for r in rows if r.get("profile") in prof_set]
        categories.append(_build_category_entry(cat_name, cat_rows))
    return categories


def summarize_runs(
    entries: list[tuple[str, dict[str, object]]],
    include_round_details: bool = False,
    sort_by: str = "input",
) -> dict[str, object]:
    rows = sort_rows(
        [extract_run_row(summary, label, include_round_details=include_round_details) for label, summary in entries],
        sort_by,
    )
    passed = sum(1 for row in rows if row["ok"])
    total = len(rows)
    warnings: list[str] = []
    for row in rows:
        for wk in ("code_cache_warning", "input_probe_warning", "x_error_warning", "jit_trap_warning"):
            w = row.get(wk)
            if isinstance(w, dict) and w.get("message"):
                warnings.append(f"{row['run']}: {w['message']}")
    out: dict[str, object] = {
        "total": total,
        "passed": passed,
        "failed": total - passed,
        "all_ok": total > 0 and passed == total,
        "rows": rows,
        "category_dashboard": summarize_categories(rows),
        "profile_badges": _build_profile_badges(rows),
    }
    if warnings:
        out["warnings"] = warnings
    return out


def _format_timing_cell(timing: object) -> str:
    if not isinstance(timing, dict):
        return "-"
    try:
        xw = float(timing["xwayland_s"])
        exp = float(timing["explorer_s"])
        app = float(timing["app_s"])
    except (KeyError, TypeError, ValueError):
        return "-"
    return f"{xw:.2f}/{exp:.2f}/{app:.2f}"


def _format_code_cache_cell(cc: object) -> str:
    if not isinstance(cc, dict):
        return "-"
    parts = [
        str(cc[k]) if cc.get(k) is not None else "-"
        for k in ("hits", "misses", "stores", "entries")
    ]
    return "/".join(parts)


def _format_wineserver_cell(ws: object) -> str:
    if not isinstance(ws, dict):
        return "-"
    mode = ws.get("mode")
    ready = ws.get("ready")
    elapsed = ws.get("elapsed_s")
    elapsed_str: str | None = None
    if isinstance(elapsed, (int, float)) and not isinstance(elapsed, bool):
        elapsed_str = f"{float(elapsed):.2f}s"
    prefix = (
        str(mode)
        if mode is not None
        else (
            "wasm64"
            if ws.get("wasm64") is True
            else ("ready" if ready is True else ("fail" if ready is False else None))
        )
    )
    if prefix is not None and elapsed_str is not None:
        base = f"{prefix}/{elapsed_str}"
    elif prefix is not None and ws.get("exited") is not None:
        base = f"{prefix}/exited"
    elif prefix is not None:
        base = prefix
    elif elapsed_str is not None:
        base = elapsed_str
    else:
        base = "-"
    ready_ms = ws.get("ready_ms")
    if isinstance(ready_ms, (int, float)) and not isinstance(ready_ms, bool):
        return f"{int(ready_ms)}ms" if base == "-" else f"{base}/{int(ready_ms)}ms"
    return base


def _format_timing_delta_cell(td: object) -> str:
    if not isinstance(td, dict):
        return "-"
    exp_sp = td.get("explorer_s_speedup")
    app_sp = td.get("app_s_speedup")
    if exp_sp is None and app_sp is None:
        return "-"
    exp_str = f"{float(exp_sp):.2f}x" if isinstance(exp_sp, (int, float)) and not isinstance(exp_sp, bool) else "-"
    app_str = f"{float(app_sp):.2f}x" if isinstance(app_sp, (int, float)) and not isinstance(app_sp, bool) else "-"
    return f"{exp_str}/{app_str}"


def _format_lazy_mat_cell(cc_sum: object) -> str:
    if not isinstance(cc_sum, dict) or cc_sum.get("lazyMaterializations") is None:
        return "-"
    lm = cc_sum["lazyMaterializations"]
    ms = cc_sum.get("lazyMaterializeMs")
    if isinstance(ms, (int, float)) and not isinstance(ms, bool):
        return f"{lm} ({float(ms):.0f}ms)"
    return str(lm)


def _format_bytes_saved(val: object) -> str:
    if not isinstance(val, (int, float)) or isinstance(val, bool):
        return "-"
    b = float(val)
    if b >= 1024.0 * 1024.0:
        return f"{b / (1024.0 * 1024.0):.1f} MiB"
    if b >= 1024.0:
        return f"{b / 1024.0:.1f} KiB"
    return f"{int(b)} B"


def _format_warm_cache_cell(row: dict[str, object]) -> str:
    cc_sum = row.get("codeCacheSummary") if isinstance(row.get("codeCacheSummary"), dict) else {}
    cc_stats = row.get("codeCacheStats") if isinstance(row.get("codeCacheStats"), dict) else {}
    hyd = cc_sum.get("hydratedEntries", cc_stats.get("hydratedEntries"))
    saved = cc_sum.get("bytesSaved", cc_stats.get("bytesSaved"))
    if hyd is None and saved is None:
        return "-"
    hyd_s = str(hyd) if hyd is not None else "-"
    saved_s = _format_bytes_saved(saved)
    return f"{hyd_s}/{saved_s}"


def _format_cc_peaks_cell(row: dict[str, object]) -> str:
    parts: list[str] = []
    hr = row.get("max_hit_rate")
    if isinstance(hr, (int, float)) and not isinstance(hr, bool):
        pct = hr * 100.0 if hr <= 1.0 else hr
        parts.append(f"hit={pct:.2f}%")
    lm = row.get("max_lazy_materializations")
    if isinstance(lm, int) and not isinstance(lm, bool):
        parts.append(f"lm={lm}")
    ret = row.get("retained_bytes_mib")
    if isinstance(ret, (int, float)) and not isinstance(ret, bool):
        parts.append(f"ret={ret:.2f}MiB")
    gs = row.get("gc_stats")
    if isinstance(gs, dict) and gs:
        parts.append(f"gc={gs.get('nudges', 0)}/{gs.get('uncollected', 0)}/{gs.get('idleModuleDrops', 0)}")
    smh = row.get("shared_mod_hits")
    if isinstance(smh, int) and not isinstance(smh, bool):
        parts.append(f"smh={smh}")
    return "/".join(parts) if parts else "-"


def _format_cc_by_round_cell(cc_by_round: object) -> str:
    if not isinstance(cc_by_round, dict) or not cc_by_round:
        return "-"
    r1 = cc_by_round.get("round1") if isinstance(cc_by_round.get("round1"), dict) else None
    r2 = cc_by_round.get("round2") if isinstance(cc_by_round.get("round2"), dict) else None
    if r1 and r2:
        c1 = float(r1.get("totalCompileMs") or 0.0)
        c2 = float(r2.get("totalCompileMs") or 0.0)
        h1 = int(r1.get("hits") or 0)
        h2 = int(r2.get("hits") or 0)
        l2 = int(r2.get("lazyMaterializations") or 0)
        hyd2 = int(r2.get("hydratedEntries") or 0)
        return f"{c1:.0f}->{c2:.0f}ms/{h1}->{h2}h/lm={l2}/hyd={hyd2}"
    r = r2 or r1
    if not r:
        return "-"
    return (
        f"{float(r.get('totalCompileMs') or 0.0):.0f}ms/"
        f"{int(r.get('hits') or 0)}h/"
        f"lm={int(r.get('lazyMaterializations') or 0)}/"
        f"hyd={int(r.get('hydratedEntries') or 0)}"
    )


def _format_host_mem_cell(hm: object) -> str:
    if not isinstance(hm, dict):
        return "-"
    rss = hm.get("peak_chrome_rss_mib")
    swap = hm.get("peak_swap_used_mib")
    delta = hm.get("chrome_rss_mib_delta")
    if rss is None and swap is None:
        return "-"
    rss_str = f"{float(rss):.0f}" if isinstance(rss, (int, float)) and not isinstance(rss, bool) else "-"
    if isinstance(delta, (int, float)) and not isinstance(delta, bool) and rss_str != "-":
        rss_str += f"({float(delta):+.0f})"
    swap_str = f"{float(swap):.0f}" if isinstance(swap, (int, float)) and not isinstance(swap, bool) else "-"
    swap_delta = hm.get("swap_used_mib_delta")
    if isinstance(swap_delta, (int, float)) and not isinstance(swap_delta, bool) and swap_str != "-":
        swap_str += f"({float(swap_delta):+.0f})"
    out = f"{rss_str}/{swap_str} MiB"
    hm_after = hm.get("after") if isinstance(hm.get("after"), dict) else {}
    hm_samples = hm.get("samples") if isinstance(hm.get("samples"), list) else []
    r2_rss = hm_after.get("chrome_rss_mib")
    if r2_rss is None and hm_samples and isinstance(hm_samples[-1], dict):
        r2_rss = hm_samples[-1].get("chrome_rss_mib")
    if isinstance(r2_rss, (int, float)) and not isinstance(r2_rss, bool):
        out += f" (r2={float(r2_rss):.0f})"
    return out


def _format_host_hydrate_cell(hh: object) -> str:
    if not isinstance(hh, dict) or not hh:
        return "-"
    req = hh.get("requests", "-")
    idb = hh.get("idbReads", "-")
    sh = hh.get("sharedHits", "-")
    rows = hh.get("lastRowCount", "-")
    ms = hh.get("lastHydrateMs")
    ms_str = f"{float(ms):.0f}ms" if isinstance(ms, (int, float)) and not isinstance(ms, bool) else "-"
    out = f"{req}/{idb}/{sh}/{rows}r/{ms_str}"
    ttl = hh.get("ttlEvictions")
    if isinstance(ttl, (int, float)) and not isinstance(ttl, bool):
        out += f"/ttl={int(ttl)}"
    reb = hh.get("packedRebuilds")
    if isinstance(reb, (int, float)) and not isinstance(reb, bool):
        out += f"/reb={int(reb)}"
    mod_sh = hh.get("compiledModuleShares")
    mod_fb = hh.get("compiledModuleFallbacks")
    if (isinstance(mod_sh, (int, float)) and not isinstance(mod_sh, bool)) or (
        isinstance(mod_fb, (int, float)) and not isinstance(mod_fb, bool)
    ):
        sh_v = int(mod_sh) if isinstance(mod_sh, (int, float)) and not isinstance(mod_sh, bool) else 0
        fb_v = int(mod_fb) if isinstance(mod_fb, (int, float)) and not isinstance(mod_fb, bool) else 0
        out += f"/mod={sh_v}/{fb_v}"
    pre = hh.get("precompiledModules")
    if isinstance(pre, (int, float)) and not isinstance(pre, bool):
        out += f"/pre={int(pre)}"
    pre_ms = hh.get("precompileMs")
    if isinstance(pre_ms, (int, float)) and not isinstance(pre_ms, bool):
        out += f"/preMs={float(pre_ms):.1f}"
    return out


def _format_input_probe_cell(row: dict[str, object]) -> str:
    ins = row.get("input_summary")
    if isinstance(ins, dict) and ins:
        parts: list[str] = []
        if "events" in ins:
            parts.append(f"events={ins['events']}")
        if "state" in ins:
            parts.append(f"state={ins['state']}")
        if parts:
            return "/".join(parts)
    status = row.get("input_status")
    if isinstance(status, str) and status:
        return status
    return "-"


def _format_audio_probe_cell(audio: object) -> str:
    if not isinstance(audio, dict):
        return "-"
    parts: list[str] = []
    if audio.get("open_ok"):
        parts.append("open")
    if audio.get("write_ok"):
        parts.append("write")
    if audio.get("whdr_done") is not None:
        parts.append(f"whdr={1 if audio['whdr_done'] else 0}")
    if audio.get("probe_ok"):
        parts.append("ok")
    summary_dict = audio.get("audio_summary")
    if isinstance(summary_dict, dict):
        frames_val = summary_dict.get("frames", summary_dict.get("audio_frames"))
        if frames_val is not None:
            parts.append(f"frames={frames_val}")
        elif "state" in summary_dict:
            parts.append(f"state={summary_dict['state']}")
        if summary_dict.get("wait_ms") is not None:
            parts.append(f"wait={summary_dict['wait_ms']}ms")
    elif isinstance(audio.get("audio_status"), str) and audio["audio_status"] and not parts:
        parts.append(audio["audio_status"])
    return "/".join(parts) if parts else "-"


def _format_startup_split_cell(sp: object) -> str:
    if not isinstance(sp, dict):
        return "-"
    noop_ms = sp.get("noop_ms")
    win_ms = sp.get("win_ms")
    ovh_ms = sp.get("win_overhead_ms")
    if (
        ovh_ms is None
        and isinstance(noop_ms, (int, float))
        and not isinstance(noop_ms, bool)
        and isinstance(win_ms, (int, float))
        and not isinstance(win_ms, bool)
    ):
        ovh_ms = win_ms - noop_ms
    parts: list[str] = []
    if noop_ms is not None:
        parts.append(f"noop={noop_ms}ms")
    if win_ms is not None:
        parts.append(f"win={win_ms}ms")
    if ovh_ms is not None:
        parts.append(f"ovh={ovh_ms}ms")
    if sp.get("pre_window_s") is not None:
        parts.append(f"prewin={sp['pre_window_s']}s")
    for k, lbl in (
        ("split_noop_entry_ms", "noop_ent"),
        ("split_win_pre_entry_ms", "win_pre"),
        ("split_win_createwin_ms", "cw"),
        ("split_win_first_msg_ms", "msg"),
    ):
        if sp.get(k) is not None:
            parts.append(f"{lbl}={sp[k]}ms")
    return "/".join(parts) if parts else "-"


def _format_syscall_dense_cell(sds: object) -> str:
    if not isinstance(sds, dict) or not sds:
        return "-"
    parts: list[str] = []
    if sds.get("window_count") is not None:
        parts.append(f"{sds['window_count']}w")
    if sds.get("total_sys_delta") is not None:
        parts.append(f"{sds['total_sys_delta']}sys")
    if sds.get("avg_ms_per_sys") is not None:
        parts.append(f"{sds['avg_ms_per_sys']}ms")
    return "/".join(parts) if parts else "-"


def _format_failed_error_cell(row: dict[str, object], key: str) -> str:
    errs = row.get(key)
    if not row["ok"] and isinstance(errs, list) and errs:
        first_line = " ".join(str(errs[0]).splitlines()).strip().replace("|", "\\|")
        if len(first_line) > 80:
            first_line = first_line[:77] + "..."
        return f"{len(errs)}: {first_line}"
    return "-"


def format_markdown_report(
    entries: list[tuple[str, dict[str, object]]],
    title: str = "DXVK Acceptance Summary",
    include_round_details: bool = False,
    sort_by: str = "input",
) -> str:
    agg = summarize_runs(entries, include_round_details=include_round_details, sort_by=sort_by)
    rows = agg["rows"]
    has_timing = any(isinstance(row.get("timing"), dict) for row in rows)
    has_timing_delta = any(isinstance(row.get("timing_delta"), dict) for row in rows)
    has_code_cache = any(isinstance(row.get("codeCacheStats"), dict) for row in rows)
    has_lazy_mat = any(
        isinstance(row.get("codeCacheSummary"), dict) and row["codeCacheSummary"].get("lazyMaterializations") is not None
        for row in rows
    )
    has_warm_cache = any(
        (isinstance(row.get("codeCacheSummary"), dict) and (row["codeCacheSummary"].get("hydratedEntries") is not None or row["codeCacheSummary"].get("bytesSaved") is not None))
        or (isinstance(row.get("codeCacheStats"), dict) and (row["codeCacheStats"].get("hydratedEntries") is not None or row["codeCacheStats"].get("bytesSaved") is not None))
        for row in rows
    )
    has_cc_by_round = any(
        isinstance(row.get("code_cache_by_round"), dict)
        and any(
            isinstance(rv, dict) and any(k in rv for k in ("totalCompileMs", "lazyMaterializations", "hydratedEntries"))
            for rv in row["code_cache_by_round"].values()
        )
        for row in rows
    )
    has_cc_peaks = any(
        row.get("max_hit_rate") is not None
        or row.get("retained_bytes_mib") is not None
        or row.get("shared_mod_hits") is not None
        for row in rows
    )
    has_wineserver = any(isinstance(row.get("wineserver"), dict) for row in rows)
    has_host_mem = any(isinstance(row.get("host_mem"), dict) for row in rows)
    has_host_hydrate = any(isinstance(row.get("hostHydrateStats"), dict) for row in rows)
    has_packed_rebuilds = any(row.get("packed_rebuilds") is not None for row in rows) and not has_host_hydrate
    has_explorer_stages = any(
        isinstance(row.get("explorer_stage_intervals"), dict) and row["explorer_stage_intervals"]
        for row in rows
    )
    has_audio_probe = any(isinstance(row.get("audio_probe"), dict) for row in rows)
    has_input_probe = any(
        isinstance(row.get("input_summary"), dict) or (isinstance(row.get("input_status"), str) and row["input_status"])
        for row in rows
    )
    has_startup_split = any(isinstance(row.get("startup_split"), dict) for row in rows)
    has_syscall_dense = any(isinstance(row.get("syscall_dense_summary"), dict) for row in rows)
    has_failed_wine_errors = any(not row["ok"] and row.get("wine_errors") for row in rows)
    has_failed_wasm_errors = any(not row["ok"] and row.get("wasm_errors") for row in rows)

    headers = ["run", "profile", "mode", "expect_negative", "rounds", "app_exit", "gpu_presents", "nonBgCount"]
    aligns = ["---", "---", "---", "---", "---:", "---:", "---:", "---"]
    if has_timing:
        headers.append("timing_s (xw/exp/app)")
        aligns.append("---")
    if has_timing_delta:
        headers.append("r2_speedup (exp/app)")
        aligns.append("---")
    if has_code_cache:
        headers.append("code_cache (h/m/s/e)")
        aligns.append("---")
    if has_lazy_mat:
        headers.append("lazy_mat")
        aligns.append("---:")
    if has_warm_cache:
        headers.append("warm_cache (hyd/saved)")
        aligns.append("---")
    if has_cc_by_round:
        headers.append("r1_vs_r2_cc (compile/hits/lazy/hyd)")
        aligns.append("---")
    if has_cc_peaks:
        headers.append("cc_peaks (hit/lazy/ret)")
        aligns.append("---")
    if has_wineserver:
        headers.append("wineserver")
        aligns.append("---")
    if has_host_mem:
        headers.append("host_mem (rss/swap)")
        aligns.append("---")
    if has_host_hydrate:
        headers.append("host_hydrate (req/idb/sh/rows/ms)")
        aligns.append("---")
    if has_packed_rebuilds:
        headers.append("packed_rebuilds")
        aligns.append("---:")
    if has_explorer_stages:
        headers.append("explorer_stages (l->ft/dc->ds)")
        aligns.append("---")
    if has_audio_probe:
        headers.append("audio_probe")
        aligns.append("---")
    if has_input_probe:
        headers.append("input_probe")
        aligns.append("---")
    if has_startup_split:
        headers.append("startup_split (noop/win/ovh)")
        aligns.append("---")
    if has_syscall_dense:
        headers.append("syscall_dense (win/sys/ms)")
        aligns.append("---")
    if has_failed_wine_errors:
        headers.append("wine_errors")
        aligns.append("---")
    if has_failed_wasm_errors:
        headers.append("wasm_errors")
        aligns.append("---")
    headers.append("ok")
    aligns.append("---")

    lines = [
        f"# {title}",
        "",
        "| " + " | ".join(headers) + " |",
        "| " + " | ".join(aligns) + " |",
    ]
    for row in rows:
        ok_str = "PASS" if row["ok"] else "FAIL"
        cells = [
            str(row["run"]),
            str(row["profile"]),
            str(row["mode"]),
            str(row["expect_negative"]),
            str(row["rounds"]),
            str(row["app_exit"]),
            str(row["gpu_presents"]),
            str(row["nonBgCount"]),
        ]
        if has_timing:
            cells.append(_format_timing_cell(row.get("timing")))
        if has_timing_delta:
            cells.append(_format_timing_delta_cell(row.get("timing_delta")))
        if has_code_cache:
            cells.append(_format_code_cache_cell(row.get("codeCacheStats")))
        if has_lazy_mat:
            cells.append(_format_lazy_mat_cell(row.get("codeCacheSummary")))
        if has_warm_cache:
            cells.append(_format_warm_cache_cell(row))
        if has_cc_by_round:
            cells.append(_format_cc_by_round_cell(row.get("code_cache_by_round")))
        if has_cc_peaks:
            cells.append(_format_cc_peaks_cell(row))
        if has_wineserver:
            cells.append(_format_wineserver_cell(row.get("wineserver")))
        if has_host_mem:
            cells.append(_format_host_mem_cell(row.get("host_mem")))
        if has_host_hydrate:
            cells.append(_format_host_hydrate_cell(row.get("hostHydrateStats")))
        if has_packed_rebuilds:
            reb_v = row.get("packed_rebuilds")
            cells.append(str(int(reb_v)) if isinstance(reb_v, (int, float)) and not isinstance(reb_v, bool) else "-")
        if has_explorer_stages:
            es_iv = row.get("explorer_stage_intervals")
            if isinstance(es_iv, dict) and es_iv:
                l2ft = f"{es_iv['launch_to_first_trace_ms']}ms" if "launch_to_first_trace_ms" in es_iv else "-"
                if "desktop_to_display_ms" in es_iv:
                    dc2ds = f"{es_iv['desktop_to_display_ms']}ms"
                elif "desktop_to_ready_ms" in es_iv:
                    dc2ds = f"rdy={es_iv['desktop_to_ready_ms']}ms"
                else:
                    dc2ds = "-"
                cells.append(f"{l2ft}/{dc2ds}")
            else:
                cells.append("-")
        if has_audio_probe:
            cells.append(_format_audio_probe_cell(row.get("audio_probe")))
        if has_input_probe:
            cells.append(_format_input_probe_cell(row))
        if has_startup_split:
            cells.append(_format_startup_split_cell(row.get("startup_split")))
        if has_syscall_dense:
            cells.append(_format_syscall_dense_cell(row.get("syscall_dense_summary")))
        if has_failed_wine_errors:
            cells.append(_format_failed_error_cell(row, "wine_errors"))
        if has_failed_wasm_errors:
            cells.append(_format_failed_error_cell(row, "wasm_errors"))
        cells.append(ok_str)
        lines.append("| " + " | ".join(cells) + " |")
    lines.extend(["", f"**Total:** {agg['passed']}/{agg['total']} passed ({agg['failed']} failed)"])
    if include_round_details:
        detail_rows = [(row["run"], d) for row in rows for d in (row.get("round_details") or [])]
        if detail_rows:
            has_cube_colors = any(
                d.get("colorsOk") in ("PASS", "FAIL") or isinstance(d.get("presentColors"), list)
                for _, d in detail_rows
            )
            has_round_cc = any(isinstance(d.get("codeCacheStats"), dict) for _, d in detail_rows)
            d_headers = ["run", "round", "gpu_presents", "app_exit", "nonBgCount", "nonBgBBox", "pixel_ok"]
            d_aligns = ["---", "---:", "---:", "---:", "---:", "---", "---"]
            if has_cube_colors:
                d_headers.append("colors")
                d_aligns.append("---")
            if has_round_cc:
                d_headers.append("code_cache (h/m/s/e)")
                d_aligns.append("---")
            lines.extend(
                [
                    "",
                    "## Per-Round Details",
                    "",
                    "| " + " | ".join(d_headers) + " |",
                    "| " + " | ".join(d_aligns) + " |",
                ]
            )
            for run_label, d in detail_rows:
                d_cells = [
                    str(run_label),
                    str(d["round"]),
                    str(d["gpu_presents"]),
                    str(d["app_exit"]),
                    str(d["nonBgCount"]),
                    str(d["nonBgBBox"]),
                    str(d["pixel_ok"]),
                ]
                if has_cube_colors:
                    c_ok = d.get("colorsOk", "-")
                    c_list = d.get("presentColors")
                    if isinstance(c_list, list):
                        c_str = f"{c_ok}({','.join(c_list)})" if c_ok in ("PASS", "FAIL") else ",".join(c_list)
                    else:
                        c_str = str(c_ok)
                    d_cells.append(c_str)
                if has_round_cc:
                    d_cells.append(_format_code_cache_cell(d.get("codeCacheStats")))
                lines.append("| " + " | ".join(d_cells) + " |")
    failed_rows = [row for row in rows if not row["ok"] and (row["failures"] or row.get("wasm_traps") or row.get("x_errors") or row.get("jit_traps") or row.get("wine_errors") or row.get("wasm_errors"))]
    if failed_rows:
        lines.extend(["", "## Failures"])
        for row in failed_rows:
            cleaned = []
            for f in row["failures"]:
                one_line = " ".join(str(f).splitlines()).strip()
                if len(one_line) > 240:
                    one_line = one_line[:237] + "..."
                cleaned.append(one_line)
            if cleaned:
                lines.append(f"- `{row['run']}`: {'; '.join(cleaned)}")
            else:
                lines.append(f"- `{row['run']}`: failed")
            for trap in row.get("wasm_traps") or []:
                lines.append(f"  - wasm_trap: `{trap}`")
            for xe in row.get("x_errors") or []:
                lines.append(
                    f"  - x_error: `{xe.get('error')}` (opcode=`{xe.get('major_opcode')}`, resource=`{xe.get('resource_id')}`)"
                )
            for jt in row.get("jit_traps") or []:
                lines.append(f"  - jit_trap: `{jt.get('raw')}`")
            if row.get("wine_errors"):
                lines.append(
                    f"  - wine_errors ({row.get('wine_error_count', len(row['wine_errors']))}): first=`{row.get('first_wine_error', row['wine_errors'][0])}`"
                )
            if row.get("wasm_errors"):
                lines.append(
                    f"  - wasm_errors ({row.get('wasm_error_count', len(row['wasm_errors']))}): first=`{row.get('first_wasm_error', row['wasm_errors'][0])}`"
                )
    warn_items: list[tuple[str, str]] = []
    for row in rows:
        for wk in ("code_cache_warning", "input_probe_warning", "x_error_warning", "jit_trap_warning"):
            w = row.get(wk)
            if isinstance(w, dict) and w.get("message"):
                warn_items.append((str(row["run"]), str(w["message"])))
    if warn_items:
        lines.extend(["", "## Warnings"])
        for run_name, msg in warn_items:
            lines.append(f"- `{run_name}`: {msg}")
    dashboard = agg.get("category_dashboard") or []
    if dashboard:
        lines.extend(
            [
                "",
                "## Category Dashboard",
                "",
                "| category | passed | total | failed | pass_rate | profiles |",
                "| --- | ---: | ---: | ---: | ---: | --- |",
            ]
        )
        for cat in dashboard:
            profs = ", ".join(cat["profiles"]) if cat["profiles"] else "-"
            rate_val = cat.get("pass_rate")
            rate_str = f"{float(rate_val):.1f}%" if isinstance(rate_val, (int, float)) else "-"
            lines.append(
                f"| {cat['category']} | {cat['passed']} | {cat['total']} | {cat['failed']} | {rate_str} | {profs} |"
            )
    badges = agg.get("profile_badges") or []
    if badges:
        lines.extend(
            [
                "",
                "### Profile Badges",
                "- " + " | ".join(f"`{b['badge']}`" for b in badges),
            ]
        )
    return "\n".join(lines) + "\n"


def parse_summary_from_log_text(text: str, source: str | Path = "<log>") -> dict[str, object]:
    marker = "ACCEPTANCE_SUMMARY:"
    last_payload: str | None = None
    for line in text.splitlines():
        idx = line.find(marker)
        if idx != -1:
            last_payload = line[idx + len(marker) :].strip()
    if last_payload is None:
        raise ValueError(f"{source}: no ACCEPTANCE_SUMMARY: line found")
    raw = json.loads(last_payload)
    if not isinstance(raw, dict):
        raise ValueError(f"{source}: ACCEPTANCE_SUMMARY payload must be a JSON object")
    return raw


def load_summary_entry(spec: str) -> tuple[str, dict[str, object]]:
    if "=" in spec:
        label, path_str = spec.split("=", 1)
        path = Path(path_str)
    else:
        path = Path(spec)
        label = path.stem
    text = path.read_text(encoding="utf-8", errors="replace")
    if path.suffix.lower() == ".log":
        return label, parse_summary_from_log_text(text, path)
    try:
        raw = json.loads(text)
    except json.JSONDecodeError:
        if "ACCEPTANCE_SUMMARY:" in text:
            return label, parse_summary_from_log_text(text, path)
        raise
    if not isinstance(raw, dict):
        raise ValueError(f"{path}: expected JSON object")
    return label, raw


def expand_log_globs(patterns: list[str]) -> list[str]:
    matched: list[str] = []
    seen: set[str] = set()
    for pattern in patterns:
        hits = sorted(hit for hit in glob.glob(pattern, recursive=True) if Path(hit).is_file())
        if not hits:
            raise ValueError(f"--log-glob matched no files: {pattern}")
        for hit in hits:
            if hit not in seen:
                seen.add(hit)
                matched.append(hit)
    return matched


def parse_expected_profile_rounds(specs: list[str]) -> dict[tuple[str, str], int]:
    expected: dict[tuple[str, str], int] = {}
    for spec in specs:
        if "=" not in spec:
            raise ValueError(f"--expect-profile-rounds must be <profile>[:<expect_negative>]=<rounds>, got {spec!r}")
        lhs, raw_rounds = spec.split("=", 1)
        lhs = lhs.strip()
        if ":" in lhs:
            profile, expect_neg = (part.strip() for part in lhs.split(":", 1))
            if not expect_neg:
                expect_neg = "-"
        else:
            profile, expect_neg = lhs, "-"
        if not profile:
            raise ValueError(f"--expect-profile-rounds missing profile name in {spec!r}")
        try:
            rounds_n = int(raw_rounds)
        except ValueError as exc:
            raise ValueError(f"--expect-profile-rounds invalid integer in {spec!r}") from exc
        if rounds_n < 1:
            raise ValueError(f"--expect-profile-rounds rounds must be >= 1, got {spec!r}")
        expected[(profile, expect_neg)] = rounds_n
    return expected


def _format_expectation_label(key: tuple[str, str]) -> str:
    profile, expect_neg = key
    return profile if expect_neg == "-" else f"{profile}:{expect_neg}"


def check_profile_rounds(rows: list[dict[str, object]], expected: dict[tuple[str, str], int]) -> list[str]:
    failures: list[str] = []
    for key, min_rounds in expected.items():
        profile, expect_neg = key
        label = _format_expectation_label(key)
        matching = [
            row
            for row in rows
            if row.get("profile") == profile and (row.get("expect_negative") or "-") == expect_neg
        ]
        if not matching:
            failures.append(f"missing expected profile {label} (rounds >= {min_rounds})")
            continue
        if not any(isinstance(row.get("rounds"), int) and row["rounds"] >= min_rounds and row.get("ok") is True for row in matching):
            best = max((row["rounds"] for row in matching if isinstance(row.get("rounds"), int)), default=0)
            failures.append(f"profile {label}: no passing run with rounds >= {min_rounds} (best rounds={best})")
    return failures


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "inputs",
        nargs="*",
        help="Paths to --json-out summary JSON or .log files (optionally prefixed with label=path)",
    )
    parser.add_argument(
        "--log-glob",
        "--glob",
        action="append",
        default=[],
        help="Glob pattern(s) for saved .log or .json files containing acceptance summaries",
    )
    parser.add_argument(
        "--summary-dir",
        action="append",
        type=Path,
        default=[],
        help="Directory to scan for *.json acceptance summaries (keeps latest per profile/expect_negative)",
    )
    parser.add_argument("--title", default="DXVK Acceptance Summary", help="Markdown report heading")
    parser.add_argument("--out", type=Path, help="Optional path to write the rendered report")
    parser.add_argument(
        "--out-json",
        type=Path,
        help="Optional path to write the aggregated JSON report (even when stdout is Markdown)",
    )
    parser.add_argument(
        "--markdown-out",
        type=Path,
        help="Optional path to write the Markdown summary table and expectation status (even when --json is set)",
    )
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit aggregated JSON instead of Markdown")
    parser.add_argument(
        "--include-round-details",
        action="store_true",
        help="Include per-round gpu_presents, app_exit, nonBgCount, nonBgBBox, and pixel_ok details",
    )
    parser.add_argument(
        "--expect-profile-rounds",
        action="append",
        default=[],
        help="Require at least one passing run for <profile>=<n> rounds (repeatable)",
    )
    parser.add_argument(
        "--sort-by",
        choices=SORT_CHOICES,
        default="input",
        help="Sort report rows (default: input)",
    )
    parser.add_argument(
        "--require-all-ok",
        "--fail-on-any",
        action="store_true",
        dest="require_all_ok",
        help="Exit with status 1 if any summarized run has ok != true",
    )
    parser.add_argument(
        "--boot-compare",
        nargs=2,
        metavar=("BASELINE_LOG", "OPTIMIZED_LOG"),
        help="Optional baseline and optimized boot logs to embed a cold-boot comparison table",
    )
    parser.add_argument(
        "--baseline-summary",
        type=Path,
        help="Optional baseline summary JSON (single --json-out or aggregated --out-json) for explorer_s/app_s speedup comparison",
    )
    return parser


def _safe_float(val: object) -> float | None:
    if isinstance(val, (int, float)) and not isinstance(val, bool):
        f = float(val)
        return f if math.isfinite(f) else None
    return None


def collect_latest_summaries_from_dirs(summary_dirs: list[Path]) -> list[str]:
    if not summary_dirs:
        return []
    latest_by_key: dict[tuple[str, str], tuple[float, str, Path]] = {}
    for d in summary_dirs:
        if not d.is_dir():
            raise ValueError(f"--summary-dir is not a directory: {d}")
        for p in sorted(d.glob("*.json")):
            if not p.is_file():
                continue
            try:
                raw = json.loads(p.read_text(encoding="utf-8", errors="replace"))
            except (OSError, json.JSONDecodeError):
                continue
            if not isinstance(raw, dict) or not isinstance(raw.get("profile"), str) or "ok" not in raw:
                continue
            key = (str(raw["profile"]), str(raw.get("expect_negative") or "-"))
            mtime = p.stat().st_mtime
            prev = latest_by_key.get(key)
            if prev is None or (mtime, p.name) > (prev[0], prev[1]):
                latest_by_key[key] = (mtime, p.name, p)
    if not latest_by_key:
        joined = ", ".join(str(d) for d in summary_dirs)
        raise ValueError(f"--summary-dir matched no acceptance summary JSONs: {joined}")
    return [str(latest_by_key[k][2]) for k in sorted(latest_by_key.keys())]


def load_baseline_summary(path: Path) -> dict[str, dict[str, object]]:
    if not path.is_file():
        raise ValueError(f"--baseline-summary file not found: {path}")
    raw = json.loads(path.read_text(encoding="utf-8", errors="replace"))
    if not isinstance(raw, dict):
        raise ValueError(f"--baseline-summary must be a JSON object: {path}")
    by_profile: dict[str, dict[str, object]] = {}
    rows = raw.get("rows")
    if isinstance(rows, list):
        for r in rows:
            if isinstance(r, dict) and isinstance(r.get("profile"), str) and (
                isinstance(r.get("timing"), dict) or isinstance(r.get("host_mem"), dict)
            ):
                by_profile[r["profile"]] = {
                    "timing": r.get("timing") if isinstance(r.get("timing"), dict) else {},
                    "host_mem": r.get("host_mem") if isinstance(r.get("host_mem"), dict) else {},
                }
    elif isinstance(raw.get("profile"), str) and (
        isinstance(raw.get("timing"), dict) or isinstance(raw.get("host_mem"), dict)
    ):
        by_profile[raw["profile"]] = {
            "timing": raw.get("timing") if isinstance(raw.get("timing"), dict) else {},
            "host_mem": raw.get("host_mem") if isinstance(raw.get("host_mem"), dict) else {},
        }
    return by_profile


def compute_baseline_comparison(
    rows: list[dict[str, object]],
    baseline_by_profile: dict[str, dict[str, object]],
) -> list[dict[str, object]]:
    comp_rows: list[dict[str, object]] = []
    for row in rows:
        profile = str(row.get("profile") or "")
        cur_timing = row.get("timing")
        base_entry = baseline_by_profile.get(profile)
        if not isinstance(base_entry, dict):
            continue
        base_timing = base_entry.get("timing") if ("timing" in base_entry or "host_mem" in base_entry) else base_entry
        base_hm = base_entry.get("host_mem") if isinstance(base_entry.get("host_mem"), dict) else {}
        cur_hm = row.get("host_mem") if isinstance(row.get("host_mem"), dict) else {}
        has_timing = isinstance(cur_timing, dict) and isinstance(base_timing, dict) and bool(cur_timing or base_timing)
        has_hm = any(
            k in hm
            for hm in (base_hm, cur_hm)
            for k in ("peak_chrome_rss_mib", "swap_used_mib_delta")
        )
        if not has_timing and not has_hm:
            continue
        cur_t = cur_timing if isinstance(cur_timing, dict) else {}
        base_t = base_timing if isinstance(base_timing, dict) else {}
        base_exp = _safe_float(base_t.get("explorer_s"))
        cur_exp = _safe_float(cur_t.get("explorer_s"))
        base_app = _safe_float(base_t.get("app_s"))
        cur_app = _safe_float(cur_t.get("app_s"))
        exp_speedup = round(base_exp / cur_exp, 3) if (base_exp is not None and cur_exp is not None and cur_exp > 0) else None
        app_speedup = round(base_app / cur_app, 3) if (base_app is not None and cur_app is not None and cur_app > 0) else None
        entry: dict[str, object] = {
            "run": row.get("run"),
            "profile": profile,
            "baseline_explorer_s": base_exp,
            "explorer_s": cur_exp,
            "explorer_speedup": exp_speedup,
            "baseline_app_s": base_app,
            "app_s": cur_app,
            "app_speedup": app_speedup,
        }
        if has_hm:
            base_rss = _safe_float(base_hm.get("peak_chrome_rss_mib"))
            cur_rss = _safe_float(cur_hm.get("peak_chrome_rss_mib"))
            base_swd = _safe_float(base_hm.get("swap_used_mib_delta"))
            cur_swd = _safe_float(cur_hm.get("swap_used_mib_delta"))
            entry["baseline_peak_chrome_rss_mib"] = base_rss
            entry["peak_chrome_rss_mib"] = cur_rss
            entry["peak_chrome_rss_mib_delta"] = (
                round(cur_rss - base_rss, 1) if (base_rss is not None and cur_rss is not None) else None
            )
            entry["baseline_swap_used_mib_delta"] = base_swd
            entry["swap_used_mib_delta"] = cur_swd
            entry["swap_used_mib_delta_change"] = (
                round(cur_swd - base_swd, 1) if (base_swd is not None and cur_swd is not None) else None
            )
        comp_rows.append(entry)
    return comp_rows


def format_baseline_comparison_markdown(comp_rows: list[dict[str, object]]) -> str:
    if not comp_rows:
        return ""
    has_hm = any(
        any(
            r.get(k) is not None
            for k in ("baseline_peak_chrome_rss_mib", "peak_chrome_rss_mib", "baseline_swap_used_mib_delta", "swap_used_mib_delta")
        )
        for r in comp_rows
    )
    header = "| run | profile | baseline_explorer_s | explorer_s | explorer_speedup | baseline_app_s | app_s | app_speedup |"
    align = "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |"
    if has_hm:
        header += " peak_chrome_rss_mib | swap_used_mib_delta |"
        align += " ---: | ---: |"
    lines = [
        "## Baseline Timing Comparison",
        "",
        header,
        align,
    ]
    for r in comp_rows:
        b_exp = "-" if r["baseline_explorer_s"] is None else f"{r['baseline_explorer_s']:.2f}s"
        c_exp = "-" if r["explorer_s"] is None else f"{r['explorer_s']:.2f}s"
        s_exp = "-" if r["explorer_speedup"] is None else f"{r['explorer_speedup']:.2f}x"
        b_app = "-" if r["baseline_app_s"] is None else f"{r['baseline_app_s']:.2f}s"
        c_app = "-" if r["app_s"] is None else f"{r['app_s']:.2f}s"
        s_app = "-" if r["app_speedup"] is None else f"{r['app_speedup']:.2f}x"
        line = f"| {r['run']} | {r['profile']} | {b_exp} | {c_exp} | {s_exp} | {b_app} | {c_app} | {s_app} |"
        if has_hm:
            b_rss = "-" if r.get("baseline_peak_chrome_rss_mib") is None else f"{r['baseline_peak_chrome_rss_mib']:.1f}"
            c_rss = "-" if r.get("peak_chrome_rss_mib") is None else f"{r['peak_chrome_rss_mib']:.1f}"
            d_rss = "" if r.get("peak_chrome_rss_mib_delta") is None else f" ({r['peak_chrome_rss_mib_delta']:+.1f})"
            b_sw = "-" if r.get("baseline_swap_used_mib_delta") is None else f"{r['baseline_swap_used_mib_delta']:.1f}"
            c_sw = "-" if r.get("swap_used_mib_delta") is None else f"{r['swap_used_mib_delta']:.1f}"
            d_sw = "" if r.get("swap_used_mib_delta_change") is None else f" ({r['swap_used_mib_delta_change']:+.1f})"
            line += f" {b_rss}->{c_rss}{d_rss} | {b_sw}->{c_sw}{d_sw} |"
        lines.append(line)
    return "\n".join(lines)


def _load_boot_compare(baseline_path: str | Path, optimized_path: str | Path) -> tuple[dict[str, object], str]:
    base_p = Path(baseline_path)
    opt_p = Path(optimized_path)
    for label, path in (("baseline", base_p), ("optimized", opt_p)):
        if not path.is_file():
            raise ValueError(f"--boot-compare {label} file not found: {path}")
    mod_path = Path(__file__).resolve().with_name("analyze-boot-profile.py")
    spec = importlib.util.spec_from_file_location("analyze_boot_profile", mod_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load {mod_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    comp = mod.compare_reports(mod.parse_boot_log_file(base_p), mod.parse_boot_log_file(opt_p))
    return comp, mod.format_compare_markdown(comp)


def render_markdown_with_expectations(
    entries: list[tuple[str, dict[str, object]]],
    title: str,
    include_round_details: bool,
    expected_rounds: dict[tuple[str, str], int],
    expectation_failures: list[str],
    sort_by: str = "input",
    boot_compare_md: str | None = None,
    baseline_compare_md: str | None = None,
) -> str:
    md_output = format_markdown_report(
        entries,
        title=title,
        include_round_details=include_round_details,
        sort_by=sort_by,
    )
    if expected_rounds:
        spec_list = ", ".join(f"{_format_expectation_label(key)}>={rounds_n}" for key, rounds_n in expected_rounds.items())
        if expectation_failures:
            extra = [f"**Expectations:** FAIL ({spec_list})", "", "## Expectation Failures", *(f"- {msg}" for msg in expectation_failures), ""]
        else:
            extra = [f"**Expectations:** PASS ({spec_list})", ""]
        md_output += "\n" + "\n".join(extra)
    if baseline_compare_md:
        md_output = md_output.rstrip("\n") + "\n\n" + baseline_compare_md.rstrip("\n") + "\n"
    if boot_compare_md:
        md_output = md_output.rstrip("\n") + "\n\n" + boot_compare_md.rstrip("\n") + "\n"
    return md_output


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    boot_compare_data: dict[str, object] | None = None
    boot_compare_md: str | None = None
    baseline_by_profile: dict[str, dict[str, float]] | None = None
    try:
        expected_rounds = parse_expected_profile_rounds(args.expect_profile_rounds)
        out_specs = [
            (flag, getattr(args, attr))
            for flag, attr in (("--out-json", "out_json"), ("--markdown-out", "markdown_out"), ("--out", "out"))
            if getattr(args, attr) is not None
        ]
        seen_out: dict[Path, str] = {}
        for flag, out_path in out_specs:
            if out_path.exists() and out_path.is_dir():
                raise ValueError(f"{flag} points to a directory: {out_path}")
            resolved = out_path.resolve()
            if resolved in seen_out:
                raise ValueError(f"{seen_out[resolved]} and {flag} must not point to the same file")
            seen_out[resolved] = flag
        specs = [*args.inputs, *expand_log_globs(args.log_glob), *collect_latest_summaries_from_dirs(args.summary_dir)]
        if not specs:
            raise ValueError("provide at least one input path, --summary-dir, or --log-glob/--glob pattern")
        entries = [load_summary_entry(spec) for spec in specs]
        if args.boot_compare:
            boot_compare_data, boot_compare_md = _load_boot_compare(args.boot_compare[0], args.boot_compare[1])
        if args.baseline_summary is not None:
            baseline_by_profile = load_baseline_summary(args.baseline_summary)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"summarize-acceptance-runs: {exc}", file=sys.stderr)
        return 2

    agg = summarize_runs(entries, include_round_details=args.include_round_details, sort_by=args.sort_by)
    if boot_compare_data is not None:
        agg["boot_compare"] = boot_compare_data
    baseline_compare_md: str | None = None
    if baseline_by_profile is not None:
        baseline_comp = compute_baseline_comparison(agg["rows"], baseline_by_profile)
        agg["baseline_comparison"] = baseline_comp
        baseline_compare_md = format_baseline_comparison_markdown(baseline_comp)
    expectation_failures = check_profile_rounds(agg["rows"], expected_rounds)
    if expectation_failures:
        agg["expectation_failures"] = expectation_failures
        agg["all_ok"] = False

    md_output = render_markdown_with_expectations(
        entries,
        title=args.title,
        include_round_details=args.include_round_details,
        expected_rounds=expected_rounds,
        expectation_failures=expectation_failures,
        sort_by=args.sort_by,
        boot_compare_md=boot_compare_md,
        baseline_compare_md=baseline_compare_md,
    )
    json_output = json.dumps(agg, indent=2) + "\n"
    output = json_output if args.as_json else md_output

    try:
        if args.out_json is not None:
            _atomic_write_text(args.out_json, json_output)
        if args.markdown_out is not None:
            _atomic_write_text(args.markdown_out, md_output)
        if args.out is not None:
            _atomic_write_text(args.out, output)
    except OSError as exc:
        print(f"summarize-acceptance-runs: {exc}", file=sys.stderr)
        return 2
    sys.stdout.write(output)
    if expectation_failures:
        print("summarize-acceptance-runs: " + "; ".join(expectation_failures), file=sys.stderr)
        return 1
    if args.require_all_ok and not agg["all_ok"]:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
