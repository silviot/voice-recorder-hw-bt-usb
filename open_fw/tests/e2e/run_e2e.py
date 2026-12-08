#!/usr/bin/env python3
"""
Unified 4-Tier E2E Test Runner for Cassini OpenFW (`open_fw/tests/e2e/run_e2e.py`).

Usage:
  python3 open_fw/tests/e2e/run_e2e.py --tier 1
  python3 open_fw/tests/e2e/run_e2e.py --tier 2
  python3 open_fw/tests/e2e/run_e2e.py --tier 3
  python3 open_fw/tests/e2e/run_e2e.py --tier 4
  python3 open_fw/tests/e2e/run_e2e.py --case T4-03 T4-04
  python3 open_fw/tests/e2e/run_e2e.py --all [--json] [--verbose] [--keep-tmp]

Exits 0 ONLY when 100% of selected tests pass; exits 1 otherwise.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
from collections import defaultdict
import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
from typing import Callable, Dict, List, Optional, Tuple

E2E_DIR = Path(__file__).resolve().parent
if str(E2E_DIR) not in sys.path:
    sys.path.insert(0, str(E2E_DIR))

import e2e_common as ec
from tier1_unit_contract import TIER1_CASES
from tier2_subsystem_integration import TIER2_CASES
from tier3_pairwise import TIER3_CASES
from tier4_app_scenarios import TIER4_CASES


def _run_case(
    tier: int,
    case_id: str,
    feature: str,
    fn: Callable[[Path], Tuple[bool, str]],
    keep_tmp: bool,
    capture_stdout: bool = False,
    work_root: Optional[Path] = None,
) -> ec.CaseResult:
    base_work = work_root if work_root is not None else (ec.ensure_build_dir() / "work")
    base_work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{case_id}_", dir=str(base_work)))
    try:
        if capture_stdout:
            with contextlib.redirect_stdout(io.StringIO()):
                passed, detail = fn(work)
        else:
            passed, detail = fn(work)
        reason = "ok" if passed else f"assertion_failed: {detail}"
        return ec.CaseResult(case_id=case_id, tier=tier, feature=feature, passed=bool(passed), reason=reason, detail=detail)
    except ec.ProbeCompileError as pce:
        return ec.CaseResult(case_id=case_id, tier=tier, feature=feature, passed=False, reason=pce.reason, detail=pce.probe_name)
    except FileNotFoundError as fnfe:
        return ec.CaseResult(case_id=case_id, tier=tier, feature=feature, passed=False, reason=f"missing_artifact: {fnfe}", detail=str(fnfe))
    except Exception as exc:
        return ec.CaseResult(case_id=case_id, tier=tier, feature=feature, passed=False, reason=f"runtime_error: {type(exc).__name__}: {exc}", detail=str(exc))
    finally:
        if not keep_tmp and work.exists():
            shutil.rmtree(work, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Cassini OpenFW 4-Tier E2E Test Runner")
    grp = ap.add_mutually_exclusive_group(required=True)
    grp.add_argument("--tier", type=int, choices=[1, 2, 3, 4], help="Run a specific tier (1..4)")
    grp.add_argument("--case", nargs="+", metavar="ID", help="Run named cases (use --list for IDs)")
    grp.add_argument("--all", action="store_true", help="Run all 4 tiers")
    grp.add_argument("--list", action="store_true", help="List all registered test cases without compiling")
    ap.add_argument("--json", action="store_true", help="Emit JSON report to stdout")
    ap.add_argument("--verbose", action="store_true", help="Print per-test status lines")
    ap.add_argument("--keep-tmp", action="store_true", help="Keep per-test temporary workdirs in <BUILD_ROOT>/work/")
    args = ap.parse_args()

    selected: List[Tuple[int, str, str, Callable[[Path], Tuple[bool, str]]]] = []
    tiers_map = {1: TIER1_CASES, 2: TIER2_CASES, 3: TIER3_CASES, 4: TIER4_CASES}
    requested = set(args.case or [])
    for t, cases in tiers_map.items():
        if args.tier is not None and t != args.tier:
            continue
        for cid, feat, fn in cases:
            if not requested or cid in requested:
                selected.append((t, cid, feat, fn))
    missing = requested - {cid for _, cid, _, _ in selected}
    if missing:
        ap.error(f"unknown case IDs: {', '.join(sorted(missing))}; use --list for valid IDs")

    if args.list:
        if args.json:
            print(json.dumps([{"tier": t, "case_id": cid, "feature": feat} for t, cid, feat, _ in selected], indent=2))
        else:
            for t, cid, feat, _ in selected:
                print(f"T{t}\t{cid}\t{feat}")
        return 0

    work_base = ec.ensure_build_dir() / "work"
    work_base.mkdir(parents=True, exist_ok=True)
    run_work_root = Path(tempfile.mkdtemp(prefix=f"run_{os.getpid()}_", dir=str(work_base)))

    results: List[ec.CaseResult] = []
    try:
        for t, cid, feat, fn in selected:
            r = _run_case(
                t,
                cid,
                feat,
                fn,
                args.keep_tmp,
                capture_stdout=(args.json or not args.verbose),
                work_root=run_work_root,
            )
            results.append(r)
            if args.verbose and not args.json:
                tag = "PASS" if r.passed else "FAIL"
                print(f"[{tag}] {r.case_id} ({r.feature}): {r.reason}")
    finally:
        if not args.keep_tmp and run_work_root.exists():
            shutil.rmtree(run_work_root, ignore_errors=True)

    total = len(results)
    passed_cnt = sum(1 for r in results if r.passed)
    failed_cnt = total - passed_cnt

    tier_summary: Dict[str, Dict[str, int]] = {}
    feat_summary: Dict[str, Dict[str, int]] = defaultdict(lambda: {"total": 0, "passed": 0, "failed": 0})
    for r in results:
        tk = f"tier{r.tier}"
        if tk not in tier_summary:
            tier_summary[tk] = {"total": 0, "passed": 0, "failed": 0}
        tier_summary[tk]["total"] += 1
        tier_summary[tk]["passed" if r.passed else "failed"] += 1
        feat_summary[r.feature]["total"] += 1
        feat_summary[r.feature]["passed" if r.passed else "failed"] += 1

    if args.json:
        payload = {
            "summary": {"total": total, "passed": passed_cnt, "failed": failed_cnt},
            "by_tier": tier_summary,
            "by_feature": dict(sorted(feat_summary.items())),
            "cases": [r.to_dict() for r in results],
        }
        print(json.dumps(payload, indent=2))
    else:
        print("\n=== E2E Summary by Tier ===")
        for tk in sorted(tier_summary):
            s = tier_summary[tk]
            print(f"  {tk:6s}: {s['passed']:3d}/{s['total']:3d} PASS  ({s['failed']} FAIL)")
        print("\n=== E2E Summary by Feature / Group ===")
        for fk in sorted(feat_summary):
            s = feat_summary[fk]
            print(f"  {fk:8s}: {s['passed']:3d}/{s['total']:3d} PASS  ({s['failed']} FAIL)")
        print(f"\nTOTAL: {passed_cnt}/{total} PASS, {failed_cnt} FAIL")
        if failed_cnt > 0 and not args.verbose:
            print("\nFirst 15 failures:")
            for r in [x for x in results if not x.passed][:15]:
                print(f"  [FAIL] {r.case_id}: {r.reason}")

    return 0 if failed_cnt == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
