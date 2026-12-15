"""Linux real-process controls for the test-only recorded-call suite bound."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Event, Lock
import time
from unittest.mock import patch

import run_recorded_calls as runner


HERE = Path(__file__).resolve()


def event(root, label, name, **fields):
    with (root / f"{label}.jsonl").open("a", encoding="ascii") as out:
        out.write(json.dumps({"event": name, "time": time.monotonic(), "pid": os.getpid(), **fields}) + "\n")


def events(root, label):
    path = root / f"{label}.jsonl"
    if not path.exists():
        return []
    # A concurrent writer can be between write() and close(); only inspect
    # complete records. The eventual exited-process checks read the full file.
    return [json.loads(line) for line in path.read_text(encoding="ascii").splitlines(keepends=True)
            if line.endswith("\n")]


def wait_for(predicate, message, timeout=5):
    until = time.monotonic() + timeout
    while not predicate():
        if time.monotonic() >= until:
            raise AssertionError(message)
        time.sleep(0.01)


def has(root, label, name):
    return any(row["event"] == name for row in events(root, label))


def fixture(arguments):
    root, limit, label, mode, gate, prerequisite = arguments
    root, limit = Path(root), int(limit)
    event(root, label, "started")
    if prerequisite:
        wait_for(lambda: (root / prerequisite).exists(), "holder did not become ready", timeout=15)
    event(root, label, "attempting")
    with runner.recorded_call_slot(root / "slots", limit):
        event(root, label, "acquired")
        (root / f"{label}.ready").touch()
        if mode in ("descendant", "exec"):
            pidfile = root / "descendant.pid"
            subprocess.Popen([sys.executable, "-B", str(HERE), "--sleeper", str(pidfile)], close_fds=False)
            wait_for(pidfile.exists, "descendant did not start")
            if mode == "exec":
                os._exit(7)
            time.sleep(60)
        elif gate:
            wait_for(lambda: (root / gate).exists(), "release gate was not opened", timeout=20)
        else:
            time.sleep(0.12)
        if mode == "exit":
            os._exit(7)  # Deliberately bypass Python finally/close.
        if mode == "exception":
            raise ValueError("injected recorded-call owner failure")
        event(root, label, "leaving")
    event(root, label, "completed")
    return 0


def command(root, limit, label, mode="normal", gate="", prerequisite=""):
    return [sys.executable, "-B", str(HERE), "--fixture", str(root), str(limit), label, mode, gate, prerequisite]


def stop(process, *, graceful=False):
    if process.poll() is None:
        if graceful:
            process.terminate()  # Meson cancels and reaps its own test groups.
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.kill()
        else:
            process.kill()
    process.wait(timeout=5)


def spawn(*arguments):
    # Registered controls and their exec descendants remain in the outer
    # Meson-owned process group, including when the control parent is cancelled.
    return subprocess.Popen(command(*arguments), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def contention(root):
    for limit in (1, 2, 4):
        directory = root / f"contention-{limit}"
        directory.mkdir()
        children = [spawn(directory, limit, str(index), "normal", "go") for index in range(9)]
        try:
            for index in range(9):
                wait_for(lambda index=index: has(directory, str(index), "attempting"), "contender did not start")
            wait_for(lambda: sum(has(directory, str(index), "acquired") for index in range(9)) == limit,
                     "configured number of owners did not acquire")
            # Keep the first owners live while all remaining contenders queue.
            # No sleep-based assertion that an unstarted process failed to enter.
            assert sum(has(directory, str(index), "acquired") for index in range(9)) == limit
            (directory / "go").touch()
            for child in children:
                assert child.wait(timeout=10) == 0, child.returncode
            intervals = []
            for index in range(9):
                rows = events(directory, str(index))
                assert [row["event"] for row in rows] == ["started", "attempting", "acquired", "leaving", "completed"], rows
                times = {row["event"]: row["time"] for row in rows}
                intervals.extend([(times["acquired"], 1), (times["leaving"], -1)])
            active = peak = 0
            for _, delta in sorted(intervals):
                active += delta
                peak = max(peak, active)
            assert active == 0 and peak == limit, (limit, peak, active)
            locks = sorted((directory / "slots").glob("*.lock"))
            assert len(locks) == limit, locks
            inodes = {path: path.stat().st_ino for path in locks}
            again = spawn(directory, limit, "again")
            children.append(again)
            assert again.wait(timeout=5) == 0
            assert {path: path.stat().st_ino for path in locks} == inodes, "slot files were replaced"
        finally:
            for child in children:
                stop(child)
    print("real contenders: bounds 1/2/4, complete execution and persistent lock inodes passed")


def failure_release(root):
    for mode in ("exception", "exit", "term", "kill"):
        directory = root / f"failure-{mode}"
        directory.mkdir()
        actual_mode = mode if mode in ("exception", "exit") else "normal"
        owner = spawn(directory, 1, "owner", actual_mode, "release")
        children = [owner]
        try:
            wait_for(lambda: has(directory, "owner", "acquired"), "owner did not acquire")
            peer = spawn(directory, 1, "peer")
            children.append(peer)
            wait_for(lambda: has(directory, "peer", "attempting"), "peer did not queue")
            if mode in ("term", "kill"):
                owner.send_signal(signal.SIGTERM if mode == "term" else signal.SIGKILL)
                expected = -signal.SIGTERM if mode == "term" else -signal.SIGKILL
            else:
                (directory / "release").touch()
                expected = 1 if mode == "exception" else 7
            assert owner.wait(timeout=5) == expected, (mode, owner.returncode)
            assert peer.wait(timeout=5) == 0, (mode, peer.returncode)
            assert not has(directory, "owner", "completed") and has(directory, "peer", "completed"), mode
        finally:
            for child in children:
                stop(child)
    print("exception/nonzero/SIGTERM/SIGKILL owners fail, release slots and cannot strand queued peers: passed")


def interrupted_waiter(root):
    directory = root / "interrupted-waiter"
    directory.mkdir()
    owner = spawn(directory, 1, "owner", "normal", "release")
    children = [owner]
    try:
        wait_for(lambda: has(directory, "owner", "acquired"), "owner did not acquire")
        waiter = spawn(directory, 1, "waiter")
        peer = spawn(directory, 1, "peer")
        children.extend((waiter, peer))
        wait_for(lambda: has(directory, "waiter", "attempting") and has(directory, "peer", "attempting"),
                 "waiters did not queue")
        waiter.kill()
        assert waiter.wait(timeout=5) == -signal.SIGKILL
        assert not has(directory, "waiter", "acquired")
        (directory / "release").touch()
        assert owner.wait(timeout=5) == peer.wait(timeout=5) == 0
        assert has(directory, "peer", "completed")
    finally:
        for child in children:
            stop(child)
    print("interrupted queued contender cannot acquire or strand another waiter: passed")


def worker_and_order_controls(root):
    for invalid in (0, -1, 3, True):
        try:
            with runner.recorded_call_slot(root / "invalid", invalid):
                raise AssertionError("invalid limit acquired a slot")
        except ValueError:
            pass
    blocked = root / "not-a-directory"
    blocked.touch()
    try:
        with runner.recorded_call_slot(blocked, 1):
            raise AssertionError("slot filesystem failure became success")
    except OSError:
        pass
    for cpus in (None, 1, 2, 8, 64):
        with patch.object(runner, "cpu_count", return_value=cpus):
            for limit in (1, 2, 4):
                assert runner.history_workers(limit) == max(1, min(4, (cpus or 1) // limit)), (cpus, limit)
    histories = [[index] * length for index, length in enumerate((1, 5, 2, 4, 3))]
    for workers in (1, 2, 4):
        lock, first_wave, active, peak = Lock(), Event(), 0, 0
        def observe(_suite, _directory, history):
            nonlocal active, peak
            with lock:
                active += 1
                peak = max(peak, active)
                if active == workers:
                    first_wave.set()
            assert first_wave.wait(timeout=5), "first worker wave did not synchronize"
            with lock:
                active -= 1
            return {"attempts": history}
        with patch.object(runner, "replay_history", side_effect=observe):
            observed = runner.observe_histories(None, root, histories, workers=workers)
        assert [row["scenario"] for row in observed] == list(range(len(histories))), observed
        assert [row["attempts"] for row in observed] == histories, observed
        assert peak == workers and active == 0, (workers, peak, active)
    print("invalid/I/O failure rejection, conservative nested workers and original history order: passed")


def cli_and_exec_controls(root):
    directory = root / "cli"
    directory.mkdir()
    base = [sys.executable, "-B", str(HERE.parent / "run_recorded_calls.py"),
            str(directory / "missing-quint"), str(directory / "example.py"),
            str(directory / "histories.qnt"), str(directory / "rules.qnt")]
    env = dict(os.environ, DML_RECORDED_CALLS_LIMIT="invalid")
    cases = [((), 1, False, "No such file"),
             (("--suite-limit", "1"), 2, False, "requires --suite-slots"),
             (("--suite-slots", str(directory / "slots")), 2, False, "invalid recorded-call suite limit"),
             (("--suite-slots", str(directory / "slots"), "--suite-limit", "1"), 1, True, "No such file")]
    for options, code, slotted, diagnostic in cases:
        result = subprocess.run([*base, *options], env=env, capture_output=True, text=True, timeout=10)
        assert result.returncode == code and diagnostic in result.stderr, (options, result)
        records = [json.loads(line.removeprefix("Recorded-call slot ")) for line in result.stderr.splitlines()
                   if line.startswith("Recorded-call slot ")]
        assert [row["event"] for row in records] == (["acquired", "releasing"] if slotted else []), records
        if slotted:
            assert all(row["limit"] == 1 for row in records), records
    directory = root / "noninherit"
    directory.mkdir()
    owner = spawn(directory, 1, "owner", "exec")
    children = [owner]
    try:
        assert owner.wait(timeout=5) == 7
        pidfile = directory / "descendant.pid"
        assert pidfile.exists()
        descendant = int(pidfile.read_text(encoding="ascii"))
        assert running(descendant), "exec descendant unexpectedly exited"
        peer = spawn(directory, 1, "peer")
        children.append(peer)
        assert peer.wait(timeout=5) == 0 and has(directory, "peer", "completed")
        assert running(descendant), "slot release depended on exec descendant exit"
    finally:
        for child in children:
            stop(child)
        pidfile = directory / "descendant.pid"
        if pidfile.exists():
            pid = int(pidfile.read_text(encoding="ascii"))
            if running(pid):
                os.kill(pid, signal.SIGKILL)
                wait_for(lambda: not running(pid), "exec fixture cleanup failed")
    print("CLI opt-in/env/override rejection and non-inheritable exec slot descriptor: passed")


def meson_literal(value):
    return "'" + str(value).replace("\\", "\\\\").replace("'", "\\'") + "'"


def running(pid):
    result = subprocess.run(["ps", "-p", str(pid), "-o", "stat="], capture_output=True, text=True, timeout=2)
    state = result.stdout.strip()
    return bool(state) and not state.startswith("Z")


def meson_deadlines(root, *, interrupted=False, cancellation_fixture=False):
    directory = root / ("meson-interrupt" if interrupted or cancellation_fixture else "meson-timeout")
    directory.mkdir()
    source, build = directory / "source", directory / "build"
    source.mkdir()
    lines = ["project('recorded-call-slot-deadline-controls')", f"python = find_program({meson_literal(sys.executable)})"]
    cases = (("holder", "descendant", 2, 15, ""), ("peer", "normal", 1, 15, "holder.ready")) if interrupted or cancellation_fixture else (
        ("holder", "descendant", 2, 3, ""), ("waiter", "normal", 1, 1, "holder.ready"),
        ("peer", "normal", 0, 10, "holder.ready"))
    for label, mode, priority, timeout, prerequisite in cases:
        arguments = command(directory, 1, label, mode, "", prerequisite)[1:]
        lines.append(f"test('{label}', python, args: [{', '.join(map(meson_literal, arguments))}], "
                     f"priority: {priority}, timeout: {timeout})")
    (source / "meson.build").write_text("\n".join(lines) + "\n", encoding="utf-8")
    setup = subprocess.run(["meson", "setup", str(build), str(source)], capture_output=True, text=True, timeout=30)
    assert setup.returncode == 0, setup.stdout + setup.stderr
    stdout_path, stderr_path = directory / "meson.stdout", directory / "meson.stderr"
    # Inherit the outer Meson group: cancellation reaches this nested Meson,
    # which cleans its independent test groups. Private captures cannot break
    # cleanup when the control parent exits and abandons its readers.
    with stdout_path.open("w") as stdout, stderr_path.open("w") as stderr:
        process = subprocess.Popen(["meson", "test", "-C", str(build), "--no-rebuild", "-j", "2", "--print-errorlogs"],
                                   stdout=stdout, stderr=stderr)
    try:
        if interrupted or cancellation_fixture:
            wait_for(lambda: (directory / "descendant.pid").exists() and has(directory, "peer", "attempting"),
                     "Meson interruption fixtures did not start")
            if cancellation_fixture:
                event(root, "parent", "ready", meson_pid=process.pid)
                time.sleep(60)  # Outer Meson cancels this parent and nested Meson.
            process.send_signal(signal.SIGINT)  # Non-group-leader Meson cancels all live tests.
        process.wait(timeout=20)
        stdout, stderr = stdout_path.read_text(), stderr_path.read_text()
        assert process.returncode != 0, "expected Meson timeout/interruption failures became success"
        rows = [json.loads(line) for line in (build / "meson-logs/testlog.json").read_text().splitlines()]
        results = {row["name"].rsplit(":", 1)[-1]: row["result"] for row in rows}
        expected = {"holder": "INTERRUPT", "peer": "INTERRUPT"} if interrupted else {
            "holder": "TIMEOUT", "waiter": "TIMEOUT", "peer": "OK"}
        assert results == expected, (results, stdout, stderr)
        if not interrupted:
            assert has(directory, "waiter", "attempting") and not has(directory, "waiter", "acquired")
        assert has(directory, "peer", "completed") is not interrupted and not has(directory, "holder", "completed")
        pidfile = directory / "descendant.pid"
        assert pidfile.exists(), "holder never spawned its descendant"
        descendant = int(pidfile.read_text(encoding="ascii"))
        wait_for(lambda: not running(descendant), "Meson left a live timed-out descendant")
    finally:
        stop(process, graceful=True)
        # A control failure must not leave its intentionally stalled fixtures.
        for path in directory.glob("*.jsonl"):
            for row in events(directory, path.stem):
                if row["event"] == "started":
                    try:
                        os.killpg(row["pid"], signal.SIGKILL)
                    except ProcessLookupError:
                        pass
        pidfile = directory / "descendant.pid"
        if pidfile.exists():
            pid = int(pidfile.read_text(encoding="ascii"))
            if running(pid):
                os.kill(pid, signal.SIGKILL)
                wait_for(lambda: not running(pid), "control could not clean descendant")
    if interrupted:
        print("actual Meson: interrupted holder/tree and queued peer fail; no live descendant: passed")
    else:
        print("actual Meson: waiting consumes deadline; holder/tree timeout fails; queued peer resumes; no live descendant: passed")


def control_parent_deadline(root):
    directory = root / "outer-parent"
    source, build = directory / "source", directory / "build"
    source.mkdir(parents=True)
    arguments = ["-B", str(HERE), "--cancellation-fixture", str(directory)]
    (source / "meson.build").write_text(
        "project('recorded-call-control-parent-cleanup')\n"
        f"python = find_program({meson_literal(sys.executable)})\n"
        f"test('control-parent', python, args: [{', '.join(map(meson_literal, arguments))}], timeout: 3)\n",
        encoding="utf-8")
    setup = subprocess.run(["meson", "setup", str(build), str(source)], capture_output=True, text=True, timeout=30)
    assert setup.returncode == 0, setup.stdout + setup.stderr
    stdout_path, stderr_path = directory / "outer.stdout", directory / "outer.stderr"
    with stdout_path.open("w") as stdout, stderr_path.open("w") as stderr:
        process = subprocess.Popen(["meson", "test", "-C", str(build), "--no-rebuild", "--print-errorlogs"],
                                   stdout=stdout, stderr=stderr)
    nested = directory / "meson-interrupt"
    try:
        process.wait(timeout=15)
        stdout, stderr = stdout_path.read_text(), stderr_path.read_text()
        rows = [json.loads(line) for line in (build / "meson-logs/testlog.json").read_text().splitlines()]
        assert process.returncode != 0 and len(rows) == 1 and rows[0]["result"] == "TIMEOUT", (rows, stdout, stderr)
        pidfile = nested / "descendant.pid"
        assert pidfile.exists(), "control-parent fixture did not spawn its complete tree"
        parent_rows = events(directory, "parent")
        assert any(row["event"] == "ready" for row in parent_rows), parent_rows
        pids = {row["pid"] for row in parent_rows}
        pids.update(row["meson_pid"] for row in parent_rows if "meson_pid" in row)
        pids.update(row["pid"] for label in ("holder", "peer") for row in events(nested, label))
        pids.add(int(pidfile.read_text(encoding="ascii")))
        assert len(pids) == 5, pids
        for pid in pids:
            wait_for(lambda pid=pid: not running(pid), ("cancelled control left live fixture", pid))
    finally:
        stop(process, graceful=True)
        for location, label in ((directory, "parent"), (nested, "holder"), (nested, "peer")):
            for row in events(location, label):
                for pid in {row["pid"], row.get("meson_pid", row["pid"])}:
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
        pidfile = nested / "descendant.pid"
        if pidfile.exists():
            pid = int(pidfile.read_text(encoding="ascii"))
            if running(pid):
                os.kill(pid, signal.SIGKILL)
    print("actual outer Meson timeout kills control parent; nested Meson cleans all independent fixture groups: passed")


def main(*, meson_controls=False):
    if sys.platform != "linux":
        raise SystemExit("recorded-call slot controls require Linux; other platforms retain the original serial registration")
    with TemporaryDirectory(prefix="dml-recorded-slot-controls-") as temporary:
        root = Path(temporary).resolve()
        if not meson_controls:
            worker_and_order_controls(root)
            contention(root)
            failure_release(root)
            interrupted_waiter(root)
            cli_and_exec_controls(root)
        meson_deadlines(root)
        meson_deadlines(root, interrupted=True)
        control_parent_deadline(root)
    print("recorded-call Meson integration controls passed" if meson_controls else "recorded-call slot controls passed")


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--cancellation-fixture":
        root = Path(sys.argv[2])
        event(root, "parent", "started")
        meson_deadlines(root, cancellation_fixture=True)
        raise SystemExit(0)
    if len(sys.argv) > 1 and sys.argv[1] == "--meson-controls":
        main(meson_controls=True)
        raise SystemExit(0)
    if len(sys.argv) > 1 and sys.argv[1] == "--fixture":
        raise SystemExit(fixture(sys.argv[2:]))
    if len(sys.argv) > 1 and sys.argv[1] == "--sleeper":
        Path(sys.argv[2]).write_text(str(os.getpid()), encoding="ascii")
        time.sleep(60)
        raise SystemExit(0)
    main()
