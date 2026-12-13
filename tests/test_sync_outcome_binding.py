"""Public session-outcome lifetime, parity and scoped allocation/memory checks."""
import gc
import sys
import threading
import unittest
from daggerml import core

CLEAN = ("close_request", "close_ack", "eof", "exit_ok", "finish")


def run(events):
    handle = core.sync_outcome_open()
    try:
        for event in events:
            core.sync_outcome_event(handle, event)
        return core.sync_outcome_info(handle)
    finally:
        core.sync_outcome_close(handle)


class SyncOutcomeTests(unittest.TestCase):
    def test_clean_and_provisional_outcomes(self):
        for reply, expected in (("reply_ack", "acknowledged"), ("reply_reject", "rejected")):
            handle = core.sync_outcome_open()
            try:
                core.sync_outcome_event(handle, "mutation_attempt")
                core.sync_outcome_event(handle, reply)
                self.assertEqual(core.sync_outcome_info(handle), dict(
                    attempted=True, finalized=False, uncertain=False, outcome=None, failure="ok"))
                for event in CLEAN:
                    core.sync_outcome_event(handle, event)
                self.assertEqual(core.sync_outcome_info(handle)["outcome"], expected)
                with self.assertRaises(core.Error):
                    core.sync_outcome_event(handle, "mutation_attempt")
                self.assertEqual(core.sync_outcome_info(handle)["outcome"], expected)
            finally:
                core.sync_outcome_close(handle)
        self.assertEqual(run(CLEAN)["outcome"], "not_attempted")
        self.assertEqual(run(("mutation_attempt", "terminal_reject", "eof", "exit_ok", "finish"))["outcome"], "rejected")
        self.assertEqual(run(("mutation_attempt", "reply_ack", "mutation_attempt", "reply_reject", *CLEAN))["outcome"], "acknowledged")

    def test_sticky_unknown_and_prewrite_failures(self):
        faults = ("transport", "framing", "eof", "timeout", "cancel", "noise", "close_failed", "exit_failed")
        for first, expected in (("read_request", "not_attempted"), ("mutation_attempt", "unknown")):
            for reply in ((), ("reply_ack",), ("reply_reject",)):
                for fault in faults:
                    with self.subTest(first=first, reply=reply, fault=fault):
                        result = run((first, *reply, fault, "transport", "finish"))
                        self.assertEqual(result["outcome"], expected)
                        self.assertTrue(result["finalized"])
                        self.assertEqual(result["uncertain"], first == "mutation_attempt")
                        self.assertNotEqual(result["failure"], "ok")
        self.assertEqual(run(("mutation_attempt", "finish"))["outcome"], "unknown")
        self.assertEqual(run(("mutation_attempt", "reply_uncertain", "finish"))["outcome"], "unknown")

    def test_native_protocol_projections(self):
        for operation in ("publish", "publish_batch", "cas_metadata", "prune_receipt", "delete_head",
                          "delete_tag", "delete_object", "gc_collect", "staging_cleanup", "prune_receipts_older_than"):
            handle = core.sync_outcome_open()
            try:
                core.sync_outcome_request(handle, operation)
                self.assertTrue(core.sync_outcome_info(handle)["attempted"])
                core.sync_outcome_reply(handle, None, False, operation != "cas_metadata")
                core.sync_outcome_request(handle, "close")
                core.sync_outcome_reply(handle)
                for event in ("eof", "exit_ok", "finish"):
                    core.sync_outcome_event(handle, event)
                self.assertEqual(core.sync_outcome_info(handle)["outcome"],
                                 "rejected" if operation == "cas_metadata" else "acknowledged")
            finally:
                core.sync_outcome_close(handle)
        handle = core.sync_outcome_open()
        try:
            for operation in ("", "bad-op", "x" * 65, "publish\x00"):
                with self.assertRaises(core.Error): core.sync_outcome_request(handle, operation)
            core.sync_outcome_request(handle, "publish")
            for flags in ((0, True), (False, 1), (None, True)):
                with self.assertRaises(TypeError): core.sync_outcome_reply(handle, None, *flags)
            core.sync_outcome_reply(handle, "outcome_unknown", True)
            for event in ("eof", "exit_ok", "finish"): core.sync_outcome_event(handle, event)
            self.assertEqual(core.sync_outcome_info(handle)["outcome"], "unknown")
        finally:
            core.sync_outcome_close(handle)

    def test_lifetime_threads_and_invalid_transitions(self):
        handle = core.sync_outcome_open()
        try:
            for value in (None, True, 2, b"finish"):
                with self.subTest(value=value), self.assertRaises(TypeError):
                    core.sync_outcome_event(handle, value)
            with self.assertRaises(ValueError):
                core.sync_outcome_event(handle, "unknown")
            for event in ("reply_ack", "reply_reject", "close_ack"):
                with self.subTest(event=event), self.assertRaises(core.Error):
                    core.sync_outcome_event(handle, event)
            self.assertFalse(core.sync_outcome_info(handle)["attempted"])
            failures = []
            def other_thread():
                try:
                    core.sync_outcome_info(handle)
                except RuntimeError as error:
                    failures.append(error)
            thread = threading.Thread(target=other_thread)
            thread.start(); thread.join()
            self.assertEqual(len(failures), 1)
        finally:
            core.sync_outcome_close(handle)
        core.sync_outcome_close(handle)
        with self.assertRaises(RuntimeError): core.sync_outcome_info(handle)
        with self.assertRaises(RuntimeError): core.sync_outcome_event(handle, "finish")
        for value in (None, 1, object()):
            with self.subTest(value=value), self.assertRaises((ValueError, TypeError)):
                core.sync_outcome_info(value)


def allocation_sweep():
    import _testcapi
    failures = 0
    for position in range(100):
        handle = None
        _testcapi.set_nomemory(position, position + 1)
        try:
            handle = core.sync_outcome_open()
        except MemoryError:
            failures += 1
        finally:
            _testcapi.remove_mem_hooks()
        if handle is not None:
            core.sync_outcome_close(handle)
    for position in range(100):
        handle = core.sync_outcome_open()
        core.sync_outcome_event(handle, "mutation_attempt")
        core.sync_outcome_event(handle, "framing")
        core.sync_outcome_event(handle, "finish")
        _testcapi.set_nomemory(position, position + 1)
        try:
            core.sync_outcome_info(handle)
        except MemoryError:
            failures += 1
        finally:
            _testcapi.remove_mem_hooks()
        assert core.sync_outcome_info(handle)["outcome"] == "unknown"
        core.sync_outcome_close(handle)
    for operation in ("request", "reply", "event"):
        for position in range(100):
            handle = core.sync_outcome_open()
            if operation != "request": core.sync_outcome_request(handle, "publish")
            _testcapi.set_nomemory(position, position + 1)
            try:
                if operation == "request": core.sync_outcome_request(handle, "publish")
                elif operation == "reply": core.sync_outcome_reply(handle, "outcome_unknown", True)
                else: core.sync_outcome_event(handle, "framing")
            except MemoryError:
                failures += 1
            finally:
                _testcapi.remove_mem_hooks()
            core.sync_outcome_close(handle)
    assert failures > 0
    print(f"sync outcome allocation: {failures} injected host failures; 500 scoped calls; sticky cleanup passed")


def memory_sweep():
    import tracemalloc
    def exercise():
        for _ in range(1000):
            assert run(("mutation_attempt", "reply_ack", *CLEAN))["outcome"] == "acknowledged"
            assert run(("mutation_attempt", "reply_reject", "framing", "finish"))["outcome"] == "unknown"
    exercise(); gc.collect(); tracemalloc.start(); exercise(); gc.collect()
    before = tracemalloc.get_traced_memory()[0]
    for _ in range(3): exercise(); gc.collect()
    after, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
    assert after - before <= 4096, (before, after, peak)
    print(f"sync outcome memory: retained delta {after-before} bytes; peak {peak}; 10000 scoped sessions")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv: allocation_sweep()
    elif "--memory-sweep" in sys.argv: memory_sweep()
    else: unittest.main()
