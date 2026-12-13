"""Compact immutable input facts for the exact atomic workflow Quint oracle.

Only repeated typed rows/plans are interned. Reconstructed Attempt values are
identical to the raw observations; all predictions and verdicts remain in Quint.
"""

from pathlib import Path
from shutil import copyfile

from run_histories import quint_literal, quint_state, VERDICT_TIMEOUT


REF_FIELDS = ("kind", "name", "id")
UPDATE_FIELDS = ("kind", "name", "op", "expected", "target", "trackingExpected")
# Four backends each retain exact 256-descriptor plans and ref inventories.
# Keep the larger verdict budget local; ordinary replay stays on its own bound.
ATOMIC_VERDICT_TIMEOUT = 2 * VERDICT_TIMEOUT


def evaluate(quint, rules, directory, observations):
    if len(observations) != 1 or observations[0].keys() != {"attempts"}:
        raise ValueError("atomic evidence requires one ordered workflow observation")
    ref_atoms, update_atoms = {}, {}
    def indices(rows, fields, atoms):
        result = []
        for row in rows:
            if row.keys() != set(fields) or not all(type(row[key]) is str for key in fields):
                raise ValueError("atomic evidence requires exact typed string facts")
            atom = tuple(row[key] for key in fields)
            result.append(atoms.setdefault(atom, len(atoms)))
        return quint_literal(result)
    attempts = []
    for row in observations[0]["attempts"]:
        if row.keys() != {"backend", "label", "status", "updates", "beforeRefs", "afterRefs",
                          "beforeTracking", "afterTracking", "beforeReceipts", "afterReceipts", "acknowledged"}:
            raise ValueError("atomic evidence attempt fields changed")
        fields = [quint_literal(row[key]) for key in ("backend", "label", "status")]
        fields.append(indices(row["updates"], UPDATE_FIELDS, update_atoms))
        fields.extend(indices(row[key], REF_FIELDS, ref_atoms) for key in
                      ("beforeRefs", "afterRefs", "beforeTracking", "afterTracking"))
        fields.extend(quint_literal(row[key]) for key in ("beforeReceipts", "afterReceipts", "acknowledged"))
        attempts.append("makeAttempt(" + ", ".join(fields) + ")")
    def atoms(values, constructor):
        return "List(" + ", ".join(constructor + "(" + ", ".join(quint_literal(item) for item in row) + ")" for row in values) + ")"
    rule_path = Path(directory) / rules.name
    copyfile(rules, rule_path)
    source = Path(directory) / "atomic_observations.qnt"
    source.write_text('module atomic_observations {\n'
        f'  import {rules.stem}.* from "./{rules.stem}"\n'
        '  pure def makeRef(kind: str, name: str, id: str): Ref = { kind: kind, name: name, id: id }\n'
        '  pure def makeUpdate(kind: str, name: str, op: str, expected: str, target: str, trackingExpected: str): Update =\n'
        '    { kind: kind, name: name, op: op, expected: expected, target: target, trackingExpected: trackingExpected }\n'
        f'  pure val refAtoms: List[Ref] = {atoms(ref_atoms, "makeRef")}\n'
        f'  pure val updateAtoms: List[Update] = {atoms(update_atoms, "makeUpdate")}\n'
        '  pure def refSnapshot(ids: List[int]): List[Ref] = ids.foldl(List(), (out, i) => out.append(refAtoms[i]))\n'
        '  pure def updateSnapshot(ids: List[int]): List[Update] = ids.foldl(List(), (out, i) => out.append(updateAtoms[i]))\n'
        '  pure def makeAttempt(b: str, l: str, s: str, us: List[int], br: List[int], ar: List[int],\n'
        '      bt: List[int], at: List[int], bc: int, ac: int, ack: bool): Attempt =\n'
        '    { backend: b, label: l, status: s, updates: updateSnapshot(us), beforeRefs: refSnapshot(br),\n'
        '      afterRefs: refSnapshot(ar), beforeTracking: refSnapshot(bt), afterTracking: refSnapshot(at),\n'
        '      beforeReceipts: bc, afterReceipts: ac, acknowledged: ack }\n'
        f'  pure val evidence: List[Observation] = List({{ attempts: List({", ".join(attempts)}) }})\n'
        '  var verdicts: List[List[str]]\n'
        '  var accepting: List[List[bool]]\n'
        '  var coverage: bool\n'
        '  var controls: bool\n'
        '  action init = {\n'
        '    val results = evidence.foldl(List(), (out, row) => out.append(historyVerdicts(row)))\n'
        '    all { verdicts\' = results,\n'
        '      accepting\' = results.foldl(List(), (out, row) => out.append(row.foldl(List(), (flags, v) => flags.append(verdictAccepted(v))))),\n'
        '      coverage\' = coveragePass(evidence, results), controls\' = controlsPass }\n'
        '  }\n'
        '  action step = all { verdicts\' = verdicts, accepting\' = accepting, coverage\' = coverage, controls\' = controls }\n'
        '}\n', encoding="utf-8")
    return quint_state(quint, source, Path(directory) / "verdicts.itf.json",
                       {"verdicts", "accepting", "coverage", "controls"}, timeout=ATOMIC_VERDICT_TIMEOUT)
