#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Aggregate saved --json-out acceptance summaries into a concise Markdown report."""

from __future__ import annotations

import argparse
import glob
import importlib.util
import json
from pathlib import Path
import sys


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
        details.append(
            {
                "round": r.get("round", idx + 1),
                "gpu_presents": _fmt_val(r.get("gpu_presents")),
                "app_exit": _fmt_val(r.get("app_exit")),
                "nonBgCount": _fmt_val(r.get("nonBgCount")),
                "nonBgBBox": json.dumps(bbox) if isinstance(bbox, list) else "-",
                "pixel_ok": "PASS" if px_ok is True else ("FAIL" if px_ok is False else "-"),
                "colorsOk": "PASS" if colors_ok_raw is True else ("FAIL" if colors_ok_raw is False else "-"),
                "presentColors": present_colors,
            }
        )
    return details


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
    if include_round_details:
        row["round_details"] = _extract_round_details(summary)
    timing = summary.get("timing")
    if isinstance(timing, dict):
        row["timing"] = timing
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
    return {
        "total": total,
        "passed": passed,
        "failed": total - passed,
        "all_ok": total > 0 and passed == total,
        "rows": rows,
    }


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


def format_markdown_report(
    entries: list[tuple[str, dict[str, object]]],
    title: str = "DXVK Acceptance Summary",
    include_round_details: bool = False,
    sort_by: str = "input",
) -> str:
    agg = summarize_runs(entries, include_round_details=include_round_details, sort_by=sort_by)
    rows = agg["rows"]
    has_timing = any(isinstance(row.get("timing"), dict) for row in rows)
    if has_timing:
        lines = [
            f"# {title}",
            "",
            "| run | profile | mode | expect_negative | rounds | app_exit | gpu_presents | nonBgCount | timing_s (xw/exp/app) | ok |",
            "| --- | --- | --- | --- | ---: | ---: | ---: | --- | --- | --- |",
        ]
        for row in rows:
            ok_str = "PASS" if row["ok"] else "FAIL"
            lines.append(
                f"| {row['run']} | {row['profile']} | {row['mode']} | {row['expect_negative']} "
                f"| {row['rounds']} | {row['app_exit']} | {row['gpu_presents']} | {row['nonBgCount']} "
                f"| {_format_timing_cell(row.get('timing'))} | {ok_str} |"
            )
    else:
        lines = [
            f"# {title}",
            "",
            "| run | profile | mode | expect_negative | rounds | app_exit | gpu_presents | nonBgCount | ok |",
            "| --- | --- | --- | --- | ---: | ---: | ---: | --- | --- |",
        ]
        for row in rows:
            ok_str = "PASS" if row["ok"] else "FAIL"
            lines.append(
                f"| {row['run']} | {row['profile']} | {row['mode']} | {row['expect_negative']} "
                f"| {row['rounds']} | {row['app_exit']} | {row['gpu_presents']} | {row['nonBgCount']} | {ok_str} |"
            )
    lines.extend(["", f"**Total:** {agg['passed']}/{agg['total']} passed ({agg['failed']} failed)"])
    if include_round_details:
        detail_rows = [(row["run"], d) for row in rows for d in (row.get("round_details") or [])]
        if detail_rows:
            has_cube_colors = any(
                d.get("colorsOk") in ("PASS", "FAIL") or isinstance(d.get("presentColors"), list)
                for _, d in detail_rows
            )
            if has_cube_colors:
                lines.extend(
                    [
                        "",
                        "## Per-Round Details",
                        "",
                        "| run | round | gpu_presents | app_exit | nonBgCount | nonBgBBox | pixel_ok | colors |",
                        "| --- | ---: | ---: | ---: | ---: | --- | --- | --- |",
                    ]
                )
                for run_label, d in detail_rows:
                    c_ok = d.get("colorsOk", "-")
                    c_list = d.get("presentColors")
                    if isinstance(c_list, list):
                        c_str = f"{c_ok}({','.join(c_list)})" if c_ok in ("PASS", "FAIL") else ",".join(c_list)
                    else:
                        c_str = str(c_ok)
                    lines.append(
                        f"| {run_label} | {d['round']} | {d['gpu_presents']} | {d['app_exit']} "
                        f"| {d['nonBgCount']} | {d['nonBgBBox']} | {d['pixel_ok']} | {c_str} |"
                    )
            else:
                lines.extend(
                    [
                        "",
                        "## Per-Round Details",
                        "",
                        "| run | round | gpu_presents | app_exit | nonBgCount | nonBgBBox | pixel_ok |",
                        "| --- | ---: | ---: | ---: | ---: | --- | --- |",
                    ]
                )
                for run_label, d in detail_rows:
                    lines.append(
                        f"| {run_label} | {d['round']} | {d['gpu_presents']} | {d['app_exit']} "
                        f"| {d['nonBgCount']} | {d['nonBgBBox']} | {d['pixel_ok']} |"
                    )
    failed_rows = [row for row in rows if not row["ok"] and row["failures"]]
    if failed_rows:
        lines.extend(["", "## Failures"])
        for row in failed_rows:
            lines.append(f"- `{row['run']}`: {'; '.join(row['failures'])}")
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
        action="append",
        default=[],
        help="Glob pattern(s) for saved .log files containing ACCEPTANCE_SUMMARY: lines",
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
    return parser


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
    if boot_compare_md:
        md_output = md_output.rstrip("\n") + "\n\n" + boot_compare_md.rstrip("\n") + "\n"
    return md_output


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    boot_compare_data: dict[str, object] | None = None
    boot_compare_md: str | None = None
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
        specs = [*args.inputs, *expand_log_globs(args.log_glob)]
        if not specs:
            raise ValueError("provide at least one input path or --log-glob pattern")
        entries = [load_summary_entry(spec) for spec in specs]
        if args.boot_compare:
            boot_compare_data, boot_compare_md = _load_boot_compare(args.boot_compare[0], args.boot_compare[1])
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"summarize-acceptance-runs: {exc}", file=sys.stderr)
        return 2

    agg = summarize_runs(entries, include_round_details=args.include_round_details, sort_by=args.sort_by)
    if boot_compare_data is not None:
        agg["boot_compare"] = boot_compare_data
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
    )
    json_output = json.dumps(agg, indent=2) + "\n"
    output = json_output if args.as_json else md_output

    if args.out_json is not None:
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json_output, encoding="utf-8")
    if args.markdown_out is not None:
        args.markdown_out.parent.mkdir(parents=True, exist_ok=True)
        args.markdown_out.write_text(md_output, encoding="utf-8")
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(output, encoding="utf-8")
    sys.stdout.write(output)
    if expectation_failures:
        print("summarize-acceptance-runs: " + "; ".join(expectation_failures), file=sys.stderr)
        return 1
    if args.require_all_ok and not agg["all_ok"]:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
