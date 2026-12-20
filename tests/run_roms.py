"""Run external N64 conformance ROMs, or score their native IS-Viewer logs."""
import argparse
import csv
import re
import subprocess
import sys
from collections import Counter
from pathlib import Path


def accu_results(log):
    # Default Start selections, keyed by batch size.
    default_skips = {1318: 247, 1438: 261}
    batch = re.search(r"ACCU64/1 BEGIN (\d+) (\d+)\s*\n(.*?)ACCU64/1 END \1\b", log, re.S)
    if not batch or int(batch[2]) not in default_skips or log.count("ACCU64/1 BEGIN ") != 1:
        raise ValueError("missing, incomplete or unexpected Accu64 batch")
    rows = []
    for number, kind, detail in re.findall(r"ACCU64/1 (\d+) (\w+) (.*)", batch[3]):
        if kind in {"TIMING", "TIMING_MATCH"}:
            value, lo, hi, _, _, name = detail.split(None, 5)
            result = "pass" if int(lo) <= int(value) <= int(hi) else "timing"
        else:
            value, lo, hi, name = detail.split(None, 3)
            if kind == "SKIPPED":
                allowed = value in {"00100000", "00040000", "00080000", "00000801"}
                result = "default skip" if allowed else "error"
            else:
                result = {"MATCH": "pass", "EXPECTED": "pass", "DIFFERENT": "different",
                          "OBSERVED": "observed"}.get(kind, "error")
        rows.append((result, number, name, kind, value, lo, hi))
    if len(rows) != int(batch[2]) or len({row[1] for row in rows}) != len(rows):
        raise ValueError("missing or duplicate Accu64 results")
    if sum(row[0] == "default skip" for row in rows) != default_skips[len(rows)]:
        raise ValueError("unexpected Accu64 default selection")
    if len(rows) == 1438:
        reported = re.findall(r"ACCU64/1 FAILURE (\d+) (\d+) \w+ (\w+)", log)
        errors = [(batch[1], row[1], row[3]) for row in rows
                  if row[0] in {"error", "different", "timing"}]
        if Counter(reported) != Counter(errors):
            raise ValueError("Accu64 failure records disagree with batch results")
    return ("result", "id", "test", "status", "value", "lower", "upper"), rows


def bench_results(log):
    rows = []
    # Systembench e4ea4d1 applies absolute tolerance before percentage bands.
    for block in log.split("IS64: *** ")[1:]:
        name = block.splitlines()[0]
        expected = re.search(r"Expected:\s+(\d+) (\w+) cycles", block)
        found = re.search(r"Found:\s+(-?\d+) (\w+) cycles", block)
        tolerance = {"CPU": 1, "RCP": 2, "COP0": 0}
        if (not expected or not found or expected[2] != found[2] or
                found[2] not in tolerance or int(expected[1]) <= 0):
            raise ValueError(f"invalid measurement for {name}")
        error = abs(int(found[1]) - int(expected[1]))
        pct = 100 * error / int(expected[1])
        result = "best"
        if error > tolerance[found[2]] and pct >= 0.2:
            result = next((f"<{band}%" for band in (5, 10, 30) if pct < band), "failed")
        rows.append((result, name, found[2], found[1], expected[1], round(pct, 3)))
    if len(rows) != 104 or "IS64: Benchmarks done" not in log:
        raise ValueError("incomplete Systembench run")
    return ("result", "benchmark", "unit", "found", "expected", "absolute_error_pct"), rows


def system_results(log, full):
    expected = {"Base": 4663}
    if full:
        expected.update({"Timing": 1630, "Cycle": 13, "CP0-hazards": 5})
    groups = re.findall(r"([\w-]+): Failed (\d+) of (\d+) tests", log)
    if len(groups) != len(expected) or {name: int(n) for name, _, n in groups} != expected:
        raise ValueError("missing or unexpected n64-systemtest groups")
    rows = [("failed" if int(failed) else "pass", name, failed, n)
            for name, failed, n in groups]
    return ("result", "group", "failed", "total"), rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, help="rom_runner executable. Omit to read logs")
    parser.add_argument("--out", type=Path, default=Path("build/rom-tests"))
    suites = ("accu", "bench", "base", "full")
    for suite in suites:
        parser.add_argument("--" + suite, type=Path, metavar="PATH", help="ROM or log file")
    args = parser.parse_args()
    if not any(getattr(args, suite) for suite in suites):
        parser.error("provide at least one suite")
    args.out.mkdir(parents=True, exist_ok=True)
    status = 0
    for suite in suites:
        path = getattr(args, suite)
        if not path:
            continue
        try:
            if args.runner:
                rom, path = path.resolve(strict=True), args.out / (suite + ".log")
                if rom == path.resolve():
                    raise ValueError("input and output must be different files")
                print(f"Running {suite} from {rom}", flush=True)
                with path.open("wb") as log:
                    subprocess.run([args.runner.resolve(), suite, rom], stdout=log,
                                   check=True, timeout=900)
            log = path.read_text(encoding="utf-8", errors="replace")
            if suite == "accu":
                header, rows = accu_results(log)
            elif suite == "bench":
                header, rows = bench_results(log)
            else:
                header, rows = system_results(log, suite == "full")
            with (args.out / (suite + ".csv")).open("w", newline="", encoding="utf-8") as out:
                writer = csv.writer(out)
                writer.writerow(header)
                writer.writerows(rows)
            if suite in ("base", "full"):
                failed = sum(int(row[2]) for row in rows)
                print(f"{suite} failed {failed} of {sum(int(row[3]) for row in rows)}")
            else:
                counts = Counter(row[0] for row in rows)
                failed = sum(counts[key] for key in ("error", "different", "timing", "failed"))
                print(suite, dict(counts), "failures", failed)
            if failed:
                status = max(1, status)
        except (ValueError, OSError, subprocess.SubprocessError) as exc:
            print(f"{suite} could not be verified. {exc}", file=sys.stderr)
            status = 2
    return status


if __name__ == "__main__":
    sys.exit(main())
