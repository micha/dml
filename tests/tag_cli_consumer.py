"""Observe actual public CLI payload IO; no behavioral assertions."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import sys

from daggerml import _incremental_sync as app
from daggerml.cli import main

transfers = []
original = app.endpoint


class Observed:
    def __init__(self, endpoint):
        self.endpoint = endpoint

    def __getattr__(self, name):
        return getattr(self.endpoint, name)

    def put(self, kind, digest, size, stream):
        result = self.endpoint.put(kind, digest, size, stream)
        transfers.append({"op": "put", "kind": kind, "size": size})
        return result

    def get(self, kind, digest, stream, size=None):
        result = self.endpoint.get(kind, digest, stream, size)
        transfers.append({"op": "get", "kind": kind, "size": result})
        return result


@contextmanager
def endpoint(*args, **kwargs):
    with original(*args, **kwargs) as remote:
        yield Observed(remote)


app.endpoint = endpoint
try:
    result = main(sys.argv[1:])
finally:
    Path(os.environ["DML_TAG_CLI_REPORT"]).write_text(json.dumps(transfers), encoding="ascii")
raise SystemExit(result)
