#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Aggregate saved --json-out acceptance summaries into a concise Markdown report."""

from __future__ import annotations

import argparse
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


def extract_run_row(summary: dict[str, object], label: str) -> dict[str, object]:
    rounds = summary.get("rounds")
    rounds_count = summary.get("rounds_count")
    if not isinstance(rounds_count, int) or isinstance(rounds_count, bool):
        rounds_count = len(rounds) if isinstance(rounds, list) else 0
    failures = summary.get("failures")
    failure_list = [str(f) for f in failures] if isinstance(failures, list) else []
    ok = summary.get("ok") is True
    return {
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


def summarize_runs(entries: list[tuple[str, dict[str, object]]]) -> dict[str, object]:
    rows = [extract_run_row(summary, label) for label, summary in entries]
    passed = sum(1 for row in rows if row["ok"])
    total = len(rows)
    return {
        "total": total,
        "passed": passed,
        "failed": total - passed,
        "all_ok": total > 0 and passed == total,
        "rows": rows,
    }


def format_markdown_report(
    entries: list[tuple[str, dict[str, object]]],
    title: str = "DXVK Acceptance Summary",
) -> str:
    agg = summarize_runs(entries)
    rows = agg["rows"]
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
    failed_rows = [row for row in rows if not row["ok"] and row["failures"]]
    if failed_rows:
        lines.extend(["", "## Failures"])
        for row in failed_rows:
            lines.append(f"- `{row['run']}`: {'; '.join(row['failures'])}")
    return "\n".join(lines) + "\n"


def load_summary_entry(spec: str) -> tuple[str, dict[str, object]]:
    if "=" in spec:
        label, path_str = spec.split("=", 1)
        path = Path(path_str)
    else:
        path = Path(spec)
        label = path.stem
    raw = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(raw, dict):
        raise ValueError(f"{path}: expected JSON object")
    return label, raw


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "inputs",
        nargs="+",
        help="Paths to --json-out summary JSON files (optionally prefixed with label=path)",
    )
    parser.add_argument("--title", default="DXVK Acceptance Summary", help="Markdown report heading")
    parser.add_argument("--out", type=Path, help="Optional path to write the rendered report")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit aggregated JSON instead of Markdown")
    parser.add_argument(
        "--require-all-ok",
        action="store_true",
        help="Exit with status 1 if any summarized run has ok != true",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        entries = [load_summary_entry(spec) for spec in args.inputs]
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"summarize-acceptance-runs: {exc}", file=sys.stderr)
        return 2

    agg = summarize_runs(entries)
    output = (
        json.dumps(agg, indent=2) + "\n"
        if args.as_json
        else format_markdown_report(entries, title=args.title)
    )
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(output, encoding="utf-8")
    sys.stdout.write(output)
    if args.require_all_ok and not agg["all_ok"]:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
