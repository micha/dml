"""Audit Meson's complete configured inventory and exact CI slice execution."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess


def partition(inventory, slices):
    if not inventory or len(inventory) != len(set(inventory)):
        raise AssertionError("empty or duplicate configured test inventory")
    if not 1 <= slices <= min(16, len(inventory)):
        raise AssertionError("slice count out of bounds")
    return [inventory[index::slices] for index in range(slices)]


def verify_results(expected, rows):
    names = [row["name"] for row in rows]
    if Counter(names) != Counter(expected):
        raise AssertionError(f"test inventory mismatch: missing={sorted((Counter(expected) - Counter(names)).elements())}, "
                             f"extra={sorted((Counter(names) - Counter(expected)).elements())}")
    if any(row["result"] != "OK" for row in rows):
        raise AssertionError("every selected test must complete OK; skips/failures are not passing")


def verify_shards(reports):
    if len(reports) != 2:
        raise AssertionError("both Windows shard reports are required")
    inventory = reports[0]["inventory"]
    expected_partitions = partition(inventory, 2)
    seen = set()
    for report in reports:
        if report["inventory"] != inventory or report["partitions"] != expected_partitions or not report["verified"]:
            raise AssertionError("shard reports must attest the identical full inventory and verified partition")
        number = {"1/2": 0, "2/2": 1}.get(report["slice"])
        if number is None or number in seen or report["expected"] != expected_partitions[number]:
            raise AssertionError("missing, duplicate or overlapping shard selection")
        verify_results(report["expected"], report["results"])
        seen.add(number)
    if seen != {0, 1}:
        raise AssertionError("incomplete Windows shard union")
    return len(inventory)


def listing(build, slice_=None):
    command = ["meson", "test", "-C", str(build), "--no-rebuild", "--list"]
    if slice_:
        command.extend(["--slice", slice_])
    return subprocess.check_output(command, text=True, timeout=30).splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--build-dir", type=Path)
    mode.add_argument("--verify-shards", type=Path)
    parser.add_argument("--slice", default="1/1")
    parser.add_argument("--verify-log", action="store_true")
    args = parser.parse_args()
    if args.verify_shards:
        reports = [json.loads(path.read_text()) for path in sorted(args.verify_shards.rglob("ci-inventory.json"))]
        count = verify_shards(reports)
        print(f"Windows aggregate: {count}/{count} configured tests verified exactly once across both shards")
        return
    match = re.fullmatch(r"([1-9][0-9]*)/([1-9][0-9]*)", args.slice)
    if not match:
        parser.error("slice must be INDEX/COUNT")
    index, count = map(int, match.groups())
    inventory = listing(args.build_dir)
    slices = partition(inventory, count)
    if not 1 <= index <= count:
        parser.error("slice index out of bounds")
    # Cross-check the actual Meson selection, not merely our partition formula.
    for number, expected in enumerate(slices, 1):
        actual = listing(args.build_dir, f"{number}/{count}") if count > 1 else inventory
        if actual != expected:
            raise AssertionError("Meson slice selection differs from the audited exact partition")
    report = {"slice": args.slice, "inventory": inventory, "partitions": slices,
              "expected": slices[index - 1], "verified": False}
    if args.verify_log:
        rows = [json.loads(line) for line in (args.build_dir / "meson-logs/testlog.json").read_text().splitlines()]
        verify_results(report["expected"], rows)
        report.update(verified=True, results=[{"name": row["name"], "result": row["result"],
                                             "duration": row["duration"]} for row in rows])
    path = args.build_dir / "meson-logs/ci-inventory.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"CI inventory {args.slice}: {len(report['expected'])}/{len(inventory)} tests; "
          f"exact disjoint partition; verified={report['verified']}")


if __name__ == "__main__":
    main()
