"""Replay single-call native DMLF observations; Quint owns state/status verdicts."""
import argparse
import json
from pathlib import Path
from shutil import copyfile
import struct
import subprocess
from tempfile import TemporaryDirectory

from run_histories import (add_quint_arguments, check_verdicts, evaluate,
                           quint_command, read_histories)

# Independent fixed records: empty tree, root commit, and its child commit.
IDS = [bytes.fromhex(value) for value in (
    "3d59a6a9e972e506439764c073478164", "d371ef52cac51307726f79c02f367a56",
    "964f70d29d2e06523c0fded8f1d94528")]
PACKED = [bytes.fromhex(value) for value in (
    "444d4c310100050018000000000000000000000000000000",
    "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000",
    "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56")]
FRAMES = [struct.pack("<HHI16s", kind, 0, len(body), oid) + body
          for kind, body, oid in zip((5, 6, 6), PACKED, IDS)]


def frames(records):
    return struct.pack("<4sIQ", b"DMLF", 1, len(records)) + b"".join(records)


def fixtures(work):
    raw = frames(FRAMES)
    files = {"empty": frames([]), "tree": frames(FRAMES[:1]), "full": raw,
             "delta": frames(FRAMES[1:]), "repeat": frames(FRAMES * 2),
             "forward": frames(FRAMES[1:]), "trailing": raw + b"\0"}
    for name, offset, byte in (("wrong-id", 24, raw[24] ^ 1),
                               ("bad-magic", 0, ord("X")), ("bad-version", 4, 2),
                               ("reserved", 18, 1), ("bad-length", 20, 19)):
        changed = bytearray(raw)
        changed[offset] = byte
        files[name] = bytes(changed)
    for name, data in files.items():
        (work / name).write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    rules = args.rules.absolute()
    with TemporaryDirectory(prefix="dml-frames-replay-") as temporary:
        work = Path(temporary)
        histories = read_histories(quint_command(args), rules.with_name("frames_histories.qnt"),
                                   work / "histories.itf.json", ["init"])
        observations = []
        for index, history in enumerate(histories):
            repository = work / f"repo-{index}"
            inputs = work / f"inputs-{index}"
            inputs.mkdir()
            fixtures(inputs)
            # Filesystem fixture creation is outside the API trace. Each input
            # row dispatches exactly one public C call, including lifecycle calls.
            commands = "".join(f"{r['op']}\t{r['args'][0]}\n" for r in history)
            result = subprocess.run([args.scanner.absolute(), repository, inputs], input=commands,
                                    text=True, capture_output=True, check=True, timeout=90)
            attempts = [json.loads(line) for line in result.stdout.splitlines()]
            if len(attempts) != len(history):
                raise ValueError("native DMLF replay omitted API observations")
            observations.append({"attempts": attempts})
        copyfile(rules.with_name("frames_histories.qnt"), work / "frames_histories.qnt")
        verdicts = evaluate(quint_command(args), rules, work, observations)
        check_verdicts(histories, observations, verdicts)
    print(f"DMLF caller transaction: {sum(len(h) for h in histories)} single-call observations accepted by Quint")


if __name__ == "__main__":
    main()
