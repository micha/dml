"""Interpret Quint request histories against native DML and report Quint's verdicts."""

import argparse
import json
from pathlib import Path
from platform import machine
import re
from reprlib import repr as short_repr
from shutil import copyfile
import subprocess
import sys
from tempfile import TemporaryDirectory

from replay_core import Suite


# Evaluating all live observations is heavier than loading the request histories.
# Meson separately bounds the complete replay and verdict run. Intel macOS
# workers need more time for the widest verdict inputs, even in serial CI.
HISTORY_TIMEOUT = 60
VERDICT_TIMEOUT = 210 if sys.platform == "darwin" and machine() == "x86_64" else 120
# Large nested literals make Quint's type/effect analysis disproportionately slow.
EVIDENCE_BATCH_SIZE = 16


def absolute_path(path):
    # Preserve the intended path if Meson passes a relative build artifact.
    return Path(path).absolute()


def add_quint_arguments(parser):
    parser.add_argument("quint", type=absolute_path, help="Quint executable (or Node with --quint-script)")
    parser.add_argument("--quint-script", type=absolute_path, help="run this Quint JavaScript entry point with Node")


def quint_command(args):
    return [args.quint] if args.quint_script is None else [args.quint, args.quint_script]


def quint_state(quint, source, output, fields, *, timeout, init="init"):
    output.unlink(missing_ok=True)
    result = subprocess.run(
        [*quint, "run", source, "--backend=typescript", f"--init={init}",
         "--max-samples=1", "--max-steps=0", "--seed=1", "--verbosity=0", f"--out-itf={output}"],
        capture_output=True, text=True, timeout=timeout,
    )
    if result.returncode or not output.is_file():
        raise ValueError(f"Quint failed for {source.name}/{init}:\n{result.stdout}{result.stderr}")
    trace = json.loads(output.read_text(encoding="utf-8"))
    match trace:
        case {"#meta": {"status": "ok"}, "vars": list(names), "states": [dict(state)]}:
            if all(isinstance(name, str) for name in names) and set(names) == fields <= state.keys():
                return state
    raise ValueError(f"Expected one successful Quint ITF state for {source.name}/{init}")


def read_histories(quint, source, output, initializers):
    histories = []
    groups = []
    for init in initializers:
        group = quint_state(quint, source, output, {"histories"}, timeout=HISTORY_TIMEOUT, init=init)["histories"]
        if not isinstance(group, list) or not group:
            raise ValueError(f"{init}: expected a nonempty list of histories")
        if group in groups:
            raise ValueError(f"{init}: expected different requests from previous initializers")
        for index, history in enumerate(group, 1):
            if not isinstance(history, list) or not history:
                raise ValueError(f"{init}, history {index}: expected a nonempty list of requests")
            for step, request in enumerate(history, 1):
                if (not isinstance(request, dict) or set(request) != {"op", "args"}
                        or not isinstance(request["op"], str)
                        or not re.fullmatch(r"[a-z][a-z0-9_]*", request["op"])
                        or not isinstance(request["args"], list)
                        or not all(isinstance(arg, str) for arg in request["args"])):
                    raise ValueError(f"{init}, history {index}, step {step}: "
                                     f"invalid request {short_repr(request)}")
        groups.append(group)
        histories.extend(group)
    if not histories:
        raise ValueError("Expected at least one history initializer")
    return histories


def replay_step(operations, directory, step, request):
    operation = operations.get(request["op"])
    context = f"{directory.name}, step {step}: {short_repr(request)}"
    if operation is None:
        raise ValueError(f"{context}: unknown operation")
    try:
        attempt = operation(*request["args"])
    except Exception as error:
        raise ValueError(f"{context}: {error}") from error
    if not isinstance(attempt, dict):
        raise ValueError(f"{context}: operation must return an observation record")
    return attempt


def replay_history(suite, directory, requests, *, ref_inspection_fixture=False, remote_inspection_fixture=False,
                   index_error_fixture=False):
    directory.mkdir()
    # Setup is outside the API request sequence. Every replay request below still
    # invokes one public operation; the scanner never judges its observations.
    if ref_inspection_fixture and any(request == {"op": "repo_open", "args": ["ref-damage", "existing"]}
                                      for request in requests):
        path = directory / "ref-damage"
        path.mkdir()
        subprocess.run([suite.scanner, "--seed-ref-inspection", path], check=True)
    if remote_inspection_fixture and any(request == {"op": "repo_open", "args": ["remote-damage", "existing"]}
                                         for request in requests):
        path = directory / "remote-damage"
        path.mkdir()
        subprocess.run([suite.scanner, "--seed-remote-inspection", path], check=True)
    if index_error_fixture and any(request == {"op": "repo_open", "args": ["error-damage", "existing"]}
                                   for request in requests):
        path = directory / "error-damage"
        path.mkdir()
        subprocess.run([suite.scanner, "--seed-index-error", path], check=True)
    fixture_args = {"requests": requests} if isinstance(suite, Suite) else {}
    with suite.history(directory, **fixture_args) as replay:
        return {"attempts": [replay_step(replay.operations, directory, step, request)
                             for step, request in enumerate(requests, 1)]}


def quint_record(fields):
    if not all(re.fullmatch(r"[a-zA-Z][a-zA-Z0-9_]*", key) for key in fields):
        raise ValueError(f"Cannot encode Quint evidence record fields: {short_repr(list(fields))}")
    return "{ " + ", ".join(f"{key}: {expression}" for key, expression in fields.items()) + " }"


def quint_literal(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    # Quint 0.33.1 preserves backslashes in source string literals. Embed only
    # printable ASCII without quotes or backslashes; adapters can hex-encode bytes.
    if isinstance(value, str) and re.fullmatch(r"[\x20-\x21\x23-\x5b\x5d-\x7e]*", value):
        return json.dumps(value)
    if isinstance(value, dict):
        return quint_record({key: quint_literal(item) for key, item in value.items()})
    if isinstance(value, list):
        return "List(" + ", ".join(map(quint_literal, value)) + ")"
    raise ValueError(f"Cannot encode Quint evidence value: {short_repr(value)}")


def quint_attempt_with_refs(attempt, atoms):
    if not isinstance(attempt.get("refs"), list):
        raise ValueError("Quint reference snapshots require a refs list")
    ids = []
    for ref in attempt["refs"]:
        if not isinstance(ref, dict) or ref.keys() != {"name", "target"} or not all(
                isinstance(value, str) for value in ref.values()):
            raise ValueError("Quint reference snapshots require exact name and target strings")
        ids.append(atoms.setdefault((ref["name"], ref["target"]), len(atoms)))
    fields = {key: quint_literal(value) for key, value in attempt.items() if key != "refs"}
    fields["refs"] = f"refSnapshot({quint_literal(ids)})"
    return quint_record(fields)


def quint_evidence(observations, *, attempt_defaults=None, intern_refs=False):
    """Declare small batches, then assemble typed rows in replay order."""
    if attempt_defaults is not None:
        if intern_refs:
            raise ValueError("reference snapshots are not supported in columnar evidence")
        return quint_columnar_evidence(observations, attempt_defaults)
    atoms = {}
    lines = []
    rows = []
    for history, row in enumerate(observations):
        attempts = row["attempts"]
        batches = []
        for start in range(0, len(attempts), EVIDENCE_BATCH_SIZE):
            batch = f"evidenceBatch{history}_{start}"
            batches.append(batch)
            rows_in_batch = attempts[start:start + EVIDENCE_BATCH_SIZE]
            expressions = ", ".join(quint_attempt_with_refs(attempt, atoms) if intern_refs else quint_literal(attempt)
                                    for attempt in rows_in_batch)
            lines.append(f"  pure val {batch} = List({expressions})\n")
        fields = {key: quint_literal(value) for key, value in row.items() if key != "attempts"}
        if len(batches) == 1:
            fields["attempts"] = batches[0]
        else:
            batch_list = ", ".join(batches)
            fields["attempts"] = f"List({batch_list}).foldl(List(), (out, batch) => out.concat(batch))"
        name = f"evidenceHistory{history}"
        rows.append(name)
        lines.append(f"  pure val {name}: Observation = {quint_record(fields)}\n")
    lines.append(f"  pure val evidence: List[Observation] = List({', '.join(rows)})\n")
    if intern_refs:
        references = [{"name": name, "target": target} for name, target in atoms]
        lines[:0] = [f"  pure val refAtoms: List[Ref] = {quint_literal(references)}\n",
                     "  pure def refSnapshot(ids: List[int]): List[Ref] = "
                     "ids.foldl(List(), (out, index) => out.append(refAtoms[index]))\n"]
    return "".join(lines)


def quint_columnar_evidence(observations, attempt_defaults):
    """Reconstruct full Attempt records from sparse columns in one typed constructor."""
    defaults = {key: quint_literal(value) for key, value in attempt_defaults.items()}
    columns = {key: [] for key in defaults}
    rows = []
    offset = 0
    for row in observations:
        attempts = row["attempts"]
        fields = {key: quint_literal(value) for key, value in row.items() if key != "attempts"}
        fields["attempts"] = f"evidenceRange({offset}, {offset + len(attempts)})"
        rows.append(quint_record(fields))
        for attempt in attempts:
            if attempt.keys() != defaults.keys():
                raise ValueError("Quint attempt fields do not match evidence defaults")
            for key, value in attempt.items():
                # Compare encoded expressions: equal Python bools and ints differ in Quint.
                expression = quint_literal(value)
                if expression != defaults[key]:
                    columns[key].append(f"{offset} -> {expression}")
            offset += 1

    lines = []
    fields = {}
    # Avoid inferring and unifying one wide record type per step. A bounded
    # literal per column batch also limits the size of each inference problem.
    column_batch_size = 32
    for key, entries in columns.items():
        source = f"evidenceColumn_{key}"
        if not entries:
            fields[key] = defaults[key]
            continue
        batches = []
        for start in range(0, len(entries), column_batch_size):
            batch = f"evidenceBatch_{key}_{start}"
            batches.append(batch)
            literals = ", ".join(entries[start:start + column_batch_size])
            lines.append(f"  pure val {batch} = Map({literals})\n")
        if len(batches) == 1:
            source = batches[0]
        else:
            lines.append(f"  pure val {source} = List({', '.join(batches)}).foldl(Map(), (out, batch) => "
                         "batch.keys().fold(out, (acc, key) => acc.put(key, batch.get(key))))\n")
        fields[key] = f"if ({source}.keys().contains(i)) {source}.get(i) else {defaults[key]}"
    lines.append(f"  pure def evidenceAt(i: int): Attempt = {quint_record(fields)}\n")
    lines.append("  pure def evidenceRange(start: int, end: int): List[Attempt] = "
                 "range(start, end).foldl(List(), (out, i) => out.append(evidenceAt(i)))\n")
    lines.append(f"  pure val evidence: List[Observation] = List({', '.join(rows)})\n")
    return "".join(lines)


def evaluate(quint, rules, directory, observations, imports=(), *, attempt_defaults=None, intern_refs=False):
    # The rule module exports a common interface; Observation is suite-specific.
    if not re.fullmatch(r"[a-z][a-z0-9_]*", rules.stem):
        raise ValueError(f"Invalid Quint rules module name: {rules.stem!r}")
    for source in (rules, *imports):
        destination = directory / source.name
        if destination.exists() or source.name == "trace_observations.qnt":
            raise ValueError(f"Duplicate or reserved Quint module path: {source.name}")
        copyfile(source, destination)
    module = directory / "trace_observations.qnt"
    evidence = quint_evidence(observations, attempt_defaults=attempt_defaults, intern_refs=intern_refs)
    module.write_text(
        'module trace_observations {\n'
        f'  import {rules.stem}.* from "./{rules.stem}"\n'
        f'{evidence}'
        '  var verdicts: List[List[str]]\n'
        '  var accepting: List[List[bool]]\n'
        '  var coverage: bool\n'
        '  var controls: bool\n'
        '  action init = {\n'
        '    val results = evidence.foldl(List(), (out, row) => out.append(historyVerdicts(row)))\n'
        '    all {\n'
        "      verdicts' = results,\n"
        "      accepting' = results.foldl(List(), (out, row) =>\n"
        '        out.append(row.foldl(List(), (flags, verdict) => flags.append(verdictAccepted(verdict))))),\n'
        "      coverage' = coveragePass(evidence, results),\n"
        "      controls' = controlsPass\n"
        '    }\n'
        '  }\n'
        "  action step = all { verdicts' = verdicts, accepting' = accepting,\n"
        "                      coverage' = coverage, controls' = controls }\n"
        '}\n', encoding="utf-8",
    )
    return quint_state(quint, module, directory / "verdicts.itf.json",
                       {"verdicts", "accepting", "coverage", "controls"}, timeout=VERDICT_TIMEOUT)


def check_verdicts(histories, observations, state):
    if state["controls"] is not True:
        raise ValueError("A fabricated observation escaped a Quint rule")
    verdict_rows, acceptance_rows = state["verdicts"], state["accepting"]
    if not all(isinstance(rows, list) and len(rows) == len(histories)
               for rows in (verdict_rows, acceptance_rows)):
        raise ValueError("Expected one Quint verdict row per history")
    rows = zip(histories, observations, verdict_rows, acceptance_rows, strict=True)
    for index, (history, evidence, verdicts, accepting) in enumerate(rows, 1):
        if (not all(isinstance(row, list) and len(row) == len(history) for row in (verdicts, accepting))
                or not all(isinstance(verdict, str) for verdict in verdicts)
                or not all(isinstance(flag, bool) for flag in accepting)):
            raise ValueError(f"history {index}: expected one Quint verdict and acceptance flag per step")
        steps = zip(history, evidence["attempts"], verdicts, accepting, strict=True)
        labels = []
        for step, (request, attempt, verdict, accepted) in enumerate(steps, 1):
            context = f"history {index}, step {step}: {short_repr(request)}"
            if accepted is not True:
                raise ValueError(f"{context}: Quint verdict {verdict}; observed {short_repr(attempt)}")
            args = ", ".join(arg if len(arg) <= 80 else short_repr(arg) for arg in request["args"])
            label = f'{request["op"]}({args})'
            status = attempt.get("status", verdict)
            labels.append(f"{label}={status}")
        print(f"history {index}: {', '.join(labels)}")
    if state["coverage"] is not True:
        raise ValueError("Quint's required history coverage was not met")
    print("Quint's synthetic rule controls passed.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--init", action="append", help="history initializer (default: init)")
    parser.add_argument("--python-boundary", action="store_true", help="observe public Python types and errors")
    parser.add_argument("--ref-inspection-fixture", action="store_true",
                        help="externally seed ref-damage repository before applicable core histories")
    parser.add_argument("--remote-inspection-fixture", action="store_true",
                        help="externally seed remote-damage repository before applicable core histories")
    parser.add_argument("--index-error-fixture", action="store_true",
                        help="externally seed error-damage repository from independent golden records")
    parser.add_argument("--quint-module", type=Path, action="append", default=[], help="local Quint rules import")
    add_quint_arguments(parser)
    parser.add_argument("binding", help="daggerml.core import or path to the private replay extension")
    for argument in ("scanner", "histories", "rules"):
        parser.add_argument(argument, type=absolute_path)
    args = parser.parse_args()
    quint = quint_command(args)
    with TemporaryDirectory(prefix="dml-histories-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        histories = read_histories(quint, args.histories, directory / "histories.itf.json", args.init or ["init"])
        if args.python_boundary:
            from replay_python_binding import BindingSuite
            suite = BindingSuite(args.binding, args.scanner)
        else:
            suite = Suite(args.binding, args.scanner)
        observations = [replay_history(suite, directory / f"history-{index}", history,
                                       ref_inspection_fixture=args.ref_inspection_fixture,
                                       remote_inspection_fixture=args.remote_inspection_fixture,
                                       index_error_fixture=args.index_error_fixture)
                        for index, history in enumerate(histories, 1)]
        state = evaluate(quint, args.rules, directory, observations, args.quint_module)
        check_verdicts(histories, observations, state)


if __name__ == "__main__":
    try:
        main()
    except (ImportError, OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"trace interpretation failed: {error}") from error
