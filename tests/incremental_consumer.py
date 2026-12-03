"""CLI consumer with measured transfer bodies (no behavioral verdicts)."""
import json
import os
from pathlib import Path
import sys
from contextlib import contextmanager
import tracemalloc

tracemalloc.start()
if os.environ.get("DML_INCREMENTAL_SDK_URL"):
    import boto3
    from botocore.config import Config
    from botocore.httpsession import URLLib3Session
    from urllib.parse import urlsplit
    original_client, original_send = boto3.client, URLLib3Session.send
    url = os.environ["DML_INCREMENTAL_SDK_URL"]
    def local_client(service, **kwargs):
        if service != "s3":
            raise RuntimeError("fixture only permits S3")
        config = kwargs.pop("config")
        if not config.ignore_configured_endpoint_urls:
            raise RuntimeError("configured endpoints must be disabled")
        config = config.merge(Config(s3={"addressing_style": "path"}, proxies={}))
        return original_client(service, **kwargs, config=config, endpoint_url=url,
                               aws_access_key_id="fixture-key", aws_secret_access_key="fixture-secret")
    def local_send(session, request):
        if urlsplit(request.url).netloc != urlsplit(url).netloc:
            raise RuntimeError("fixture forbids SDK egress")
        return original_send(session, request)
    boto3.client, URLLib3Session.send = local_client, local_send

from daggerml import incremental_sync as app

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
    def __getattr__(self, name):
        return getattr(self.endpoint, name)
    def put(self, kind, digest, size, source):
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
if os.environ.get("DML_INCREMENTAL_HIDE_CAPABILITY"):
    delattr(app.core, "txn_export_record_file")

try:
    result = app.main(sys.argv[1:])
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
