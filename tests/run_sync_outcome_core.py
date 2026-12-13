"""Observe separate one-C-call steps; Quint decides native/Python parity."""
import argparse
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

EVENTS = ("read_request", "mutation_attempt", "close_request", "reply_ack",
          "reply_reject", "reply_uncertain", "terminal_reject", "close_ack", "eof",
          "exit_ok", "exit_failed", "transport", "framing", "timeout", "cancel",
          "noise", "close_failed", "finish")
CLEAN = ["2", "7", "8", "9", "17"]


def histories():
    cases = {"clean_ack": ["1", "3", *CLEAN], "clean_reject": ["1", "4", *CLEAN],
             "read_clean": ["0", "3", *CLEAN], "no_reply": ["1", "17"],
             "terminal_reject": ["request:publish", "terminal_reject", "8", "9", "17"],
             "mixed": ["1", "3", "1", "4", *CLEAN],
             "mapped_ack": ["request:publish", "reply:", *CLEAN],
             "mapped_reject": ["request:publish_batch", "reply:conflict", *CLEAN],
             "cas_false": ["request:cas_metadata", "cas_false", *CLEAN],
             "mapped_uncertain": ["request:publish", "reply:outcome_unknown", "17"],
             "mapped_read_uncertain": ["request:tip", "reply:transport_error", "17"],
             "invalid": ["3", "7", "-1", "100", "1", "0", "3", *CLEAN, "14", "17"],
             "early_eof": ["1", "3", "8", "17"]}
    for phase, prefix in (("prewrite", ["0"]), ("partial_request", ["1"]),
                          ("early_ack", ["1", "3"]), ("early_reject", ["1", "4"])):
        for fault in ("eof", "exit_failed", "transport", "framing", "timeout", "cancel", "noise", "close_failed"):
            cases[phase + "_" + fault] = [*prefix, str(EVENTS.index(fault)), "11", "17"]
    return {name: ["create", *events, "inspect", "destroy"] for name, events in cases.items()}


def python_observe(steps):
    handle = None
    rows = []
    for op in steps:
        row = dict(op=op, status="ok", attempted=False, finalized=False, uncertain=False, outcome="", failure="")
        try:
            if op == "create": handle = core.sync_outcome_open()
            elif op == "destroy": core.sync_outcome_close(handle); handle = None
            elif op == "inspect":
                info = core.sync_outcome_info(handle)
                row.update(info, outcome=info["outcome"] or "")
            elif op.startswith("request:"): core.sync_outcome_request(handle, op[8:])
            elif op.startswith("reply:"): core.sync_outcome_reply(handle, op[6:])
            elif op == "cas_false": core.sync_outcome_reply(handle, None, False, False)
            elif op == "terminal_reject": core.sync_outcome_reply(handle, "conflict", True)
            else:
                value = int(op)
                if not 0 <= value < len(EVENTS):
                    # Binding strings cannot express invalid enums; use an
                    # impossible transition for the equivalent API misuse.
                    core.sync_outcome_event(handle, "close_ack")
                else: core.sync_outcome_event(handle, EVENTS[value])
        except core.Error as error:
            row["status"] = error.args[0]
        rows.append(row)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    observations, traces = [], []
    for name, steps in histories().items():
        result = subprocess.run([str(args.fixture.absolute()), *steps], check=True, capture_output=True, text=True)
        native = [json.loads(line) for line in result.stdout.splitlines()]
        for implementation, rows in (("native", native), ("python", python_observe(steps))):
            observations.append(dict(name=name, implementation=implementation, attempts=rows))
            traces.append([dict(op=step, args=[]) for step in steps])
    with TemporaryDirectory(prefix="m21-outcome-core-", dir=Path.cwd()) as directory:
        verdicts = evaluate(quint_command(args), args.rules.absolute(), Path(directory).resolve(strict=True), observations)
        check_verdicts(traces, observations, verdicts)
    print(f"Session outcome core: {len(observations)} independent native/Python histories; {sum(map(len, traces))} single-call steps accepted by Quint")


if __name__ == "__main__": main()
