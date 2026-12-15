"""Real-process controls for the portable conformance configuration pool."""
import argparse
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from io import StringIO
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Lock, Thread
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import test_remote_adapter_conformance as driver


def wait_for(predicate, message):
    until = time.monotonic() + 15
    while not predicate():
        if time.monotonic() >= until:
            raise AssertionError(message)
        time.sleep(0.01)


def fixture():
    """A private checker substitute, still launched by the actual run_case."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--backend", required=True)
    parser.add_argument("--executable", required=True)
    parser.add_argument("--target-json", required=True)
    parser.add_argument("--wire-target-json")
    parser.add_argument("--runtime-option", action="append", default=[])
    parser.add_argument("--alt-runtime-option", action="append", default=[])
    parser.add_argument("--opaque-repository", action="store_true")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    options = dict((key, json.loads(value)) for key, _, value in
                   (item.partition("=") for item in args.runtime_option))
    alternate = dict((key, json.loads(value)) for key, _, value in
                     (item.partition("=") for item in args.alt_runtime_option))
    events = Path(options["control_events"])
    index, mode = options["control_index"], options["control_mode"]
    row = {"pid": os.getpid(), "backend": args.backend,
           "executable": args.executable, "target": json.loads(args.target_json),
           "wire_target": json.loads(args.wire_target_json) if args.wire_target_json else None,
           "opaque": args.opaque_repository, "options": options, "alternate": alternate,
           "report": str(args.report), "python": os.environ["DML_TEST_ADAPTER_PYTHON"],
           "fixture": os.environ["DML_TEST_ADAPTER_FIXTURE"]}
    readiness = events / f"ready-{index}.json"
    temporary = events / f"ready-{index}.tmp"
    temporary.write_text(json.dumps(row))
    os.replace(temporary, readiness)
    if mode == "gate":
        wait_for(lambda: (events / f"release-{index}").exists(), "fixture gate was not released")
    elif mode == "timeout":
        time.sleep(60)
    if mode != "missing":
        args.report.write_text("not JSON\n" if mode == "malformed" else
                               json.dumps({"ok": mode != "rejected", "fixture": row}))
    print(f"fixture-stdout-{index}", flush=True)
    print(f"fixture-stderr-{index}", file=sys.stderr, flush=True)
    (events / f"done-{index}").touch()
    return 7 if mode == "nonzero" else 0


class ConfigurationPoolTests(unittest.TestCase):
    def arguments(self):
        return SimpleNamespace(testrepo_exe=Path("opaque-fixture"),
                               testcas_exe=Path("cas-fixture"),
                               testnative_exe=Path("native-fixture"))

    def cases(self, events, modes):
        cases = driver.cases_for(self.arguments())
        return [(backend, executable, separate, opaque,
                 {**options, "control_events": str(events), "control_index": index,
                  "control_mode": mode})
                for index, ((backend, executable, separate, opaque, options), mode)
                in enumerate(zip(cases, modes))]

    def execute(self, cases, work, events, *, jobs=2, coordinate=None, windows=False,
                through_main=False):
        """Observe real children; only the synthetic timeout gets a shorter bound."""
        original_run, original_popen = subprocess.run, subprocess.Popen
        output, diagnostics, errors, records, children = StringIO(), StringIO(), [], [], []
        main_roots = []
        lock = Lock()
        active = peak = 0

        def run(command, **kwargs):
            nonlocal active, peak
            self.assertEqual(kwargs["timeout"], 240)
            self.assertIs(kwargs["capture_output"], True)
            self.assertIs(kwargs["text"], True)
            self.assertEqual(command[:3], [sys.executable, "-B", str(Path(__file__).resolve())])
            options = dict((key, json.loads(value)) for key, _, value in
                           (command[index + 1].partition("=") for index, part in enumerate(command)
                            if part == "--runtime-option"))
            with lock:
                active += 1
                peak = max(peak, active)
                records.append({"command": command, "env": kwargs["env"],
                                "index": options["control_index"]})
            try:
                if options["control_mode"] == "timeout":
                    kwargs["timeout"] = 0.5
                elif options["control_mode"] == "queued":
                    kwargs["timeout"] = 2
                return original_run(command, **kwargs)
            finally:
                with lock:
                    active -= 1
                (events / f"reaped-{options['control_index']}").touch()

        def popen(*args, **kwargs):
            child = original_popen(*args, **kwargs)
            with lock:
                children.append(child)
            return child

        def invoke():
            try:
                if through_main:
                    args = self.arguments()
                    driver.main(["--testrepo-exe", str(args.testrepo_exe),
                                 "--testcas-exe", str(args.testcas_exe),
                                 "--testnative-exe", str(args.testnative_exe), "--jobs", str(jobs)])
                else:
                    driver.run_cases(cases, work, Path(__file__).resolve(), jobs=jobs)
            except BaseException as error:
                errors.append(error)

        original_run_cases = driver.run_cases
        def main_cases(selected, directory, _runner, *, jobs):
            main_roots.append(directory)
            return original_run_cases(selected, directory, Path(__file__).resolve(), jobs=jobs)

        with ExitStack() as stack:
            if through_main:
                stack.enter_context(patch.object(driver, "cases_for", return_value=cases))
                stack.enter_context(patch.object(driver, "run_cases", side_effect=main_cases))
            stack.enter_context(patch.object(driver.subprocess, "run", side_effect=run))
            stack.enter_context(patch.object(driver.subprocess, "Popen", side_effect=popen))
            if windows:
                # Patch only the driver's reference, never pathlib's global os.name.
                stack.enter_context(patch.object(driver, "os", SimpleNamespace(name="nt", environ=os.environ)))
            with redirect_stdout(output), redirect_stderr(diagnostics):
                parent = Thread(target=invoke, daemon=True)
                parent.start()
                try:
                    if coordinate:
                        coordinate()
                finally:
                    # Even a failed assertion releases all fixtures before patch/root teardown.
                    for index in range(len(cases)):
                        (events / f"release-{index}").touch()
                    parent.join(timeout=20)
                    if parent.is_alive():
                        for child in children:
                            if child.poll() is None:
                                child.kill()
                        parent.join(timeout=5)
                self.assertFalse(parent.is_alive(), "pool did not join its children")
        self.assertEqual(active, 0)
        self.assertEqual(len(records), len(cases), "case was dropped after sibling failure")
        self.assertEqual(len(children), len(cases))
        for child in children:
            self.assertIsNotNone(child.returncode, "direct checker was not reaped")
            self.assertTrue(child.stdout.closed and child.stderr.closed)
            if os.name == "nt":
                child._handle.Close()  # This test deliberately retains Popen for its audit.
        return SimpleNamespace(output=output.getvalue(), diagnostics=diagnostics.getvalue(),
                               errors=errors, records=records, children=children, peak=peak,
                               main_roots=main_roots)

    def test_exact_eight_configurations_and_platform_limit(self):
        args = self.arguments()
        self.assertEqual(driver.cases_for(args), [
            ("testcas", args.testcas_exe, False, False, {}),
            ("testcas", args.testcas_exe, True, False, {}),
            ("testnative", args.testnative_exe, False, False, {}),
            ("testnative", args.testnative_exe, True, False, {}),
            ("testrepo", args.testrepo_exe, True, True, {}),
            ("testcas", args.testcas_exe, False, False, {"gc": False}),
            ("testcas", args.testcas_exe, False, False, {"get_range": False}),
            ("testnative", args.testnative_exe, False, False,
             {"head_delete": False, "tag_delete": False, "force_push": False,
              "receipt_expiry": False, "reachable_recovery": False}),
        ])
        for platform, expected in (("posix", 2), ("nt", 1)):
            with patch.object(driver, "os", SimpleNamespace(name=platform)):
                self.assertEqual(driver.effective_jobs(2), expected)
                self.assertEqual(driver.effective_jobs(1), 1)
        for invalid in (0, 3, True, 1.0, None):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                driver.effective_jobs(invalid)

    def test_two_live_children_private_state_and_ordered_reporting(self):
        if os.name == "nt":
            self.skipTest("Windows deliberately retains serial configuration execution")
        with TemporaryDirectory(prefix="dml-conformance-pool-") as temporary:
            root = Path(temporary).resolve()
            work, events = root / "cases", root / "events"
            work.mkdir(); events.mkdir()
            cases = self.cases(events, ["gate", "gate", *["success"] * 6])

            def coordinate():
                wait_for(lambda: all((events / f"ready-{index}.json").exists() for index in (0, 1)),
                         "two checker subprocesses were never active together")
                self.assertFalse((events / "ready-2.json").exists(), "third checker escaped the bound")
                (events / "release-1").touch()
                wait_for(lambda: (events / "reaped-1").exists(), "second child did not finish first")
                self.assertFalse((events / "done-0").exists())

            with patch.dict(os.environ, {"DML_TEST_ADAPTER_PYTHON": "parent-python-sentinel",
                                         "DML_TEST_ADAPTER_FIXTURE": "parent-fixture-sentinel"}):
                before = dict(os.environ)
                result = self.execute(cases, work, events, coordinate=coordinate)
                self.assertEqual(dict(os.environ), before, "parent environment was mutated")
            self.assertEqual(result.errors, [])
            self.assertEqual(result.peak, 2)
            self.assertEqual(len({id(row["env"]) for row in result.records}), 8)
            positions = [result.output.index(f"fixture-stdout-{index}") for index in range(8)]
            self.assertEqual(positions, sorted(positions), "completion order replaced declaration order")
            self.assertEqual(re.findall(r"case-(\d\d)/[^\n]*: exit 0", result.output),
                             [f"{index:02}" for index in range(1, 9)])
            for index, case in enumerate(cases):
                backend, executable, separate, opaque, options = case
                row = json.loads((events / f"ready-{index}.json").read_text())
                self.assertEqual(row["backend"], backend)
                self.assertEqual(row["executable"], str(executable.resolve()))
                self.assertEqual(row["target"], {"directory": str(work / str(index) / "workflow")})
                self.assertEqual(row["wire_target"], {"directory": str(work / str(index) / "wire")} if separate else None)
                self.assertEqual(row["opaque"], opaque)
                self.assertEqual(row["report"], str(work / str(index) / "report.json"))
                self.assertEqual(row["options"], {"session_secret": "first-ephemeral-secret", **options})
                self.assertEqual(row["alternate"], {"session_secret": "changed-ephemeral-secret", **options})
                self.assertEqual(row["python"], sys.executable)
                fixture_name = "remote_adapter_native_fixture.py" if backend == "testnative" else "remote_adapter_fixture.py"
                self.assertEqual(row["fixture"], str(Path(__file__).with_name(fixture_name).resolve()))
        self.assertFalse(root.exists(), "configuration root survived cleanup")

    def test_serial_and_windows_override_run_every_case(self):
        for jobs, windows in ((1, False), (2, True)):
            with self.subTest(jobs=jobs, windows=windows), TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                work, events = root / "cases", root / "events"
                work.mkdir(); events.mkdir()
                result = self.execute(self.cases(events, ["success"] * 8), work, events,
                                      jobs=jobs, windows=windows)
                self.assertEqual(result.errors, [])
                self.assertEqual(result.peak, 1)
                self.assertTrue(all((events / f"done-{index}").exists() for index in range(8)))

    def test_failures_cannot_hide_behind_siblings_or_escape_cleanup(self):
        for mode, diagnostic in (("nonzero", "7"), ("missing", "FileNotFoundError"),
                                 ("rejected", "report rejected"), ("malformed", "JSONDecodeError"),
                                 ("timeout", "TimeoutExpired")):
            with self.subTest(mode=mode), TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                work, events = root / "cases", root / "events"
                work.mkdir(); events.mkdir()
                def coordinate():
                    if os.name != "nt":
                        wait_for(lambda: (events / "reaped-2").exists(), "failure stranded a later sibling")
                        self.assertFalse((events / "done-0").exists(), "held sibling finished prematurely")
                        self.assertTrue(work.exists(), "temporary root removed before sibling join")

                result = self.execute(self.cases(events, ["gate", mode, "success"]), work, events,
                                      coordinate=coordinate)
                self.assertEqual(len(result.errors), 1, "worker failure became success")
                self.assertIsInstance(result.errors[0], RuntimeError)
                self.assertIn("case-02", str(result.errors[0]))
                self.assertIn(diagnostic, str(result.errors[0]))
                self.assertTrue((events / "done-0").exists())
                self.assertTrue((events / "done-2").exists(), "later sibling was not collected")
                for index in (0, 2):
                    self.assertIn(f"fixture-stdout-{index}", result.output)
            self.assertFalse(root.exists(), "failure left the temporary root behind")

    def test_actual_main_cleans_its_root_after_success_and_failure_join(self):
        for first_mode in ("success", "nonzero"):
            with self.subTest(first_mode=first_mode), TemporaryDirectory() as temporary:
                events = Path(temporary).resolve()

                def coordinate():
                    wait_for(lambda: (events / "ready-1.json").exists(), "main's held sibling did not start")
                    if os.name != "nt":
                        wait_for(lambda: (events / "reaped-2").exists(), "main stranded its later sibling")
                    self.assertTrue((events / "done-0").exists())
                    self.assertFalse((events / "done-1").exists())
                    row = json.loads((events / "ready-1.json").read_text())
                    self.assertTrue(Path(row["report"]).parent.parent.exists(),
                                    "main removed its root while a checker was active")

                result = self.execute(self.cases(events, [first_mode, "gate", "success"]),
                                      None, events, coordinate=coordinate, through_main=True)
                self.assertEqual(len(result.main_roots), 1)
                self.assertFalse(result.main_roots[0].exists(), "main leaked its actual temporary root")
                self.assertTrue((events / "done-1").exists())
                self.assertTrue((events / "done-2").exists())
                self.assertEqual(len(result.errors), int(first_mode == "nonzero"))
                if result.errors:
                    self.assertIn("case-01", str(result.errors[0]))
                    self.assertIn("exit 7", str(result.errors[0]))

    def test_queue_wait_does_not_consume_the_launch_timeout(self):
        with TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            work, events = root / "cases", root / "events"
            work.mkdir(); events.mkdir()

            def coordinate():
                wait_for(lambda: (events / "ready-0.json").exists(), "first serial child did not start")
                # Deliberately queue the second child longer than its synthetic
                # two-second launch timeout. This is not a performance assertion.
                time.sleep(2.25)
                self.assertFalse((events / "ready-1.json").exists(), "serial child was not queued")

            result = self.execute(self.cases(events, ["gate", "queued"]), work, events,
                                  jobs=1, coordinate=coordinate)
            self.assertEqual(result.errors, [])
            self.assertEqual(result.peak, 1)
            self.assertTrue((events / "done-1").exists(), "queued checker lost its launch deadline")

    def test_multiple_failures_remain_distinct_and_later_success_runs(self):
        with TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            work, events = root / "cases", root / "events"
            work.mkdir(); events.mkdir()
            result = self.execute(self.cases(events, ["nonzero", "rejected", "success"]), work, events)
            self.assertEqual(len(result.errors), 1)
            self.assertIn("case-01", str(result.errors[0]))
            self.assertIn("case-02", str(result.errors[0]))
            self.assertTrue((events / "done-2").exists())


if __name__ == "__main__":
    if "--backend" in sys.argv:
        raise SystemExit(fixture())
    unittest.main()
