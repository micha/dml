"""Real-process controls for atomic backend coordination, not sync verdicts."""

from contextlib import ExitStack, redirect_stderr, redirect_stdout
from copy import deepcopy
from io import StringIO
import json
import math
import os
from pathlib import Path
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch


BACKENDS = ("filesystem", "ssh", "testnative", "testcas")
FIXTURE_CONTROLS = (
    "DML_TEST_ADAPTER_FIXTURE", "DML_TEST_ADAPTER_PYTHON", "DML_TEST_PYTHON",
    "DML_TEST_CLI_SSH_FIXTURE", "DML_TEST_CLI_SSH_REPO", "DML_TEST_CLI_SSH_LOG",
    "DML_TEST_CLI_SSH_FAULT", "DML_TEST_CLI_RECEIPT_TTL", "DML_TEST_CLI_ALLOW_GC",
    "DML_TEST_CLI_ALLOW_STAGING", "DML_M4_ADAPTER_TRACE", "DML_M4_MAINTENANCE_FAULT_TRACE",
)


def attempt(backend, label="fixture"):
    # Deliberately not a valid workflow scenario/status: only Quint may decide
    # that. The parent transport validator must accept exact typed observations.
    return {"backend": backend, "label": label, "status": "fixture-status",
            "updates": [], "beforeRefs": [], "afterRefs": [],
            "beforeTracking": [], "afterTracking": [], "beforeReceipts": 0,
            "afterReceipts": 0, "acknowledged": False}


def wait_for(predicate, detail, timeout=8):
    until = time.monotonic() + timeout
    while not predicate():
        if time.monotonic() >= until:
            raise AssertionError(detail)
        time.sleep(.005)


def fixture_worker(backend, events, config):
    events = Path(events)
    mode = config.get("mode", "success")
    descendant = None
    if config.get("descendant"):
        descendant = subprocess.Popen([sys.executable, "-B", "-c",
                                       "import time; time.sleep(60)"])
    import tempfile
    row = {"backend": backend, "pid": os.getpid(), "started": time.monotonic(), "cwd": str(Path.cwd()),
           "group": os.getpgrp() if os.name != "nt" else None,
           "descendant": descendant.pid if descendant else None,
           "temporary": tempfile.gettempdir(), "python": sys.executable,
           "environment": {key: os.environ.get(key) for key in
                           (*FIXTURE_CONTROLS, "TMPDIR", "TEMP", "TMP", "PATH",
                            "PYTHONPATH", "DML_ATOMIC_CONTROL_PRESERVE")}}
    print("fixture-stdout-" + backend, flush=True)
    print("fixture-stderr-" + backend, file=sys.stderr, flush=True)
    pending = events / (backend + ".tmp")
    pending.write_text(json.dumps(row))
    os.replace(pending, events / (backend + ".ready"))
    if config.get("gate"):
        wait_for(lambda: (events / (backend + ".release")).exists(),
                 "fixture release was not supplied", timeout=30)
    if mode == "hang":
        time.sleep(60)
    report = {"backend": backend, "attempts": [attempt(backend)]}
    destination = Path("observations.json")
    if mode == "malformed":
        destination.write_text("not JSON\n")
    elif mode == "duplicate-key":
        destination.write_text('{"backend":' + json.dumps(backend) +
                               ',"backend":' + json.dumps(backend) +
                               ',"attempts":' + json.dumps(report["attempts"]) + '}')
    elif mode != "missing":
        if mode == "duplicate-label":
            report["attempts"].append(deepcopy(report["attempts"][0]))
        elif mode == "foreign-backend":
            report["attempts"][0]["backend"] = "foreign"
        elif mode == "empty":
            report["attempts"] = []
        destination.write_text(json.dumps(report))
    (events / (backend + ".done")).write_text(json.dumps({"finished": time.monotonic()}))
    if descendant and mode != "orphan":
        descendant.terminate()
        descendant.wait(timeout=3)
    return 7 if mode == "nonzero" else 0


# Fixtures intentionally do not import the native binding or runner. Controls
# replace only worker_command, never process creation/cleanup with fake results.
if __name__ == "__main__" and sys.argv[1:2] == ["--fixture-worker"]:
    raise SystemExit(fixture_worker(sys.argv[2], sys.argv[3], json.loads(sys.argv[4])))

import run_atomic_sync as driver


if __name__ == "__main__" and sys.argv[1:2] == ["--fixture-setup-worker"]:
    backend, events, config = sys.argv[2], sys.argv[3], json.loads(sys.argv[4])
    def fixture_workflow(directory, selected, args):
        fixture_worker(selected, events, config)
        return [attempt(selected)]
    driver.workflow = fixture_workflow
    driver.run_worker(Path.cwd(), backend, SimpleNamespace(
        testnative_exe=Path(sys.executable), testcas_exe=Path(sys.executable),
        ssh_exe=Path(sys.executable)))
    raise SystemExit(0)


def live_group(group):
    result = subprocess.run(["ps", "-axo", "pid=,pgid=,stat="],
                            capture_output=True, text=True, check=True, timeout=1)
    return any(int(parts[1]) == group and not(parts[2].startswith("Z"))
               for line in result.stdout.splitlines() if len(parts := line.split()) >= 3)


class WorkerReportTests(unittest.TestCase):
    def read(self, report, *, raw=False):
        with TemporaryDirectory(prefix="dml-atomic-report-") as temporary:
            root = Path(temporary)
            work = root / "filesystem"
            work.mkdir()
            (work / "observations.json").write_text(report if raw else json.dumps(report))
            return driver.read_worker_rows(root, "filesystem")

    def test_typed_observations_are_not_python_workflow_verdicts(self):
        row = attempt("filesystem", "not-a-workflow-label")
        self.assertEqual(self.read({"backend": "filesystem", "attempts": [row]}), [row])

    def test_missing_empty_duplicate_and_foreign_reports_reject(self):
        good = {"backend": "filesystem", "attempts": [attempt("filesystem")]}
        invalid = [None, [], {}, {**good, "extra": 1}, {**good, "backend": "ssh"},
                   {**good, "backend": 1}, {**good, "attempts": []},
                   {**good, "attempts": {}}, {**good, "attempts": [None]},
                   {**good, "attempts": [attempt("ssh")]},
                   {**good, "attempts": [attempt("filesystem"), attempt("filesystem")]}]
        for report in invalid:
            with self.subTest(report=report), self.assertRaises((ValueError, TypeError, RuntimeError)):
                self.read(report)
        for raw in ("", "not JSON", '{"backend":"filesystem","backend":"filesystem","attempts":[]}',
                    json.dumps(good).replace('"label": "fixture"',
                                             '"label":"fixture","label":"fixture"')):
            with self.subTest(raw=raw), self.assertRaises((ValueError, TypeError, RuntimeError)):
                self.read(raw, raw=True)
        with TemporaryDirectory() as temporary, self.assertRaises((OSError, ValueError, RuntimeError)):
            driver.read_worker_rows(Path(temporary), "filesystem")

    def test_exact_attempt_field_and_scalar_types(self):
        original = attempt("filesystem")
        mutations = []
        for key in original:
            row = deepcopy(original); del row[key]; mutations.append(row)
        mutations.append({**original, "extra": 0})
        for key in ("backend", "label", "status"):
            for value in (None, "", 1, True, [], {}):
                mutations.append({**original, key: value})
        for key in ("beforeReceipts", "afterReceipts"):
            for value in (None, -1, True, 0.0, "0", [], {}):
                mutations.append({**original, key: value})
        for value in (None, 0, 1, "false", [], {}):
            mutations.append({**original, "acknowledged": value})
        for key in ("updates", "beforeRefs", "afterRefs", "beforeTracking", "afterTracking"):
            for value in (None, {}, "", 0, [None], [[]], [0]):
                mutations.append({**original, key: value})
        for index, row in enumerate(mutations):
            with self.subTest(index=index), self.assertRaises((ValueError, TypeError, RuntimeError)):
                self.read({"backend": "filesystem", "attempts": [row]})

    def test_exact_nested_ref_and_update_fields_and_types(self):
        for field in ("updates", "beforeRefs", "afterRefs", "beforeTracking", "afterTracking"):
            keys = (("kind", "name", "op", "expected", "target", "trackingExpected")
                    if field == "updates" else ("kind", "name", "id"))
            atom = dict.fromkeys(keys, "opaque")
            atoms = [{**atom, "extra": "opaque"}]
            for key in keys:
                missing = dict(atom); del missing[key]; atoms.append(missing)
                atoms.extend({**atom, key: value} for value in (None, 1, True, [], {}))
            for index, invalid in enumerate(atoms):
                row = {**attempt("filesystem"), field: [invalid]}
                with self.subTest(field=field, index=index), self.assertRaises((ValueError, TypeError, RuntimeError)):
                    self.read({"backend": "filesystem", "attempts": [row]})


class BackendProcessTests(unittest.TestCase):
    def execute(self, root, configurations=None, *, jobs=2, timeout=12,
                coordinate=None, after_spawn=None, prepare=None, extra_patches=()):
        work, events = root / "workers", root / "events"
        work.mkdir(); events.mkdir()
        configurations = configurations or [{} for _ in BACKENDS]
        output, diagnostics = StringIO(), StringIO()
        children, commands, records, coordination_errors = [], [], [], []
        original_popen = subprocess.Popen

        def command(backend, directory, args):
            self.assertEqual(Path(directory), work / backend)
            commands.append(backend)
            if prepare:
                prepare(backend, directory)
            config = configurations[BACKENDS.index(backend)]
            if config.get("missing-executable"):
                return [str(root / "nonexistent-interpreter")]
            entry = "--fixture-setup-worker" if config.get("setup") else "--fixture-worker"
            return [sys.executable, "-B", str(Path(__file__).resolve()), entry,
                    backend, str(events), json.dumps(config)]

        def popen(argv, *args, **kwargs):
            child = original_popen(argv, *args, **kwargs)
            if "--fixture-worker" in argv or "--fixture-setup-worker" in argv:
                children.append(child)
                records.append({"argv": argv, "kwargs": kwargs, "launched": time.monotonic(),
                                "live_after_launch": sum(item.poll() is None for item in children)})
                if after_spawn:
                    after_spawn(child, len(children))
            return child

        def release_all():
            for backend in BACKENDS:
                (events / (backend + ".release")).touch()

        def coordinate_run():
            try:
                coordinate(events)
            except BaseException as error:
                coordination_errors.append(error)
                release_all()

        thread = Thread(target=coordinate_run, daemon=True) if coordinate else None
        rows = error = None
        handlers = {sig: signal.getsignal(sig) for sig in (signal.SIGINT, signal.SIGTERM)}
        try:
            with ExitStack() as stack:
                # Exercise the two-process mechanism even on a one-CPU test
                # host; explicit CPU-one variants below still verify clamping.
                selected_os = SimpleNamespace(**{**vars(os), "cpu_count": lambda: 8})
                stack.enter_context(patch.object(driver, "os", selected_os))
                stack.enter_context(patch.object(driver, "worker_command", side_effect=command))
                stack.enter_context(patch.object(driver.subprocess, "Popen", side_effect=popen))
                for context in extra_patches:
                    stack.enter_context(context)
                with redirect_stdout(output), redirect_stderr(diagnostics):
                    if thread:
                        thread.start()
                    started = time.monotonic()
                    try:
                        rows = driver.run_backends(work, SimpleNamespace(), jobs=jobs, timeout=timeout)
                    except BaseException as caught:
                        error = caught
                    finally:
                        elapsed = time.monotonic() - started
                        release_all()
                        if thread:
                            thread.join(timeout=10)
            if thread:
                self.assertFalse(thread.is_alive(), "control coordinator did not finish")
            if coordination_errors:
                raise coordination_errors[0]
            for sig, handler in handlers.items():
                self.assertEqual(signal.getsignal(sig), handler, "parent signal handler was not restored")
            for child, record in zip(children, records):
                self.assertIsNotNone(child.returncode, "worker was not reaped")
                for name in ("stdout", "stderr"):
                    self.assertTrue(record["kwargs"][name].closed, "worker capture was not closed")
                if os.name != "nt":
                    self.assertFalse(live_group(child.pid), "live worker descendant escaped cleanup")
            ready = {backend: json.loads(path.read_text()) for backend in BACKENDS
                     if (path := events / (backend + ".ready")).exists()}
            return SimpleNamespace(rows=rows, error=error, output=output.getvalue(),
                                   diagnostics=diagnostics.getvalue(), children=children,
                                   commands=commands, records=records, ready=ready,
                                   peak=max((record["live_after_launch"] for record in records), default=0),
                                   work=work, events=events, elapsed=elapsed)
        finally:
            # Audit BEFORE this emergency teardown: cleaning a failed control
            # must never turn a runner leak/unreaped child into a passing result.
            release_all()
            emergency_errors = []
            for child in children:
                try:
                    if os.name != "nt":
                        os.killpg(child.pid, signal.SIGKILL)
                    elif child.poll() is None:
                        child.kill()
                except ProcessLookupError:
                    pass
                except OSError as caught:
                    emergency_errors.append(str(caught))
            for child, record in zip(children, records):
                try:
                    child.wait(timeout=3)
                    if os.name != "nt":
                        if live_group(child.pid):
                            emergency_errors.append("live group after emergency teardown")
                    else:
                        child._handle.Close()  # This control retains Popen for audit.
                except Exception as caught:
                    emergency_errors.append(str(caught))
                for name in ("stdout", "stderr"):
                    record["kwargs"][name].close()
            if emergency_errors:
                message = "control emergency teardown failed: " + "; ".join(emergency_errors)
                if sys.exc_info()[1] is not None and hasattr(sys.exc_info()[1], "add_note"):
                    sys.exc_info()[1].add_note(message)
                else:
                    raise AssertionError(message)

    def ready(self, events, *backends):
        wait_for(lambda: all((events / (backend + ".ready")).exists() for backend in backends),
                 "expected real workers did not become ready")

    def test_jobs_validation_and_platform_cpu_limits(self):
        self.assertEqual(driver.BACKENDS, BACKENDS)
        self.assertEqual(driver.BACKEND_TIMEOUT, 360)
        for name, cpus, expected in (("posix", 8, 2), ("posix", 1, 1),
                                     ("posix", None, 1), ("nt", 8, 1)):
            with self.subTest(name=name, cpus=cpus), patch.object(
                    driver, "os", SimpleNamespace(name=name, cpu_count=lambda: cpus)):
                self.assertEqual(driver.effective_jobs(2), expected)
                self.assertEqual(driver.effective_jobs(1), 1)
        for invalid in (0, 3, True, 1.0, None):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                driver.effective_jobs(invalid)
        for invalid in (0, -1, True, math.inf, math.nan, None):
            with self.subTest(timeout=invalid), TemporaryDirectory() as temporary:
                with self.assertRaises(ValueError):
                    driver.run_backends(Path(temporary), SimpleNamespace(), timeout=invalid)

    def test_worker_flags_paths_and_installed_environment_boundary(self):
        args = SimpleNamespace(quint=Path("quint"), rules=Path("rules.qnt"),
                               quint_script=Path("quint-entry.js"),
                               testnative_exe=Path("native-fixture"),
                               testcas_exe=Path("cas-fixture"), ssh_exe=Path("ssh-fixture"))
        for ignored in (False, True):
            with self.subTest(ignore_environment=ignored), TemporaryDirectory() as temporary:
                work = Path(temporary).resolve()
                sentinel = {"PYTHONPATH": "source-binding-path", "PYTHONHOME": "poison-home",
                            "VIRTUAL_ENV": "poison-venv"}
                with patch.dict(os.environ, sentinel), patch.object(driver, "sys", SimpleNamespace(
                        executable=sys.executable, flags=SimpleNamespace(ignore_environment=ignored))):
                    before = dict(os.environ)
                    command = driver.worker_command("filesystem", work, args)
                    env = driver.worker_environment(work)
                    self.assertEqual(dict(os.environ), before)
                self.assertEqual(command[:3], [sys.executable, "-EB" if ignored else "-B",
                                              str(Path(driver.__file__).resolve())])
                self.assertEqual(command[command.index("--worker") + 1], "filesystem")
                self.assertEqual(command[command.index("--worker-directory") + 1], str(work))
                for name in ("testnative", "testcas", "ssh"):
                    self.assertEqual(command[command.index("--" + name + "-exe") + 1],
                                     str(getattr(args, name + "_exe").absolute()))
                self.assertEqual(command[command.index("--quint-script") + 1], str(args.quint_script.absolute()))
                for key, value in sentinel.items():
                    self.assertEqual(env.get(key), None if ignored else value)

    def test_real_worker_setup_owns_executable_path_and_fixture_interpreter(self):
        with TemporaryDirectory(prefix="dml-atomic-worker-setup-") as temporary:
            result = self.execute(Path(temporary).resolve(), [{"setup": True} for _ in BACKENDS])
            self.assertIsNone(result.error)
            for backend, row in result.ready.items():
                binaries = result.work / backend / "bin"
                self.assertEqual(row["environment"]["PATH"].split(os.pathsep)[0], str(binaries))
                self.assertEqual({path.name for path in binaries.iterdir()},
                                 {"ssh", "dml-remote-testnative", "dml-remote-testcas"})
                for key in ("DML_TEST_ADAPTER_PYTHON", "DML_TEST_PYTHON"):
                    self.assertEqual(row["environment"][key], sys.executable)
                self.assertEqual(row["environment"]["DML_TEST_CLI_SSH_FIXTURE"],
                                 str(Path(driver.__file__).with_name("cli_ssh_fixture.py").absolute()))

    @unittest.skipIf(os.name == "nt", "Windows deliberately runs backend workers serially")
    def test_two_real_workers_private_state_and_canonical_results(self):
        with TemporaryDirectory(prefix="dml-atomic-pool-") as temporary:
            root = Path(temporary).resolve()
            def coordinate(events):
                self.ready(events, "filesystem", "ssh")
                self.assertFalse((events / "testnative.ready").exists(), "third worker escaped limit")
                (events / "ssh.release").touch()
                self.ready(events, "testnative")
                self.assertFalse((events / "filesystem.done").exists(), "first worker did not remain active")
                (events / "filesystem.release").touch()
            sentinels = {key: "parent-" + key for key in FIXTURE_CONTROLS}
            sentinels["DML_ATOMIC_CONTROL_PRESERVE"] = "unchanged"
            with patch.dict(os.environ, sentinels):
                before = dict(os.environ)
                result = self.execute(root, [{"gate": True}, {"gate": True}, {}, {}],
                                      coordinate=coordinate)
                self.assertEqual(dict(os.environ), before, "parent environment was changed")
            self.assertIsNone(result.error)
            self.assertEqual([row["backend"] for row in result.rows], list(BACKENDS))
            self.assertEqual(result.commands, list(BACKENDS))
            self.assertEqual(result.peak, 2, "two real direct workers were not simultaneously live")
            self.assertEqual([record["launched"] for record in result.records],
                             sorted(record["launched"] for record in result.records))
            for prefix, stream in (("stdout", result.output), ("stderr", result.diagnostics)):
                positions = [stream.index("fixture-" + prefix + "-" + backend) for backend in BACKENDS]
                self.assertEqual(positions, sorted(positions), "capture completion order replaced backend order")
            for backend, row in result.ready.items():
                self.assertEqual(row["cwd"], str(result.work / backend))
                self.assertEqual(row["temporary"], str(result.work / backend / "tmp"))
                for key in ("TMPDIR", "TEMP", "TMP"):
                    self.assertEqual(row["environment"][key], row["temporary"])
                for key in FIXTURE_CONTROLS:
                    self.assertIsNone(row["environment"][key], "inherited fixture setting leaked: " + key)
                self.assertEqual(row["environment"]["DML_ATOMIC_CONTROL_PRESERVE"], "unchanged")
                self.assertEqual(row["group"], row["pid"])
        self.assertFalse(root.exists(), "temporary backend root survived")

    def test_one_worker_runs_every_backend_without_overlap(self):
        # The synthetic platform branch checks selection only, not Win32 APIs.
        variants = [(1, os.name, 8), (2, "nt", 8), (2, os.name, 1)]
        for jobs, platform, cpus in variants:
            with self.subTest(jobs=jobs, platform=platform, cpus=cpus), TemporaryDirectory(prefix="dml-atomic-serial-") as temporary:
                root = Path(temporary).resolve()
                def coordinate(events):
                    self.ready(events, "filesystem")
                    self.assertFalse((events / "ssh.ready").exists())
                    (events / "filesystem.release").touch()
                selected_os = SimpleNamespace(**{**vars(os), "name": platform, "cpu_count": lambda: cpus})
                result = self.execute(root, [{"gate": True}, {}, {}, {}], jobs=jobs, coordinate=coordinate,
                                      extra_patches=(patch.object(driver, "os", selected_os),))
                self.assertIsNone(result.error)
                self.assertEqual(result.commands, list(BACKENDS))
                self.assertEqual([row["backend"] for row in result.rows], list(BACKENDS))
                self.assertEqual(result.peak, 1)
                if platform == "nt":
                    self.assertTrue(all(not row["kwargs"]["start_new_session"] for row in result.records))

    @unittest.skipIf(os.name == "nt", "Windows deliberately admits one backend at a time")
    def test_real_spawn_failure_cleans_already_started_worker(self):
        with TemporaryDirectory(prefix="dml-atomic-spawn-failure-") as temporary:
            root = Path(temporary).resolve()
            def prepare(backend, directory):
                if backend == "ssh":
                    self.ready(root / "events", "filesystem")
            result = self.execute(root, [{"gate": True}, {"missing-executable": True}, {}, {}],
                                  prepare=prepare)
            self.assertIsInstance(result.error, FileNotFoundError)
            self.assertEqual(len(result.children), 1)
            self.assertEqual(result.commands, ["filesystem", "ssh"])
            self.assertIn("fixture-stdout-filesystem", result.output)

    def test_failed_and_rejected_real_reports_cannot_hide_behind_siblings(self):
        for mode in ("nonzero", "missing", "malformed", "duplicate-key", "duplicate-label",
                     "foreign-backend", "empty"):
            with self.subTest(mode=mode), TemporaryDirectory(prefix="dml-atomic-reject-") as temporary:
                root = Path(temporary).resolve()
                def coordinate(events):
                    wanted = ("filesystem",) if os.name == "nt" else ("filesystem", "ssh")
                    self.ready(events, *wanted)
                    (events / "filesystem.release").touch()
                result = self.execute(root, [{"mode": mode, "gate": True}, {"gate": True}, {}, {}],
                                      coordinate=coordinate)
                self.assertIsNotNone(result.error, "invalid worker output was accepted")
                self.assertIsNone(result.rows)
                self.assertNotIn("testnative", result.commands, "launch continued after observed failure")
                self.assertIn("fixture-stdout-filesystem", result.output)
                self.assertIn("fixture-stderr-filesystem", result.diagnostics)
                if os.name != "nt":
                    self.assertIn("fixture-stdout-ssh", result.output)
                    self.assertIn("fixture-stderr-ssh", result.diagnostics)

    @unittest.skipIf(os.name == "nt", "POSIX group cleanup; Windows subtree proof is not added")
    def test_nonzero_and_killed_worker_clean_active_sibling_descendants(self):
        for killed in (False, True):
            with self.subTest(killed=killed), TemporaryDirectory(prefix="dml-atomic-tree-") as temporary:
                root = Path(temporary).resolve()
                def coordinate(events):
                    self.ready(events, "filesystem", "ssh")
                    if killed:
                        pid = json.loads((events / "filesystem.ready").read_text())["pid"]
                        os.kill(pid, signal.SIGKILL)
                    else:
                        (events / "filesystem.release").touch()
                result = self.execute(root, [{"mode": "nonzero", "gate": True},
                                             {"gate": True, "descendant": True}, {}, {}],
                                      coordinate=coordinate)
                self.assertIsNotNone(result.error)
                self.assertEqual(result.commands, ["filesystem", "ssh"])
                self.assertIsNotNone(result.ready["ssh"]["descendant"])

    @unittest.skipIf(os.name == "nt", "POSIX live-descendant rejection")
    def test_successful_root_with_live_descendant_rejects(self):
        with TemporaryDirectory(prefix="dml-atomic-orphan-") as temporary:
            result = self.execute(Path(temporary).resolve(),
                                  [{"mode": "orphan", "descendant": True}, {"gate": True}, {}, {}])
            self.assertIsNotNone(result.error, "root success concealed a live descendant")
            self.assertIsNone(result.rows)
            self.assertNotIn("testnative", result.commands)

    @unittest.skipIf(os.name == "nt", "POSIX timeout/descendant cleanup")
    def test_global_deadline_includes_queued_work_and_late_launch(self):
        with TemporaryDirectory(prefix="dml-atomic-deadline-") as temporary:
            root = Path(temporary).resolve()
            clock = [0.0]
            previous = signal.getsignal(signal.SIGTERM)
            def coordinate(events):
                self.ready(events, "filesystem", "ssh")
                # Only clock observations are controlled; real gated processes
                # occupy both slots. Later workers start with 75% budget spent.
                clock[0] = 7.5
                (events / "filesystem.release").touch()
                self.ready(events, "testnative")
                (events / "ssh.release").touch()
                self.ready(events, "testcas")
                clock[0] = 10.5
                try:
                    wait_for(lambda: signal.getsignal(signal.SIGTERM) == previous,
                             "global deadline was reset by a late launch", timeout=3)
                except AssertionError:
                    # A broken per-launch scheduler must still be stopped, not
                    # leave the deliberately hanging real processes behind.
                    if signal.getsignal(signal.SIGTERM) != previous:
                        os.kill(os.getpid(), signal.SIGTERM)
                    raise
            result = self.execute(root, [{"gate": True}, {"gate": True},
                                         {"mode": "hang", "descendant": True},
                                         {"mode": "hang", "descendant": True}],
                                  timeout=10, coordinate=coordinate,
                                  extra_patches=(patch.object(driver, "time", SimpleNamespace(
                                      monotonic=lambda: clock[0], sleep=time.sleep)),))
            self.assertIsInstance(result.error, subprocess.TimeoutExpired)
            self.assertEqual(result.commands, list(BACKENDS))
            for backend in ("testnative", "testcas"):
                self.assertIsNotNone(result.ready[backend]["descendant"])

    def test_global_deadline_covers_setup_and_final_log_emission(self):
        with TemporaryDirectory(prefix="dml-atomic-setup-deadline-") as temporary:
            result = self.execute(Path(temporary).resolve(), timeout=.02,
                                  prepare=lambda backend, directory: time.sleep(.04))
            self.assertIsInstance(result.error, subprocess.TimeoutExpired)
            self.assertEqual(result.children, [], "worker launched after setup exhausted deadline")
        original_print = print
        delayed, clock = [], [0.0]
        def late_print(*args, **kwargs):
            original_print(*args, **kwargs)
            if not delayed and any("fixture-stdout-testcas" in str(value) for value in args):
                delayed.append(True)
                clock[0] = 10.5
        with TemporaryDirectory(prefix="dml-atomic-final-deadline-") as temporary:
            result = self.execute(Path(temporary).resolve(), timeout=10,
                                  extra_patches=(patch.object(driver, "time", SimpleNamespace(
                                      monotonic=lambda: clock[0], sleep=time.sleep)),
                                                 patch("builtins.print", side_effect=late_print)))
            self.assertEqual(delayed, [True])
            self.assertIsInstance(result.error, subprocess.TimeoutExpired)
            self.assertIsNone(result.rows, "completed reports bypassed overall deadline")

    @unittest.skipIf(os.name == "nt", "POSIX scoped cancellation and group cleanup")
    def test_real_parent_signal_cleans_siblings_and_restores_handlers(self):
        for sig in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(signal=sig), TemporaryDirectory(prefix="dml-atomic-signal-") as temporary:
                previous = signal.getsignal(sig)
                def coordinate(events):
                    self.ready(events, "filesystem", "ssh")
                    self.assertNotEqual(signal.getsignal(sig), previous,
                                        "scheduler returned without owning pending workers")
                    os.kill(os.getpid(), sig)
                result = self.execute(Path(temporary).resolve(),
                                      [{"gate": True, "descendant": True},
                                       {"gate": True, "descendant": True}, {}, {}],
                                      coordinate=coordinate)
                self.assertIsInstance(result.error, RuntimeError)
                self.assertIn("interrupted", str(result.error))
                self.assertIsNone(result.rows)
                self.assertEqual(result.commands, ["filesystem", "ssh"])

    @unittest.skipIf(os.name == "nt", "POSIX cancellation during Popen registration")
    def test_signal_after_real_spawn_cannot_lose_unregistered_child(self):
        with TemporaryDirectory(prefix="dml-atomic-launch-signal-") as temporary:
            previous = signal.getsignal(signal.SIGTERM)
            def after_spawn(child, count):
                if count == 1:
                    self.assertNotEqual(signal.getsignal(signal.SIGTERM), previous)
                    os.kill(os.getpid(), signal.SIGTERM)
            result = self.execute(Path(temporary).resolve(), after_spawn=after_spawn)
            self.assertIsInstance(result.error, RuntimeError)
            self.assertIn("interrupted", str(result.error))
            self.assertIsNone(result.rows)
            self.assertEqual(len(result.children), 1)

    @unittest.skipIf(os.name == "nt", "POSIX cancellation during final capture emission")
    def test_signal_during_final_logging_cannot_be_ignored_on_success(self):
        original_print = print
        sent = []
        previous = signal.getsignal(signal.SIGTERM)
        def late_print(*args, **kwargs):
            original_print(*args, **kwargs)
            if not sent and any("fixture-stdout-testcas" in str(value) for value in args):
                sent.append(True)
                self.assertNotEqual(signal.getsignal(signal.SIGTERM), previous)
                os.kill(os.getpid(), signal.SIGTERM)
        with TemporaryDirectory(prefix="dml-atomic-final-signal-") as temporary:
            result = self.execute(Path(temporary).resolve(),
                                  extra_patches=(patch("builtins.print", side_effect=late_print),))
            self.assertEqual(sent, [True])
            self.assertIsInstance(result.error, RuntimeError)
            self.assertIn("interrupted", str(result.error))
            self.assertIsNone(result.rows)
            self.assertEqual(result.commands, list(BACKENDS))

    @unittest.skipIf(os.name == "nt", "POSIX cleanup-failure propagation")
    def test_cleanup_exception_does_not_skip_sibling_drain(self):
        original_cleanup = driver._cleanup_tree
        cleaned = []
        def cleanup(process, cancel, audit):
            result = original_cleanup(process, cancel, audit)
            cleaned.append(process.pid)
            if len(cleaned) == 1:
                raise RuntimeError("synthetic cleanup reporting failure")
            return result
        with TemporaryDirectory(prefix="dml-atomic-cleanup-error-") as temporary:
            def coordinate(events):
                self.ready(events, "filesystem", "ssh")
                (events / "filesystem.release").touch()
            result = self.execute(Path(temporary).resolve(),
                                  [{"mode": "nonzero", "gate": True},
                                   {"gate": True, "descendant": True}, {}, {}],
                                  coordinate=coordinate,
                                  extra_patches=(patch.object(driver, "_cleanup_tree", side_effect=cleanup),))
            self.assertIsNotNone(result.error)
            self.assertIn("cleanup", str(result.error))
            self.assertEqual(cleaned, [child.pid for child in result.children])


if __name__ == "__main__":
    unittest.main()
