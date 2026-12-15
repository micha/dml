"""Run independent fixture configurations with two checkers (one on Windows)."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def cases_for(args):
    cases = [("testcas", args.testcas_exe, separate, False, {}) for separate in (False, True)]
    cases += [("testnative", args.testnative_exe, separate, False, {}) for separate in (False, True)]
    cases += [("testrepo", args.testrepo_exe, True, True, {})]
    cases += [("testcas", args.testcas_exe, False, False, {"gc": False}),
              ("testcas", args.testcas_exe, False, False, {"get_range": False}),
              ("testnative", args.testnative_exe, False, False,
               {"head_delete": False, "tag_delete": False, "force_push": False,
                "receipt_expiry": False, "reachable_recovery": False})]
    return cases


def case_label(index, case):
    backend, _, separate, opaque, options = case
    return (f"case-{index + 1:02d}/{backend}/{'two-target' if separate else 'single-target'}"
            + ("/opaque-repository" if opaque else "")
            + ("/optional-permissions-denied" if options else ""))


def effective_jobs(jobs):
    if type(jobs) is not int or jobs not in (1, 2):
        raise ValueError("jobs must be 1 or 2")
    return 1 if os.name == "nt" else jobs


def run_case(index, case, work, runner):
    backend, executable, separate, opaque, options = case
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
    # Each unchanged deadline begins at checker launch, not queue submission.
    return subprocess.run(command, env=env, capture_output=True, text=True, timeout=240)


def run_cases(cases, work, runner, *, jobs=2):
    failures = []
    with ThreadPoolExecutor(max_workers=effective_jobs(jobs)) as pool:
        futures = [pool.submit(run_case, index, case, work, runner)
                   for index, case in enumerate(cases)]
        # Capture runs in each worker; consume complete results in declaration order.
        for index, (case, future) in enumerate(zip(cases, futures)):
            label = case_label(index, case)
            try:
                result = future.result()
                print(f"{label}: exit {result.returncode}\n{result.stdout}", flush=True)
                if result.returncode:
                    raise RuntimeError(f"exit {result.returncode}: {result.stderr}")
                report = json.loads((work / str(index) / "report.json").read_text())
                if not report["ok"]:
                    raise RuntimeError("report rejected")
            except Exception as error:
                message = f"{label}: {type(error).__name__}: {error}"
                print(message, file=sys.stderr, flush=True)
                failures.append(message)
    # All checkers have finished before failure propagation or temporary cleanup.
    if failures:
        raise RuntimeError("adapter conformance failed:\n" + "\n".join(failures))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--testrepo-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--testnative-exe", type=Path, required=True)
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2,
                        help="checker subprocesses (default: 2; always 1 on Windows)")
    args = parser.parse_args(argv)
    runner = Path(__file__).with_name("check_remote_adapter.py").resolve()
    with TemporaryDirectory(prefix="dml-black-box-fixtures-") as temporary:
        work = Path(temporary).resolve(strict=True)
        run_cases(cases_for(args), work, runner, jobs=args.jobs)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
