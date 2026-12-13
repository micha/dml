"""Native-free golden DMLL files for core replay; no runtime API calls.

The record bytes live in Quint's retention fixture. Setup frames those fixed
bytes, never asks DML to export/encode a closure or learns expectations from it.
"""
from pathlib import Path
import hashlib
import re
import struct


HEADER = struct.Struct("<4sIIIQ")
FRAME = struct.Struct("<HHI16s")


def receipt_descriptors(updates):
    """Independent test codec; intentionally does not call production helpers."""
    value = bytearray()
    for row in sorted(updates, key=lambda row: (row["kind"] == "tag", row["name"].encode("ascii"))):
        name = row["name"].encode("ascii")
        value += struct.pack("<BBH", int(row["kind"] == "tag"),
                             ("put", "force_put", "delete").index(row["op"]), len(name)) + name
        for field in ("expected", "target"):
            identifier = row[field]
            value += bytes([identifier is not None]) + (bytes.fromhex(identifier) if identifier is not None else bytes(16))
    return bytes(value)


def push_receipt(updates, stream_sha256, created_at=0):
    descriptors = receipt_descriptors(updates)
    return (struct.pack("<4sBBHQ", b"DMLP", 1, 1, len(updates), created_at)
            + hashlib.sha256(descriptors).digest() + bytes.fromhex(stream_sha256) + descriptors)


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
        streams[f"retention-{name}"] = struct.pack("<4sIIIQ", b"DMLL", 1, 1, 0, len(order)) + records[name][1] + b"".join(frames)
    return streams
