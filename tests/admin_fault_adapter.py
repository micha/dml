"""Test-only subprocess bridge to the instrumented native administration owner."""

from contextlib import contextmanager
import json
import os
import struct
import subprocess
from unittest.mock import patch

from daggerml import core


@contextmanager
def partial_cleanup(*, interrupt=False):
    driver = os.environ.get("DML_ADMIN_TEST_DRIVER")
    if not driver:
        raise RuntimeError("DML_ADMIN_TEST_DRIVER must name the instrumented native admin test binary")

    def invoke(path, kind, expected, quiescent, include_unresolved):
        result = subprocess.run([driver, "--fault-cleanup",
            "staging" if kind == core.ADMIN_STAGING else "caller", os.fspath(path), expected,
            "interrupt" if interrupt else "unlink"], capture_output=True, text=True, check=True)
        observed = json.loads(result.stdout)
        if observed["status"] != "storage_error" or not observed["reinspection_required"]:
            raise AssertionError(observed)
        if interrupt:
            raise KeyboardInterrupt()
        error = core.Error("storage_error", 0, "test-only native partial cleanup")
        error.cleanup_plan = json.dumps(observed["cleanup_plan"]).encode("ascii")
        error.cleanup_result = struct.pack("<QQQQ?", *(observed[name] for name in
            ("removed_states", "removed_files", "removed_directories", "removed_bytes", "reinspection_required")))
        raise error

    with patch.object(core, "admin_cleanup", invoke):
        yield
