#!/usr/bin/env python3
"""Entry point for the hardware regression suite.

    python tests/run_regression.py                  # both paths, no legacy script
    python tests/run_regression.py --layer ble      # BLE-ETH only
    python tests/run_regression.py --layer ncm -v   # CDC-NCM only, verbose
    python tests/run_regression.py --with-legacy    # + tests/test_tunnel_full.py
    python tests/run_regression.py --list           # what would run

Every run writes a JSON report (default: `tests/logs/regression-<stamp>.json`)
with the per-test outcome, so an intermittent failure can be compared against a
previous run instead of being re-argued.

The suite needs the bench: the board on air and (for `ncm`) the host NCM
interface up. Without them the tests skip rather than fail — a skip is not a
pass, and the summary prints both.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
SUITE = REPO_ROOT / "tests" / "regression"
LOGS = REPO_ROOT / "tests" / "logs"


def build_marker(layer: str, with_legacy: bool) -> str | None:
    """pytest `-m` expression for the requested layer.

    The hardware-free checks are tagged `formula` and are pulled in by every
    layer: they are the cheapest signal in the suite and cost nothing to run
    alongside a bench session. `all` is expressed as "no filter" so a test that
    carries no marker at all is still collected rather than silently dropped.
    """
    base = {
        "ble": "ble or formula",
        "ncm": "ncm or formula",
        "all": None,
    }[layer]
    if with_legacy:
        return base
    return f"({base}) and not full" if base else "not full"


def parse_junit(path: pathlib.Path) -> list[dict]:
    tree = ET.parse(path)
    out = []
    for case in tree.iter("testcase"):
        status = "passed"
        detail = ""
        for child in case:
            tag = child.tag
            if tag in ("failure", "error"):
                status = "failed" if tag == "failure" else "error"
                detail = (child.get("message") or "").strip().splitlines()
                detail = detail[0] if detail else ""
            elif tag == "skipped":
                status = "skipped"
                detail = (child.get("message") or "").strip().splitlines()
                detail = detail[0] if detail else ""
        out.append({
            "file": case.get("file", ""),
            "classname": case.get("classname", ""),
            "name": case.get("name", ""),
            "time": float(case.get("time") or 0.0),
            "status": status,
            "detail": detail,
        })
    return out


def layer_of(entry: dict) -> str:
    # junitxml may leave `file` empty and only fill `classname`; use both.
    name = f"{entry['file']} {entry['classname']} {entry['name']}"
    # Grouped by what the test needs, not by which file it sits in: the DHCP
    # lease-parser checks live with the NCM link tests but are `formula`-marked
    # and run without hardware.
    if "window_tables" in name or "lease_parser" in name:
        return "formula"
    if "ncm" in name:
        return "ncm"
    if "full_suite" in name:
        return "legacy"
    return "ble"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--layer", choices=["ble", "ncm", "all"], default="all")
    ap.add_argument("--with-legacy", action="store_true",
                    help="also run tests/test_tunnel_full.py (minutes)")
    ap.add_argument("--ble-addr", default=os.environ.get("KM_BLE_ADDR"),
                    help="BLE address; omit to auto-detect by name")
    ap.add_argument("--target", default=os.environ.get("KM_TARGET", "192.168.20.2"))
    ap.add_argument("--echo-port", default=os.environ.get("KM_ECHO_PORT", "9000"))
    ap.add_argument("--expect-mss", default=os.environ.get("KM_EXPECT_MSS", "0"),
                    help="pin the peer MSS (e.g. 536 after lowering the target MTU)")
    ap.add_argument("--ssh", default=os.environ.get("KM_SSH", "admin@192.168.20.2"))
    ap.add_argument("-k", dest="expr", default=None, help="pytest -k expression")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--report", default=None, help="JSON report path")
    ap.add_argument("--list", action="store_true", help="collect and exit")
    args = ap.parse_args()

    env = dict(os.environ)
    env.update({
        "KM_TARGET": args.target,
        "KM_ECHO_PORT": str(args.echo_port),
        "KM_SSH": args.ssh,
        "KM_EXPECT_MSS": str(args.expect_mss),
    })
    if args.ble_addr:
        env["KM_BLE_ADDR"] = args.ble_addr

    marker = build_marker(args.layer, args.with_legacy)
    cmd = [sys.executable, "-m", "pytest", str(SUITE),
           "-p", "no:cacheprovider"]
    if marker:
        cmd += ["-m", marker]
    if args.list:
        cmd += ["--collect-only", "-q"]
    else:
        junit = pathlib.Path(tempfile.mkstemp(suffix=".xml")[1])
        cmd += ["--junitxml", str(junit),
                "-v" if args.verbose else "-q"]
        if args.expr:
            cmd += ["-k", args.expr]

    started = time.time()
    proc = subprocess.run(cmd, cwd=str(REPO_ROOT), env=env)
    elapsed = time.time() - started

    if args.list:
        return proc.returncode

    results = parse_junit(junit)
    junit.unlink(missing_ok=True)

    print()
    print("=" * 74)
    print(f"regression: layer={args.layer} legacy={'yes' if args.with_legacy else 'no'} "
          f"target={args.target} ble={args.ble_addr or 'auto'}")
    print("=" * 74)

    groups: dict[str, list[dict]] = {}
    for entry in results:
        groups.setdefault(layer_of(entry), []).append(entry)

    for group in ("formula", "ble", "ncm", "legacy"):
        entries = groups.get(group) or []
        if not entries:
            continue
        ok = sum(1 for e in entries if e["status"] == "passed")
        skip = sum(1 for e in entries if e["status"] == "skipped")
        bad = [e for e in entries if e["status"] in ("failed", "error")]
        print(f"\n{group:6s} {ok:2d} passed  {skip:2d} skipped  {len(bad):2d} failed")
        for entry in bad:
            print(f"  FAIL {entry['name']}")
            if entry["detail"]:
                print(f"       {entry['detail'][:160]}")
        if skip and not bad:
            for entry in entries:
                if entry["status"] == "skipped" and entry["detail"]:
                    print(f"  skip {entry['name']}: {entry['detail'][:120]}")

    total = len(results)
    failed = sum(1 for e in results if e["status"] in ("failed", "error"))
    skipped = sum(1 for e in results if e["status"] == "skipped")
    print(f"\ntotal {total}  passed {total - failed - skipped}  "
          f"skipped {skipped}  failed {failed}  ({elapsed:.1f} s)")

    report = pathlib.Path(args.report) if args.report else (
        LOGS / f"regression-{time.strftime('%Y%m%d-%H%M%S')}.json")
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(json.dumps({
        "when": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "layer": args.layer,
        "with_legacy": args.with_legacy,
        "target": args.target,
        "echo_port": args.echo_port,
        "ble": args.ble_addr or "auto",
        "expect_mss": args.expect_mss,
        "duration_s": round(elapsed, 1),
        "total": total,
        "failed": failed,
        "skipped": skipped,
        "tests": results,
    }, indent=2))
    print(f"report: {report}")

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
