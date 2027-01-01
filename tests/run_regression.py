#!/usr/bin/env python3
"""Entry point for the hardware regression suite.

    python tests/run_regression.py                  # all hardware paths, no legacy script
    python tests/run_regression.py --layer ble      # BLE-ETH only
    python tests/run_regression.py --layer ncm -v   # CDC-NCM only, verbose
    python tests/run_regression.py --layer ota      # OTA protocol over USB CDC
    python tests/run_regression.py --with-legacy    # + tests/test_tunnel_full.py
    python tests/run_regression.py --list           # what would run

Every run writes two reports side by side, default `tests/logs/`:

  regression-<stamp>.md    the one to read, attach to a ticket, or paste into a
                           review: verdict, per-layer table, failures with the
                           device's own numbers, skips with their reason, and a
                           delta against the previous run of the same layer.
  regression-<stamp>.json  the same facts as data, for diffing two runs or
                           feeding a dashboard.

The suite needs the bench: the board on air and (for `ncm`) the host NCM
interface up. Without them the tests skip rather than fail — a skip is not a
pass, and both reports print the two separately.
"""
from __future__ import annotations

import argparse
import importlib.metadata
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
GROUP_ORDER = ("formula", "ble", "ncm", "ota", "legacy")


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
        "ota": "ota or formula",
        "all": None,
    }[layer]
    if with_legacy:
        return base
    return f"({base}) and not full" if base else "not full"


def parse_junit(path: pathlib.Path) -> list[dict]:
    """Per-test outcomes, with the full failure text kept for the report."""
    tree = ET.parse(path)
    out = []
    for case in tree.iter("testcase"):
        status = "passed"
        detail = ""
        for child in case:
            tag = child.tag
            if tag in ("failure", "error"):
                status = "failed" if tag == "failure" else "error"
                detail = _failure_text((child.get("message") or "").strip(),
                                       (child.text or "").strip())
            elif tag == "skipped":
                status = "skipped"
                detail = (child.get("message") or "").strip()
        out.append({
            "file": case.get("file", ""),
            "classname": case.get("classname", ""),
            "name": case.get("name", ""),
            "time": float(case.get("time") or 0.0),
            "status": status,
            "detail": detail,
        })
    return out


def _failure_text(message: str, body: str, keep: int = 24) -> str:
    """The assertion the test wrote, without pytest's re-printed source.

    The useful part of a failure is the message the test author wrote — it
    carries the device's own numbers (`win_max=2920, expected 2614`). The
    traceback only says which `assert` line produced it, which the test name
    already says, so the `E   ` block is what the report keeps.
    """
    raised = [line[4:] for line in body.splitlines() if line.startswith("E   ")]
    if raised:
        return "\n".join(raised[:keep]).strip()
    return (message or body)[:4000].strip()


def layer_of(entry: dict) -> str:
    # junitxml may leave `file` empty and only fill `classname`; use both.
    name = f"{entry['file']} {entry['classname']} {entry['name']}"
    # Grouped by what the test needs, not by which file it sits in: the DHCP
    # lease-parser checks live with the NCM link tests but are `formula`-marked
    # and run without hardware.
    if ("window_tables" in name or "lease_parser" in name
            or "build_config" in name or "ota_contract" in name):
        return "formula"
    if "ota_protocol" in name:
        return "ota"
    if "ncm" in name:
        return "ncm"
    if "full_suite" in name:
        return "legacy"
    return "ble"


def find_previous(dirs: set[pathlib.Path], meta: dict, current: pathlib.Path) -> tuple[pathlib.Path, dict] | None:
    """Newest earlier report of the same layer, for the delta section.

    Comparing an `ncm` run against an `all` run would fill the report with "not
    run this time" noise, so the layer and the legacy flag have to match.
    """
    best: tuple[pathlib.Path, dict] | None = None
    for directory in dirs:
        for path in directory.glob("regression-*.json"):
            if path.resolve() == current.resolve():
                continue
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                continue
            if data.get("layer") != meta["layer"]:
                continue
            if bool(data.get("with_legacy")) != bool(meta["with_legacy"]):
                continue
            if best is None or path.stat().st_mtime > best[0].stat().st_mtime:
                best = (path, data)
    return best


def _cell(text: str, limit: int = 90) -> str:
    flat = " ".join(str(text).split()).replace("|", "\\|")
    return flat if len(flat) <= limit else flat[: limit - 1] + "…"


def _status_word(status: str) -> str:
    return {"passed": "pass", "failed": "**FAIL**", "error": "**ERROR**",
            "skipped": "skip"}[status]


def render_markdown(results: list[dict], meta: dict,
                    previous: tuple[pathlib.Path, dict] | None) -> str:
    """One page: verdict, per-layer table, what changed, failures, skips, detail."""
    groups: dict[str, list[dict]] = {}
    for entry in results:
        groups.setdefault(layer_of(entry), []).append(entry)

    total = len(results)
    failed = sum(1 for e in results if e["status"] in ("failed", "error"))
    skipped = sum(1 for e in results if e["status"] == "skipped")
    passed = total - failed - skipped
    verdict = "FAIL" if failed else "PASS"

    out: list[str] = []
    out.append("# Regression report: BLE-ETH, USB-CDC-NCM and OTA")
    out.append("")
    tail = ""
    if skipped:
        tail = f", {skipped} skipped" + (" (a skip is not a pass)" if not failed else "")
    out.append(f"**{verdict}** — {passed} passed, {failed} failed{tail} "
               f"in {meta['duration_s']} s")
    out.append("")

    pytest_version = "?"
    try:
        pytest_version = importlib.metadata.version("pytest")
    except importlib.metadata.PackageNotFoundError:
        pass
    out.append("| | |")
    out.append("|---|---|")
    out.append(f"| When | {meta['when'].replace('T', ' ')} |")
    out.append(f"| Layer | `{meta['layer']}`, legacy script "
               f"{'**yes**' if meta['with_legacy'] else 'no'} |")
    out.append(f"| Target | {meta['target']}:{meta['echo_port']} (ssh `{meta['ssh']}`) |")
    out.append(f"| Board | `{meta['ble']}` |")
    out.append(f"| Peer MSS | {meta['expect_mss'] if meta['expect_mss'] != '0' else 'read from the device'} |")
    out.append(f"| Host | python {meta['python']}, pytest {pytest_version} |")
    if meta.get("filter"):
        out.append(f"| Filter | `-k {meta['filter']}` — partial run, not the full layer |")
    out.append("")

    out.append("## Per layer")
    out.append("")
    out.append("| Layer | Passed | Skipped | Failed | Time (s) |")
    out.append("|---|---:|---:|---:|---:|")
    for group in GROUP_ORDER:
        entries = groups.get(group) or []
        if not entries:
            continue
        ok = sum(1 for e in entries if e["status"] == "passed")
        skip = sum(1 for e in entries if e["status"] == "skipped")
        bad = len(entries) - ok - skip
        seconds = sum(e["time"] for e in entries)
        out.append(f"| `{group}` | {ok} | {skip} | {bad} | {seconds:.1f} |")
    out.append(f"| **total** | **{passed}** | **{skipped}** | **{failed}** | "
               f"**{meta['duration_s']:.1f}** |")
    out.append("")

    if meta.get("filter"):
        out.append("## Against the previous run")
        out.append("")
        out.append("Not computed: a `-k` run covers a slice of the suite, so a delta "
                   "would compare part of a run against a whole one and report every "
                   "deselected test as \"not run\". The next unfiltered run of this "
                   "layer carries the comparison.")
        out.append("")
    elif previous is not None:
        out.extend(_delta_section(results, meta, previous))
    else:
        out.append("## Against the previous run")
        out.append("")
        out.append(f"No earlier `{meta['layer']}` report in `{meta['report_dir']}` "
                   f"to compare against — this is the baseline.")
        out.append("")

    bad = [e for e in results if e["status"] in ("failed", "error")]
    out.append("## Failures")
    out.append("")
    if not bad:
        out.append("None.")
        out.append("")
    else:
        for entry in bad:
            out.append(f"### `{entry['name']}`")
            out.append("")
            out.append(f"`{entry['classname']}` — {entry['time']:.2f} s")
            out.append("")
            if entry["detail"]:
                out.append("```")
                out.append(entry["detail"])
                out.append("```")
            else:
                out.append("_pytest reported a failure with no message; run with "
                           "`-v` for the traceback._")
            out.append("")

    skips = [e for e in results if e["status"] == "skipped"]
    out.append("## Skips")
    out.append("")
    if not skips:
        out.append("None.")
    else:
        out.append("| Test | Reason |")
        out.append("|---|---|")
        for entry in skips:
            out.append(f"| `{entry['name']}` | {_cell(entry['detail'] or 'no reason given', 140)} |")
    out.append("")

    if results and max(e["time"] for e in results) >= 1.0:
        slowest = sorted(results, key=lambda e: e["time"], reverse=True)[:5]
        out.append("## Slowest")
        out.append("")
        out.append("| Test | Time (s) |")
        out.append("|---|---:|")
        for entry in slowest:
            out.append(f"| `{entry['name']}` | {entry['time']:.1f} |")
        out.append("")

    out.append("## All tests")
    out.append("")
    out.append("| # | Layer | Test | Result | Time (s) |")
    out.append("|---:|---|---|---|---:|")
    index = 0
    for group in GROUP_ORDER:
        for entry in groups.get(group) or []:
            index += 1
            out.append(f"| {index} | `{group}` | `{entry['name']}` | "
                       f"{_status_word(entry['status'])} | {entry['time']:.2f} |")
    for group, entries in groups.items():
        if group in GROUP_ORDER:
            continue
        for entry in entries:
            index += 1
            out.append(f"| {index} | `{group}` | `{entry['name']}` | "
                       f"{_status_word(entry['status'])} | {entry['time']:.2f} |")
    out.append("")

    out.append("## Reproduce")
    out.append("")
    out.append("```")
    out.append(meta["command"])
    out.append("```")
    out.append("")
    return "\n".join(out)


def _delta_section(results: list[dict], meta: dict,
                   previous: tuple[pathlib.Path, dict]) -> list[str]:
    path, before = previous
    now = {(e["classname"], e["name"]): e for e in results}
    then = {(e["classname"], e["name"]): e for e in before.get("tests", [])}

    def broke(entry: dict) -> bool:
        return entry["status"] in ("failed", "error")

    new_failures = [v for k, v in now.items() if broke(v) and not broke(then.get(k, {"status": "passed"}))]
    still_failing = [v for k, v in now.items() if broke(v) and broke(then.get(k, {"status": "passed"}))]
    fixed = [v for k, v in now.items() if not broke(v) and k in then and broke(then[k])]
    vanished = [v for k, v in then.items() if k not in now]
    vanished_bad = [v for v in vanished if broke(v)]
    added = [v for k, v in now.items() if k not in then]
    partial = len(now) != len(then)

    out = ["## Against the previous run", ""]
    out.append(f"`{path.name}` — {before.get('when', '?').replace('T', ' ')}, "
               f"{before.get('total', '?')} tests, "
               f"{before.get('failed', '?')} failed, "
               f"{before.get('skipped', '?')} skipped, "
               f"{before.get('duration_s', '?')} s")
    out.append("")
    out.append("| | Count |")
    out.append("|---|---:|")
    out.append(f"| New failures | {len(new_failures)} |")
    out.append(f"| Still failing | {len(still_failing)} |")
    out.append(f"| Fixed since then | {len(fixed)} |")
    out.append(f"| Added tests | {len(added)} |")
    out.append(f"| Not run this time | {len(vanished)}{' (all passing then)' if vanished and not vanished_bad else ''} |")
    out.append("")
    if partial:
        out.append(f"Partial comparison: the two runs do not cover the same tests "
                   f"({len(now)} here, {len(then)} then), so only the names in both "
                   f"are compared and the timing line is omitted.")
        out.append("")

    for title, entries in (("New failures", new_failures),
                           ("Still failing", still_failing),
                           ("Fixed", fixed),
                           ("Tests that failed last time and did not run now", vanished_bad)):
        if not entries:
            continue
        out.append(f"**{title}**")
        out.append("")
        for entry in entries:
            out.append(f"- `{entry['name']}`")
        out.append("")

    if not partial and before.get("duration_s"):
        delta = float(meta["duration_s"]) - float(before["duration_s"])
        out.append(f"Wall clock {meta_delta(delta)} versus that run. The suite is "
                   f"bench-time bound — the 8 MiB echo and the SYN window dominate — "
                   f"so a swing here is usually the target or the radio, not the firmware.")
        out.append("")
    return out


def meta_delta(seconds: float) -> str:
    sign = "+" if seconds >= 0 else "-"
    return f"{sign}{abs(seconds):.0f} s"


def write_json(path: pathlib.Path, meta: dict, results: list[dict]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = dict(meta)
    payload.pop("command", None)
    payload.pop("report_dir", None)
    payload.update({
        "total": len(results),
        "failed": sum(1 for e in results if e["status"] in ("failed", "error")),
        "skipped": sum(1 for e in results if e["status"] == "skipped"),
        "tests": results,
    })
    path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n",
                    encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--layer", choices=["ble", "ncm", "ota", "all"], default="all")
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
    ap.add_argument("--report", default=None,
                    help="JSON report path (default tests/logs/regression-<stamp>.json)")
    ap.add_argument("--report-md", default=None,
                    help="Markdown report path (default: same stem as the JSON)")
    ap.add_argument("--no-report", action="store_true", help="console only")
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
    junit = None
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

    if not junit.exists() or junit.stat().st_size == 0:
        # Collection error before any test ran (bad marker, import error): the
        # exit code is the only signal, and pretending otherwise would write a
        # "0 tests, PASS" report.
        print(f"\nno report: pytest produced no results (exit {proc.returncode})",
              file=sys.stderr)
        return proc.returncode or 1

    results = parse_junit(junit)
    junit.unlink(missing_ok=True)
    if not results:
        # A `-k` that matches nothing exits 0 in pytest. A "0 tests, PASS"
        # report would be worse than no report.
        print("\nno test matched; nothing ran, nothing to report", file=sys.stderr)
        return proc.returncode or 2

    stamp = time.strftime("%Y%m%d-%H%M%S")
    report_json = pathlib.Path(args.report) if args.report else LOGS / f"regression-{stamp}.json"
    report_md = pathlib.Path(args.report_md) if args.report_md else report_json.with_suffix(".md")

    meta = {
        "when": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "layer": args.layer,
        "with_legacy": args.with_legacy,
        "target": args.target,
        "echo_port": args.echo_port,
        "ble": args.ble_addr or "auto",
        "expect_mss": args.expect_mss,
        "ssh": args.ssh,
        "python": sys.version.split()[0],
        "duration_s": round(elapsed, 1),
        "filter": args.expr,
        "report_dir": str(report_json.parent),
        "command": " ".join(["python", "tests/run_regression.py",
                             f"--layer {args.layer}"]
                            + (["--with-legacy"] if args.with_legacy else [])
                            + ([f"--ble-addr {args.ble_addr}"] if args.ble_addr else [])
                            + ([f'-k "{args.expr}"'] if args.expr else [])),
    }

    previous = None if args.no_report else find_previous(
        {LOGS, report_json.parent}, meta, report_json)

    print()
    print("=" * 74)
    print(f"regression: layer={args.layer} legacy={'yes' if args.with_legacy else 'no'} "
          f"target={args.target} ble={args.ble_addr or 'auto'}")
    print("=" * 74)

    groups: dict[str, list[dict]] = {}
    for entry in results:
        groups.setdefault(layer_of(entry), []).append(entry)

    for group in GROUP_ORDER:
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
                print(f"       {entry['detail'].splitlines()[0][:160]}")
        if skip and not bad:
            for entry in entries:
                if entry["status"] == "skipped" and entry["detail"]:
                    print(f"  skip {entry['name']}: {entry['detail'].splitlines()[0][:120]}")

    total = len(results)
    failed = sum(1 for e in results if e["status"] in ("failed", "error"))
    skipped = sum(1 for e in results if e["status"] == "skipped")
    print(f"\ntotal {total}  passed {total - failed - skipped}  "
          f"skipped {skipped}  failed {failed}  ({elapsed:.1f} s)")

    if not args.no_report:
        write_json(report_json, meta, results)
        report_md.write_text(render_markdown(results, meta, previous), encoding="utf-8")
        print(f"report: {report_md}")
        print(f"        {report_json}")

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
