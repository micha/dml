"""CLI consumer with measured transfer bodies (no behavioral verdicts)."""
import json
import os
from pathlib import Path
import sys
from contextlib import contextmanager
import tracemalloc

tracemalloc.start()
from daggerml import _incremental_sync as app
from daggerml.cli import main

records = []
class Counted:
    def __init__(self, stream):
        self.stream, self.count = stream, 0
    def read(self, size=-1):
        value = self.stream.read(size)
        self.count += len(value)
        return value
    def write(self, value):
        count = self.stream.write(value) if self.stream is not None else len(value)
        self.count += count
        return count
    def __getattr__(self, name):
        return getattr(self.stream, name)

class ObservedEndpoint:
    def __init__(self, endpoint):
        self.endpoint = endpoint
        if hasattr(endpoint, "store"):
            original_put, original_get = endpoint.store.put_immutable, endpoint.store.get
            def packed_put(key, size, digest, source):
                counted = Counted(source)
                try: return original_put(key, size, digest, counted)
                finally: records.append({"op": "put", "kind": "packs", "digest": digest, "bytes": counted.count})
            def packed_get(key, destination, limit, **kwargs):
                counted = Counted(destination)
                try: return original_get(key, counted, limit, **kwargs)
                finally: records.append({"op": "get", "kind": "packs", "digest": key.removeprefix("packs/"),
                                          "ranged": "range" in kwargs, "bytes": counted.count})
            endpoint.store.put_immutable, endpoint.store.get = packed_put, packed_get
    def __getattr__(self, name):
        return getattr(self.endpoint, name)
    def put(self, *args):
        if hasattr(self.endpoint, "store"): return self.endpoint.put(*args)
        kind, digest, size, source = args
        counted = Counted(source)
        try:
            return self.endpoint.put(kind, digest, size, counted)
        finally:
            records.append({"op": "put", "kind": kind, "digest": digest, "bytes": counted.count})
    def get(self, kind, digest, destination, size=None):
        counted = Counted(destination)
        try:
            return self.endpoint.get(kind, digest, counted, size)
        finally:
            records.append({"op": "get", "kind": kind, "digest": digest, "bytes": counted.count})

original_endpoint = app.endpoint
@contextmanager
def endpoint(*args, **kwargs):
    with original_endpoint(*args, **kwargs) as remote:
        yield ObservedEndpoint(remote)
app.endpoint = endpoint

try:
    result = main(sys.argv[1:])
finally:
    report = os.environ.get("DML_INCREMENTAL_OBSERVATIONS")
    if report:
        metrics = {"transfers": records, "python_traced_peak": tracemalloc.get_traced_memory()[1]}
        status = Path("/proc/self/status")
        if status.exists():
            for line in status.read_text().splitlines():
                if line.startswith(("VmHWM:", "VmRSS:", "RssAnon:")):
                    name, value, *_ = line.split()
                    metrics[name.rstrip(":") + "_kib"] = int(value)
        Path(report).write_text(json.dumps(metrics))
raise SystemExit(result)
