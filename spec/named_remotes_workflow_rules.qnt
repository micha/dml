module named_remotes_workflow_rules {
  type Attempt = { op: str, args: List[str], status: str, rows: List[str], tracking: List[str], payload: str, helperBackend: str,
    beforeRows: List[str], beforeTracking: List[str], tags: List[str], beforeTags: List[str], beforeExport: List[str], afterExport: List[str],
    importRows: List[str], removed: int, refs: int, reachable: int, unreachable: int }
  type Observation = { attempts: List[Attempt] }
  pure val modes = List("filesystem", "ssh", "s3", "plugin", "duplicate", "nested_duplicate", "nonobject", "unknown",
    "runtime", "credential", "nested_credential", "piece_budget", "nested_piece_budget", "oversize", "backend", "nonfinite", "relative", "nul", "surrogate",
    "tracking_argument", "tracking_duplicate", "noncanonical", "remove_active", "remove_partial", "remove_stale",
    "remove_mismatch", "fetch_race", "retarget_partial", "retarget_mismatch", "retarget", "remove", "exports", "gc",
    "remove_tags_omitted", "remove_tags_stale", "remove_tags_argument", "remove_tags_duplicate", "retarget_tags_omitted")
  pure val origin = "6f726967696e"
  pure val origin2 = "6f726967696e32"
  pure val ssh = "737368"
  pure val one = "7b22686f7374223a226f6e65227d"
  pure val two = "7b22686f7374223a2274776f227d"
  pure val a = "d371ef52cac51307726f79c02f367a56"
  pure val b = "964f70d29d2e06523c0fded8f1d94528"
  pure val definitions = List(origin, ssh, one, origin2, ssh, two)
  pure val otherTracking = List(origin2, "61", a)
  pure val tagTracking = List(origin, "61", a, origin2, "61", a)
  pure def tracking(race: bool): List[str] = List(origin, "61", a, origin, "7a", if (race) b else a).concat(otherTracking)
  pure val rejected = Set("duplicate", "nested_duplicate", "nonobject", "unknown", "runtime", "credential", "nested_credential",
    "piece_budget", "nested_piece_budget", "backend", "nonfinite", "relative", "nul", "surrogate", "oversize")
  pure val rollbacks = Set("tracking_argument", "tracking_duplicate", "remove_active", "remove_partial", "remove_stale",
    "remove_mismatch", "fetch_race", "retarget_partial", "retarget_mismatch",
    "remove_tags_omitted", "remove_tags_stale", "remove_tags_argument", "remove_tags_duplicate", "retarget_tags_omitted")
  pure def verdict(row: Attempt): str = {
    val mode = row.op
    if (rejected.contains(mode)) {
      if (row.status == (if (mode == "oversize") "invalid_bounds" else "invalid_argument") and
          row.rows == List() and row.tracking == List() and row.tags == List()) "pass" else "rejected_target"
    } else if (rollbacks.contains(mode)) {
      val expectedStatus = if (Set("tracking_argument", "tracking_duplicate", "remove_tags_argument", "remove_tags_duplicate").contains(mode)) "invalid_argument" else "invalid_state"
      if (row.status == expectedStatus and row.beforeRows == definitions and row.rows == definitions and
          row.beforeTracking == tracking(mode == "fetch_race") and row.tracking == row.beforeTracking and
          row.beforeTags == tagTracking and row.tags == row.beforeTags) "pass" else "rollback"
    } else if (mode == "retarget" or mode == "remove") {
      val expected = if (mode == "remove") List(origin2, ssh, two) else List(origin, ssh, two, origin2, ssh, two)
      if (row.status == "ok" and row.beforeRows == definitions and row.beforeTracking == tracking(false) and
          row.rows == expected and row.tracking == otherTracking and row.beforeTags == tagTracking and
          row.tags == otherTracking) "pass" else "atomic_replace"
    } else if (mode == "noncanonical") {
      if (row.status == "integrity_error" and row.rows == List(origin, ssh, "7b22686f7374223a20226f6e65227d")) "pass" else "stored_canonical"
    } else if (mode == "exports") {
      if (row.status == "ok" and row.rows == List(origin, ssh, one) and row.importRows == List() and
          row.beforeExport.length() == 1 and row.afterExport == row.beforeExport) "pass" else "transfer_leak"
    } else if (mode == "gc") {
      if (row.status == "ok" and row.removed == 3 and row.refs == 0 and row.reachable == 0 and row.unreachable == 0 and
          row.rows == List(origin, ssh, one) and row.tracking == List() and row.tags == List()) "pass" else "remote_retention"
    } else {
      val expected = Map(
        "filesystem" -> List(origin, "66696c6573797374656d", "7b227265706f7369746f7279223a222f61227d"),
        "ssh" -> List(origin, ssh, one),
        "s3" -> List(origin, "7333", "7b226275636b6574223a226578616d706c652d6275636b6574222c22707265666978223a2273636f7065222c22726567696f6e223a2275732d656173742d31227d"),
        "plugin" -> List(origin, "637573746f6d", "7b2261223a225c7530306539222c227a223a327d")
      )
      if (not(expected.keys().contains(mode))) "unknown_workflow"
      else if (row.status == "ok" and row.rows == expected.get(mode) and row.payload == expected.get(mode)[2] and
        row.helperBackend == expected.get(mode)[1] and row.importRows == expected.get(mode) and row.tracking == List()) "pass" else "canonical_target"
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append(row.op)) == modes
  pure val control: Attempt = { op: "retarget", args: List(), status: "ok", rows: List(origin, ssh, two, origin2, ssh, two),
    tracking: otherTracking, tags: otherTracking, beforeTags: tagTracking,
    payload: "", helperBackend: "", beforeRows: definitions, beforeTracking: tracking(false),
    beforeExport: List(), afterExport: List(), importRows: List(), removed: 0, refs: 0, reachable: 0, unreachable: 0 }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict({ ...control, rows: definitions }) == "atomic_replace",
    verdict({ ...control, tracking: tracking(false) }) == "atomic_replace",
    verdict({ ...control, tags: tagTracking }) == "atomic_replace",
    verdict({ ...control, op: "remove_partial", status: "invalid_state", rows: definitions,
      tracking: tracking(false), tags: tagTracking }) == "pass",
    verdict({ ...control, op: "remove_partial", status: "invalid_state", rows: definitions }) == "rollback",
    verdict({ ...control, op: "duplicate", status: "ok", rows: List(), tracking: List() }) == "rejected_target",
    verdict({ ...control, op: "exports", rows: List(origin, ssh, one), beforeExport: List("a"),
      afterExport: List("c") }) == "transfer_leak",
    verdict({ ...control, op: "gc", rows: List(origin, ssh, one), tracking: List(), removed: 0 }) == "remote_retention",
  }
}
