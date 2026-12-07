module maintenance_rules {
  import ref_rules.Change from "./ref_rules"
  import maintenance_fixture.* from "./maintenance_fixture"
  type Attempt = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  pure def matchesMaintenance(actual: Attempt, expected: Check): bool = all {
    actual.op == expected.op, actual.args == expected.args, actual.status == expected.status,
    actual.value == expected.value, actual.count == expected.count,
    actual.changes == expected.changes, actual.otherChanges == List(),
    if (expected.stats) actual.items.length() == 23 and actual.items.slice(12, 23) == expected.items
      else actual.items == expected.items,
  }
  pure def historyVerdicts(row: Observation): List[str] = {
    val candidates = maintenanceChecks.select(checks => checks.length() == row.attempts.length() and
      checks.indices().forall(i => checks[i].op == row.attempts[i].op and checks[i].args == row.attempts[i].args))
    if (candidates.length() != 1) List("unknown_history") else
      range(0, row.attempts.length()).foldl(List(), (out, i) =>
        out.append(if (matchesMaintenance(row.attempts[i], candidates[0][i])) "ok" else "mismatch"))
  }
  pure def verdictAccepted(verdict: str): bool = verdict == "ok"
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool =
    evidence.length() == maintenanceChecks.length() and verdicts.length() == maintenanceChecks.length() and
    evidence.indices().forall(i => evidence[i].attempts.length() == maintenanceChecks[i].length() and
      maintenanceChecks[i].indices().forall(j => evidence[i].attempts[j].op == maintenanceChecks[i][j].op and
        evidence[i].attempts[j].args == maintenanceChecks[i][j].args)) and
    verdicts.indices().forall(i => verdicts[i].length() == maintenanceChecks[i].length() and
      verdicts[i].indices().forall(j => verdictAccepted(verdicts[i][j])))
  pure val sample = statsMaintenance(1)
  pure val statsAttempt: Attempt = { op: sample.op, args: sample.args, status: "ok", value: "", count: 0,
    items: List("67108864", "4096", "1", "0", "1", "0", "2", "2", "4", "1", "126", "1").concat(sample.items),
    changes: List(), otherChanges: List() }
  pure val controlEvidence: List[Observation] = maintenanceChecks.foldl(List(), (rows, checks) =>
    rows.append({ attempts: checks.foldl(List(), (attempts, check) => attempts.append({
      op: check.op, args: check.args, status: check.status, value: check.value, count: check.count,
      items: if (check.stats) statsAttempt.items.slice(0, 12).concat(check.items) else check.items,
      changes: check.changes, otherChanges: List() })) }))
  pure val controlVerdicts = controlEvidence.foldl(List(), (out, row) => out.append(historyVerdicts(row)))
  pure val controlsPass = coveragePass(controlEvidence, controlVerdicts) and
    not(coveragePass(List(controlEvidence[0], controlEvidence[0]), controlVerdicts)) and
    matchesMaintenance(statsAttempt, sample) and
    not(matchesMaintenance({ ...statsAttempt, items: statsAttempt.items.replaceAt(13, "0") }, sample)) and
    not(matchesMaintenance({ ...statsAttempt, changes: List(datumAdded) }, sample)) and
    not(matchesMaintenance({ ...statsAttempt, otherChanges: List(schemaAdded) }, sample)) and
    not(matchesMaintenance({ ...statsAttempt, status: "integrity_error" }, sample))
}
