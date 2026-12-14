"""Run the reusable black-box checker against portable executable fixtures."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--testrepo-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--testnative-exe", type=Path, required=True)
    args = parser.parse_args()
    runner = Path(__file__).with_name("check_remote_adapter.py").resolve()
    with TemporaryDirectory(prefix="dml-black-box-fixtures-") as temporary:
        work = Path(temporary).resolve(strict=True)
        cases = [("testcas", args.testcas_exe, separate, False, {}) for separate in (False, True)]
        cases += [("testnative", args.testnative_exe, separate, False, {}) for separate in (False, True)]
        cases += [("testrepo", args.testrepo_exe, True, True, {})]
        cases += [("testcas", args.testcas_exe, False, False, {"gc": False}),
                  ("testcas", args.testcas_exe, False, False, {"get_range": False}),
                  ("testnative", args.testnative_exe, False, False,
                   {"head_delete": False, "tag_delete": False, "force_push": False,
                    "receipt_expiry": False, "reachable_recovery": False})]
        for index, (backend, executable, separate, opaque, options) in enumerate(cases):
            directory = work / str(index)
            directory.mkdir()
            fixture = "remote_adapter_native_fixture.py" if backend == "testnative" else "remote_adapter_fixture.py"
            env = {**os.environ, "DML_TEST_ADAPTER_PYTHON": sys.executable,
                   "DML_TEST_ADAPTER_FIXTURE": str(Path(__file__).with_name(fixture).resolve())}
            command = [sys.executable, "-B", str(runner), "--backend", backend,
                       "--executable", str(executable.resolve()),
                       "--target-json", json.dumps({"directory": str(directory / "workflow")}),
                       "--runtime-option", 'session_secret="first-ephemeral-secret"',
                       "--alt-runtime-option", 'session_secret="changed-ephemeral-secret"',
                       "--json", "--report", str(directory / "report.json")]
            if separate:
                command += ["--wire-target-json", json.dumps({"directory": str(directory / "wire")})]
            if opaque:
                command.append("--opaque-repository")
            for key, value in options.items():
                command += ["--runtime-option", key + "=" + json.dumps(value),
                            "--alt-runtime-option", key + "=" + json.dumps(value)]
            result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=240)
            label = f"{backend}/{'two-target' if separate else 'single-target'}" + ("/optional-permissions-denied" if options else "")
            print(f"{label}: exit {result.returncode}\n{result.stdout}", flush=True)
            if result.returncode:
                raise RuntimeError(f"{label}: {result.stderr}")
            report = json.loads((directory / "report.json").read_text())
            if not report["ok"]:
                raise RuntimeError(f"{label}: report rejected")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
