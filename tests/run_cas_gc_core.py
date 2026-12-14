"""Observe one-call native GC histories; independent Quint rules judge results."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

ZERO = "0" * 64
METADATA = dict(heads={}, packs={}, profile="dml-cas-packed-v1",
                receipts={}, tags={}, version=1)
TARGET = dict(backend="plugin", label="replay")
ENTRIES = [dict(key="metadata.json", size=89), dict(key="packs/" + ZERO, size=17),
           dict(key="packs/" + "1" * 64, size=19)]


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("ascii")


def token(*, deep=False):
    digest = hashlib.sha256(encoded(dict(profile="dml-cas-gc-v1", target=TARGET,
                                         metadata_etag='"original"', metadata=METADATA, deep=deep)))
    for entry in ENTRIES:
        digest.update(encoded(entry) + b"\n")
    return digest.hexdigest()


def histories():
    prefix = ["snapshot", "open", "snapshot_close"]
    suffix = ["close"]
    return {
        "sweep": [*prefix, "inspect", "free", "no_quiescence", "collect", "free", "info",
                  "key0", "free", "key1", "free", "key2", "finish", "info", "collect", *suffix],
        "deep_sweep": ["snapshot", "open_deep", "snapshot_close", "inspect", "free", "collect", "free", "info", "finish", "info", *suffix],
        "partial": [*prefix, "inspect", "free", "collect", "info", "key0", "free", "key1",
                    "finish", "info", "collect", *suffix],
        "bad_close": [*prefix, "collect", "free", "bad_close", "info", *suffix],
        "stale_token": [*prefix, "stale_token", "info", "finish", *suffix],
        "foreign": [*prefix, "inspect", "free", "collect", "info", "finish", *suffix],
        "badpage": [*prefix, "inspect", "info", "finish", *suffix],
        "stale": [*prefix, "collect", "info", "finish", *suffix],
    }


def observe(executable, name, steps):
    mode = name if name in ("partial", "foreign", "badpage", "stale") else "clean"
    expected_token = token(deep=name == "deep_sweep")
    process = subprocess.run([str(executable.absolute()), mode, expected_token, *steps],
                             check=True, capture_output=True, text=True)
    rows = []
    for line in process.stdout.splitlines():
        row = json.loads(line)
        payload = row.pop("payload") or {}
        row.update(live=payload.get("live", {}).get("count", -1),
                   unreachable=payload.get("unreachable", {}).get("count", -1),
                   collectible=payload.get("collectible", False), token=payload.get("token") or "",
                   result_removed=payload.get("removed", -1),
                   result_bytes=payload.get("removed_bytes", -1))
        rows.append(row)
    return dict(name=name, token=expected_token, attempts=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    observations, traces = [], []
    for name, steps in histories().items():
        observations.append(observe(args.fixture, name, steps))
        traces.append([dict(op=step, args=[]) for step in steps])
    with TemporaryDirectory(prefix="m28-gc-core-") as directory:
        verdicts = evaluate(quint_command(args), args.rules.absolute(), Path(directory).resolve(strict=True), observations)
        check_verdicts(traces, observations, verdicts)
    print(f"CAS GC core: {len(observations)} native histories; {sum(map(len, traces))} one-C-call steps accepted by Quint")


if __name__ == "__main__":
    main()
