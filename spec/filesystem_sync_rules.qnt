module filesystem_sync_rules {
  import filesystem_sync_histories.* from "./filesystem_sync_histories"

  type Attempt = { op: str, args: List[str], code: int, stdout: List[List[str]],
    stderr: List[List[str]], source: str, destination: str }
  type Observation = { scenario: int, attempts: List[Attempt] }
  type Ids = str -> str
  type Match = { ids: Ids, valid: bool }

  pure def matchCell(state: Match, cell: Cell, actual: str): Match =
    if (not(state.valid)) state
    else if (cell.kind == "text") { ...state, valid: cell.value == actual }
    else if (cell.kind == "id") { ...state, valid:
      state.ids.keys().contains(cell.value) and state.ids.get(cell.value) == actual }
    else if (cell.kind == "capture" and actual != "" and not(state.ids.keys().contains(cell.value))
      and not(state.ids.keys().exists(alias => state.ids.get(alias) == actual)))
      { ...state, ids: state.ids.put(cell.value, actual) }
    else { ...state, valid: false }

  pure def matchRows(ids: Ids, expected: List[List[Cell]], actual: List[List[str]]): Match = {
    val start = { ids: ids, valid: expected.length() == actual.length() }
    if (not(start.valid)) start
    else range(0, expected.length()).foldl(start, (state, i) => {
      if (expected[i].length() != actual[i].length()) { ...state, valid: false }
      else range(0, expected[i].length()).foldl(state, (row, j) => matchCell(row, expected[i][j], actual[i][j]))
    })
  }

  pure def diagnosticMatches(expected: List[str], actual: List[List[str]]): bool =
    if (expected.length() == 0) actual.length() == 0
    else if (actual.length() != 1 or actual[0].length() != 3) false
    else actual[0][0] == expected[0] and actual[0][1] == expected[1]

  pure def parserDiagnostic(expected: List[str], actual: List[List[str]]): bool =
    if (actual.length() == 0 or expected.length() != 2) false
    else {
      val last = actual[actual.length() - 1]
      if (last.length() != 3) false else last[1] == expected[0] and last[2] == expected[1]
    }

  pure def compare(ids: Ids, expected: Step, actual: Attempt): (Ids, str) = {
    val output = matchRows(ids, expected.output, actual.stdout)
    val diagnostics = if (expected.code == 2) parserDiagnostic(expected.diagnostic, actual.stderr)
      else if (expected.label == "exact-fetch-source-moved") actual.stderr == List(expected.diagnostic)
      else diagnosticMatches(expected.diagnostic, actual.stderr)
    val verdict = if (expected.call != { op: actual.op, args: actual.args }) "wrong_request"
      else if (expected.code != actual.code) "wrong_exit"
      else if (not(diagnostics)) "wrong_diagnostic"
      else if (expected.source != actual.source) "wrong_source_inventory"
      else if (expected.destination != actual.destination) "wrong_destination_inventory"
      else if (not(output.valid)) "wrong_output"
      else expected.label
    (output.ids, verdict)
  }

  pure def historyVerdicts(observed: Observation): List[str] = {
    if (not(scenarios.indices().contains(observed.scenario))) List("missing_history")
    else {
      val expected = scenarios[observed.scenario]
      if (observed.attempts.length() != expected.length()) List("wrong_step_count")
      else range(0, expected.length()).foldl({ ids: Map(), verdicts: List() }, (state, i) => {
        val (ids, verdict) = compare(state.ids, expected[i], observed.attempts[i])
        { ids: ids, verdicts: state.verdicts.append(verdict) }
      }).verdicts
    }
  }

  pure val required = Set("tip-uninitialized", "tip-exact", "tip-after-move", "tip-missing", "push-uninitialized", "push-create", "push-same", "push-same-stale", "push-fast-forward",
    "push-divergent", "push-stale", "push-second-parent", "push-missing", "push-retained", "fetch-create",
    "fetch-stale", "fetch-divergent", "fetch-same", "fetch-rewind", "fetch-missing", "fetch-local-head",
    "fetch-retained", "fetch-other-remote", "fetch-other-ref", "inspect-tracking", "apply-stale-head",
    "apply-stale-tracking", "inspect-rewound", "apply-rewind", "inspect-offline", "apply-second-parent",
    "apply-same", "inspect-unresolved", "apply-create", "apply-retained", "apply-tracking-unchanged",
    "apply-other-tracking-unchanged", "exact-fetch-source-moved", "exact-fetch-invalid-id", "exact-fetch-selected",
    "exact-fetch-stale-destination", "exact-push-both-selectors", "exact-push-neither-selector", "exact-push-by-id",
    "exact-push-missing-id", "exact-fetch-missing-source", "exact-push-retained", "exact-fetch-retained", "exact-other-head")
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or required.contains(verdict)
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool = all {
    evidence.length() == scenarios.length(),
    evidence.indices().forall(i => evidence[i].scenario == i),
    required.subseteq(verdicts.indices().fold(Set(), (seen, i) =>
      seen.union(verdicts[i].indices().map(j => verdicts[i][j]))))
  }

  pure val stale = reject("fetch-stale", fetch("main", "origin", "root"), "destination", "invalid_state")
  pure val failed: Attempt = { op: stale.call.op, args: stale.call.args, code: 1, stdout: List(),
    stderr: List(List("destination", "invalid_state", "ref changed")), source: "same", destination: "same" }
  pure val success = receive("push-create", push("main", "absent"), "root", "changed")
  pure val ids = Map("root" -> "original", "left" -> "child")
  pure val accepted: Attempt = { op: success.call.op, args: success.call.args, code: 0, stdout: List(List("original")),
    stderr: List(), source: "same", destination: "changed" }
  pure val retained = inspect("fetch-other-ref", "left", "origin", "left", List(left, root))
  pure val reread: Attempt = { op: retained.call.op, args: retained.call.args, code: 0,
    stdout: List(List("child"), List("child", "1", "736e617073686f74", "20", "original"),
      List("original", "1", "736e617073686f74", "10")),
    stderr: List(), source: "unobserved", destination: "unobserved" }
  pure val controlsPass = all {
    compare(ids, stale, failed)._2 == "fetch-stale",
    compare(ids, stale, { ...failed, destination: "changed" })._2 == "wrong_destination_inventory",
    compare(ids, stale, { ...failed, stderr: List(List("source", "invalid_state", "wrong stage")) })._2
      == "wrong_diagnostic",
    compare(ids, success, accepted)._2 == "push-create",
    compare(ids, success, { ...accepted, source: "changed" })._2 == "wrong_source_inventory",
    compare(ids, success, { ...accepted, stdout: List(List("child")) })._2 == "wrong_output",
    compare(ids, retained, reread)._2 == "fetch-other-ref",
    compare(ids, retained, { ...reread, stdout: List(reread.stdout[0], reread.stdout[1]) })._2 == "wrong_output"
  }
}
