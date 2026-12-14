"""Observe packed driver API steps; independent Quint owns every verdict."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
from pack_vectors import encode as encode_pack, FOOTER
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")


# Independent native record vectors, not a production export/planning oracle.
IDS = tuple(bytes.fromhex(value) for value in (
    "3d59a6a9e972e506439764c073478164", "d371ef52cac51307726f79c02f367a56",
    "964f70d29d2e06523c0fded8f1d94528"))
PACKED = tuple(bytes.fromhex(value) for value in (
    "444d4c310100050018000000000000000000000000000000",
    "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000",
    "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56"))
FRAMES = tuple(struct.pack("<HHI16s", kind, 0, len(record), identifier) + record
               for kind, identifier, record in zip((5, 6, 6), IDS, PACKED))
ROOT = IDS[-1].hex()
INTENT = dict(profile="dml-sync-operation-v1", version=1, action="push",
              target=dict(backend="plugin", label="x"), operation_id="packed-replay",
              updates=[dict(kind="head", name="main", op="put", expected=None, target=ROOT)],
              roots=[ROOT], pointers=[], stream_sha256=None, manifest_sha256=None, local=None)
CAPS = dict(protocol="dml-remote-adapter-v1", mode="cas-store", identity="a" * 64,
            checksum="sha256", limits=dict(object_max=2147483648, metadata_max=1048576,
                                           batch_max=256), features=["head_batch", "get_range"])


def histories():
    prefix = ["create", "next", "caps:1", "next", "absent:2", "next", "snapshot:3", "next"]
    finish = ["next", "closed:6", "finish:6", "next", "integrated:7", "next", "destroy"]
    return {
        "push": prefix + ["attempt:4", "created:4", "next", "attempt:5", "published:5"] + finish,
        "existing": prefix + ["attempt:4", "existing:4", "next", "wrongcount:5", "next",
            "available:5", "next", "attempt:6", "published:6", "next", "closed:7",
            "finish:7", "next", "integrated:8", "next", "destroy"],
        "false_cas": prefix + ["attempt:4", "created:4", "next", "attempt:5", "rejected:5",
            "next", "snapshot:6", "next", "closed:7", "finish:7", "next", "destroy"],
        "false_historical": prefix + ["attempt:4", "created:4", "next", "attempt:5", "rejected:5",
            "next", "latest:6", "next", "closed:7", "finish:7", "next", "integrated:8", "next", "destroy"],
        "stage_unknown": prefix + ["attempt:4", "failure:4", "next", "badclose:5", "finish:5", "next", "destroy"],
        "budget_zero": ["create_budget0", "next", "caps:1", "next", "absent:2", "next",
            "snapshot:3", "next", "closed:4", "finish:4", "next", "destroy"],
        "invalid_events": ["create", "next", "badcaps:1", "next", "caps:1", "next", "absent:2",
            "next", "malformed:3", "next", "snapshot:3", "next", "created:4", "next",
            "attempt:4", "created:999", "next", "created:4", "next", "published:5", "next",
            "attempt:5", "published:5"] + finish,
        "missing_index": ["create", "next", "caps:1", "next", "absent:2", "next",
            "catalog:3", "next", "fetch_absent:4", "next", "closed:5", "finish:5", "next", "destroy"],
        "repository_rejects": ["create_repo", "destroy"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    observations, traces = [], []
    with TemporaryDirectory(prefix="packed-driver-core-") as temporary:
        work = Path(temporary).resolve(strict=True)
        (work / "frames.dmlf").write_bytes(struct.pack("<4sIQ", b"DMLF", 1, len(FRAMES)) + b"".join(FRAMES))
        (work / "intent.json").write_bytes(encoded(INTENT))
        (work / "caps.json").write_bytes(encoded(CAPS))
        packed = encode_pack(list(zip((5, 6), IDS[:2], FRAMES[:2])))
        _, _, index_offset, _, record_count, _ = FOOTER.unpack_from(packed, len(packed)-FOOTER.size)
        snapshot = dict(profile="dml-cas-packed-v1", version=1, heads={}, tags={}, receipts={},
                        packs={sha256(packed).hexdigest(): dict(size=len(packed), index_offset=index_offset,
                               index_sha256=sha256(packed[index_offset:]).hexdigest(), records=record_count)})
        source = work / "source"
        fixture = str(args.fixture.absolute())
        subprocess.run([fixture, "fixture", str(source), str(work / "frames.dmlf")], check=True)
        for name, steps in histories().items():
            case = work / name
            (case / "data").mkdir(parents=True)
            (case / "snapshot.json").write_bytes(encoded(snapshot))
            result = subprocess.run([fixture, str(case), str(source), str(work / "intent.json"),
                                     str(work / "caps.json"), *steps], check=True, capture_output=True, text=True)
            rows = [json.loads(line) for line in result.stdout.splitlines()]
            observations.append(dict(name=name, implementation="native", indexOffset=index_offset,
                                     packSize=len(packed), attempts=rows))
            traces.append([dict(op=step, args=[]) for step in steps])
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts(traces, observations, verdicts)
    print(f"Packed sync core: {len(observations)} native histories, {sum(map(len, traces))} one-call steps accepted by Quint")


if __name__ == "__main__":
    main()
