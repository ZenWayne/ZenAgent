#!/usr/bin/env python3
"""Track-2 Nightly Full Coverage aggregator, history archiver, and regression alerter
for ZenAgent (pipeline-standard §4.2).

Parses Bazel LCOV output, computes overall & per-module C++ line coverage,
archives trends to a dedicated `coverage-history` branch (`coverage-history.jsonl`,
never writing to `master`), and alerts when coverage regresses beyond threshold.
Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import base64
from datetime import datetime, timezone
import hashlib
import hmac
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from typing import Any
import urllib.error
import urllib.request

_REPO_ROOT = Path(__file__).resolve().parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from deploy.ci.coverage_diff import (  # noqa: E402
    is_business_cpp_path,
    parse_lcov,
    parse_lcov_functions,
)


def classify_module(path: str) -> str:
    parts = path.split("/")
    if len(parts) >= 2 and parts[0] == "agentflow":
        return f"agentflow/{parts[1]}"
    return "other"


def aggregate_lcov_coverage(
    lcov_data: dict[str, dict[int, int]],
    lcov_functions: dict[str, dict[str, int]] | None = None,
) -> dict[str, Any]:
    total_exec = 0
    total_cov = 0
    total_fn_exec = 0
    total_fn_cov = 0
    module_stats: dict[str, list[int]] = {}

    for path, lines in sorted(lcov_data.items()):
        if not is_business_cpp_path(path):
            continue
        exec_cnt = len(lines)
        cov_cnt = sum(1 for hits in lines.values() if hits > 0)
        total_exec += exec_cnt
        total_cov += cov_cnt
        mod = classify_module(path)
        bucket = module_stats.setdefault(mod, [0, 0, 0, 0])
        bucket[0] += cov_cnt
        bucket[1] += exec_cnt

    if lcov_functions:
        for path, funcs in sorted(lcov_functions.items()):
            if not is_business_cpp_path(path):
                continue
            fn_exec = len(funcs)
            fn_cov = sum(1 for hits in funcs.values() if hits > 0)
            total_fn_exec += fn_exec
            total_fn_cov += fn_cov
            mod = classify_module(path)
            bucket = module_stats.setdefault(mod, [0, 0, 0, 0])
            bucket[2] += fn_cov
            bucket[3] += fn_exec

    total_pct = 0.0 if total_exec == 0 else round((total_cov * 100.0) / total_exec, 2)
    total_fn_pct = 0.0 if total_fn_exec == 0 else round((total_fn_cov * 100.0) / total_fn_exec, 2)
    modules: dict[str, dict[str, Any]] = {}
    for mod, (cov_cnt, exec_cnt, fn_cov, fn_exec) in sorted(module_stats.items()):
        pct = 0.0 if exec_cnt == 0 else round((cov_cnt * 100.0) / exec_cnt, 2)
        fn_pct = 0.0 if fn_exec == 0 else round((fn_cov * 100.0) / fn_exec, 2)
        modules[mod] = {
            "covered_lines": cov_cnt,
            "executable_lines": exec_cnt,
            "coverage_pct": pct,
            "covered_functions": fn_cov,
            "executable_functions": fn_exec,
            "function_coverage_pct": fn_pct,
        }

    return {
        "covered_lines": total_cov,
        "executable_lines": total_exec,
        "coverage_pct": total_pct,
        "covered_functions": total_fn_cov,
        "executable_functions": total_fn_exec,
        "function_coverage_pct": total_fn_pct,
        "modules": modules,
    }


def detect_regressions(
    current: dict[str, Any],
    baseline: dict[str, Any] | None,
    *,
    threshold_pct: float = 1.0,
) -> list[dict[str, Any]]:
    if not baseline:
        return []
    regressions: list[dict[str, Any]] = []
    cur_total = float(current.get("coverage_pct", 0.0))
    base_total = float(baseline.get("coverage_pct", 0.0))
    drop = round(base_total - cur_total, 2)
    if drop > threshold_pct:
        regressions.append(
            {
                "scope": "overall",
                "baseline_pct": base_total,
                "current_pct": cur_total,
                "drop_pct": drop,
            }
        )

    cur_mods = current.get("modules") or {}
    base_mods = baseline.get("modules") or {}
    for mod, base_info in sorted(base_mods.items()):
        if mod not in cur_mods:
            continue
        b_pct = float(base_info.get("coverage_pct", 0.0))
        c_pct = float(cur_mods[mod].get("coverage_pct", 0.0))
        m_drop = round(b_pct - c_pct, 2)
        if m_drop > threshold_pct:
            regressions.append(
                {
                    "scope": mod,
                    "baseline_pct": b_pct,
                    "current_pct": c_pct,
                    "drop_pct": m_drop,
                }
            )
    return regressions


def load_last_history_entry(history_path: Path) -> dict[str, Any] | None:
    if not history_path.is_file():
        return None
    lines = [ln.strip() for ln in history_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
    if not lines:
        return None
    try:
        return json.loads(lines[-1])
    except json.JSONDecodeError:
        return None


def _git_extra_header(token: str) -> list[str]:
    if not token:
        return []
    b64 = base64.b64encode(f"oauth2:{token}".encode("utf-8")).decode("ascii")
    return ["-c", f"http.extraHeader=Authorization: Basic {b64}"]


def push_history_entry(
    *,
    repo_root: Path,
    remote: str,
    history_branch: str,
    entry: dict[str, Any],
    token: str = "",
) -> dict[str, Any] | None:
    """Fetch `history_branch`, read baseline, append `entry`, and push back."""
    extra = _git_extra_header(token)
    with tempfile.TemporaryDirectory(prefix="zen-cov-history-") as tmp:
        wt = Path(tmp) / "history"
        fetch = subprocess.run(
            ["git", "-C", str(repo_root), *extra, "fetch", "--depth=1", remote, history_branch],
            capture_output=True,
            text=True,
            check=False,
        )
        remote_url = subprocess.check_output(
            ["git", "-C", str(repo_root), "remote", "get-url", remote],
            text=True,
        ).strip()

        subprocess.run(["git", "init", "-q", str(wt)], check=True)
        subprocess.run(["git", "-C", str(wt), "config", "user.name", "zen-ci-bot"], check=True)
        subprocess.run(["git", "-C", str(wt), "config", "user.email", "ci@zenagent.local"], check=True)
        subprocess.run(["git", "-C", str(wt), "remote", "add", "origin", remote_url], check=True)

        if fetch.returncode == 0:
            subprocess.run(
                ["git", "-C", str(wt), *extra, "fetch", "--depth=1", "origin", history_branch],
                check=True,
            )
            subprocess.run(
                ["git", "-C", str(wt), "checkout", "-q", "-B", history_branch, "FETCH_HEAD"],
                check=True,
            )
        else:
            subprocess.run(["git", "-C", str(wt), "checkout", "-q", "--orphan", history_branch], check=True)

        history_file = wt / "coverage-history.jsonl"
        baseline = load_last_history_entry(history_file)
        with history_file.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, ensure_ascii=False) + "\n")

        subprocess.run(["git", "-C", str(wt), "add", "coverage-history.jsonl"], check=True)
        subprocess.run(
            ["git", "-C", str(wt), "commit", "-q", "-m", f"chore(coverage): record {entry['sha'][:12]}"],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(wt), *extra, "push", "origin", f"HEAD:refs/heads/{history_branch}"],
            check=True,
        )
        return baseline


def send_feishu_alert(webhook_url: str, title: str, markdown_body: str, secret: str = "") -> None:
    payload: dict[str, Any] = {
        "msg_type": "text",
        "content": {"text": f"{title}\n\n{markdown_body}"},
    }
    if secret:
        ts = str(int(time.time()))
        string_to_sign = f"{ts}\n{secret}".encode("utf-8")
        sign = base64.b64encode(hmac.new(string_to_sign, digestmod=hashlib.sha256).digest()).decode("ascii")
        payload["timestamp"] = ts
        payload["sign"] = sign

    req = urllib.request.Request(
        webhook_url,
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=15):
        pass


def render_summary_md(entry: dict[str, Any], regressions: list[dict[str, Any]]) -> str:
    exec_fn = int(entry.get("executable_functions", 0))
    cov_fn = int(entry.get("covered_functions", 0))
    fn_pct = float(entry.get("function_coverage_pct", 0.0))
    fn_line = (
        f"- Overall Function Coverage: **{fn_pct:.2f}%** (`{cov_fn}/{exec_fn}`)"
        if exec_fn > 0
        else "- Overall Function Coverage: `n/a`"
    )
    has_fn_col = exec_fn > 0 or any(
        int(info.get("executable_functions", 0)) > 0
        for info in (entry.get("modules") or {}).values()
    )
    lines = [
        f"# ZenAgent Nightly Full Coverage ({entry['sha'][:12]})",
        "",
        f"- Timestamp: `{entry['timestamp']}`",
        f"- Branch: `{entry['branch']}`",
        f"- Overall Line Coverage: **{entry['coverage_pct']:.2f}%** (`{entry['covered_lines']}/{entry['executable_lines']}`)",
        fn_line,
        f"- Run URL: {entry['run_url'] or 'n/a'}",
        "",
    ]
    if has_fn_col:
        lines.extend(
            [
                "| Module | Covered / Executable | Line Coverage | Functions | Function Coverage |",
                "| --- | ---: | ---: | ---: | ---: |",
            ]
        )
        for mod, info in sorted((entry.get("modules") or {}).items()):
            m_fn_cov = int(info.get("covered_functions", 0))
            m_fn_exec = int(info.get("executable_functions", 0))
            m_fn_pct = float(info.get("function_coverage_pct", 0.0))
            fn_cell = f"{m_fn_pct:.2f}%" if m_fn_exec > 0 else "n/a"
            lines.append(
                f"| `{mod}` | {info['covered_lines']}/{info['executable_lines']} | {info['coverage_pct']:.2f}% "
                f"| {m_fn_cov}/{m_fn_exec} | {fn_cell} |"
            )
    else:
        lines.extend(
            [
                "| Module | Covered / Executable | Coverage |",
                "| --- | ---: | ---: |",
            ]
        )
        for mod, info in sorted((entry.get("modules") or {}).items()):
            lines.append(
                f"| `{mod}` | {info['covered_lines']}/{info['executable_lines']} | {info['coverage_pct']:.2f}% |"
            )
    if regressions:
        lines.extend(["", "## Regressions Detected", ""])
        for reg in regressions:
            lines.append(
                f"- `{reg['scope']}` dropped by **{reg['drop_pct']:.2f}%** ({reg['baseline_pct']:.2f}% -> {reg['current_pct']:.2f}%)"
            )
    return "\n".join(lines) + "\n"


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Aggregate nightly Bazel LCOV coverage and archive trends.")
    parser.add_argument("--repo-root", type=Path, required=True)
    parser.add_argument("--lcov", type=Path, required=True)
    parser.add_argument("--sha", required=True)
    parser.add_argument("--branch", default="master")
    parser.add_argument("--run-id", default="")
    parser.add_argument("--run-url", default="")
    parser.add_argument("--remote", default="origin")
    parser.add_argument("--history-branch", default="coverage-history")
    parser.add_argument("--regression-threshold", type=float, default=1.0)
    parser.add_argument("--push-history", action="store_true")
    parser.add_argument("--send-alert", action="store_true")
    parser.add_argument("--summary-json", type=Path)
    parser.add_argument("--summary-md", type=Path)
    parser.add_argument("--alert-md", type=Path)
    parser.add_argument(
        "--allow-empty",
        action="store_true",
        help="Allow zero executable business lines without failing (for testing empty inputs only).",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    lcov_data = parse_lcov(args.lcov, repo_root=args.repo_root)
    lcov_functions = parse_lcov_functions(args.lcov, repo_root=args.repo_root)
    agg = aggregate_lcov_coverage(lcov_data, lcov_functions=lcov_functions)
    entry: dict[str, Any] = {
        "schema_version": 1,
        "timestamp": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "sha": args.sha,
        "branch": args.branch,
        "run_id": args.run_id,
        "run_url": args.run_url,
        **agg,
    }

    if agg["executable_lines"] == 0 and not args.allow_empty:
        entry["regressions"] = []
        summary_md = render_summary_md(entry, [])
        if args.summary_json:
            args.summary_json.parent.mkdir(parents=True, exist_ok=True)
            args.summary_json.write_text(json.dumps(entry, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        if args.summary_md:
            args.summary_md.parent.mkdir(parents=True, exist_ok=True)
            args.summary_md.write_text(summary_md, encoding="utf-8")
        print(json.dumps(entry, ensure_ascii=False))
        print(
            "coverage-nightly: ERROR: zero executable business C++ lines found in LCOV report "
            "(check Bazel --instrumentation_filter); refusing to archive empty 0.0% baseline "
            "(pass --allow-empty to override)",
            file=sys.stderr,
        )
        return 1

    baseline: dict[str, Any] | None = None
    if args.push_history:
        token = os.environ.get("COVERAGE_HISTORY_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
        try:
            baseline = push_history_entry(
                repo_root=args.repo_root,
                remote=args.remote,
                history_branch=args.history_branch,
                entry=entry,
                token=token,
            )
        except Exception as exc:
            print(f"coverage-nightly: warning: failed to archive history: {exc}", file=sys.stderr)

    regressions = detect_regressions(entry, baseline, threshold_pct=args.regression_threshold)
    entry["regressions"] = regressions
    summary_md = render_summary_md(entry, regressions)

    if args.summary_json:
        args.summary_json.parent.mkdir(parents=True, exist_ok=True)
        args.summary_json.write_text(json.dumps(entry, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.summary_md:
        args.summary_md.parent.mkdir(parents=True, exist_ok=True)
        args.summary_md.write_text(summary_md, encoding="utf-8")
    if args.alert_md and regressions:
        args.alert_md.parent.mkdir(parents=True, exist_ok=True)
        args.alert_md.write_text(summary_md, encoding="utf-8")

    if args.send_alert and regressions:
        webhook_url = os.environ.get("FEISHU_COVERAGE_WEBHOOK_URL", "").strip()
        webhook_secret = os.environ.get("FEISHU_COVERAGE_WEBHOOK_SECRET", "").strip()
        if webhook_url:
            try:
                send_feishu_alert(
                    webhook_url,
                    f"[ZenAgent CI] Nightly Coverage Regression ({args.sha[:12]})",
                    summary_md,
                    secret=webhook_secret,
                )
            except urllib.error.URLError as exc:
                print(f"coverage-nightly: warning: feishu alert failed: {exc}", file=sys.stderr)

    print(json.dumps(entry, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
