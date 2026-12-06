"""Native-free golden DMLL files for core replay; no runtime API calls.

The record bytes live in Quint's retention fixture. Setup frames those fixed
bytes, never asks DML to export/encode a closure or learns expectations from it.
"""
from pathlib import Path
import re
import struct


def retention_streams():
    source = (Path(__file__).resolve().parents[1] / "spec" / "retention_fixture.qnt").read_text()
    records = {}
    for name, kind, tag, identifier, packed in re.findall(
            r'pure val (\w+): Record = \{\s*kind: "(\w+)", tag: "(\d+)", id: "([0-9a-f]+)",'
            r'\s*key: "[0-9a-f]+",\s*packed: "([0-9a-f]+)"', source):
        del kind
        records[name] = (int(tag), bytes.fromhex(identifier), bytes.fromhex(packed))
    base = ["baseDatum", "baseNode", "baseDag", "baseTree", "base"]
    selected = base + ["selectedDatum", "selectedNode", "selectedDag", "selectedTree", "selected"]
    result = selected + ["outputDatum", "outputNode", "implementationDatum", "implementationNode",
                         "resultDag", "resultTree", "result"]
    streams = {}
    for name, order in (("base", base), ("selected", selected), ("result", result)):
        frames = [struct.pack("<HHI16s", records[key][0], 0, len(records[key][2]), records[key][1])
                  + records[key][2] for key in order]
        streams[f"retention-{name}"] = struct.pack("<4sI16sQ", b"DMLL", 1, records[name][1], len(order)) + b"".join(frames)
    return streams
