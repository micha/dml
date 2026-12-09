module named_tracking_rules {
  import transfer_rules as r from "./transfer_rules"
  import named_tracking_histories as h from "./named_tracking_histories"
  type Observation = r::Observation
  pure val remoteKey = "6d6574612f72656d6f7465732f6f726967696e"
  pure def definition(backend: str, target: str): str =
    if (backend == "filesystem" and target == "A") "444d4c52010a010066696c6573797374656d41"
    else if (backend == "filesystem" and target == "B") "444d4c52010a010066696c6573797374656d42"
    else "different-definition"
  pure def predict(s: r::State, a: r::Attempt): r::Prediction = {
    val args = a.args
    if (a.op == "txn_remote_create") {
      r::ok({ ...s, staged: s.staged.put(remoteKey, definition(args[2], args[3])) }, s.repo)
    } else if (a.op == "txn_remote_delete_expected") {
      r::ok({ ...s, staged: s.staged.keys().exclude(Set(remoteKey)).mapBy(k => s.staged.get(k)) }, s.repo)
    } else if (Set(h::headImport, h::tag).contains(a.op)) {
      val lower = if (a.op == h::headImport) "repo_import_file_tracking" else "repo_import_file_tracking_tag"
      val base = r::importFile(s, lower, args.slice(0, 6).append(args[8]))
      val stored = r::lookup(r::snapshot(s, args[0]), remoteKey)
      if (Set("ok", "invalid_state").contains(base.status) and stored != definition(args[6], args[7]))
        { ...r::outcome(s, args[0], "invalid_state"), value: r::sentinel }
      else base
    } else r::predict(s, a)
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(
    { state: r::initial, verdicts: List() }, (out, a) => {
      val p = predict(out.state, a)
      { state: p.state, verdicts: out.verdicts.append(r::verdict(out.state, p, a)) }
    }).verdicts
  pure def verdictAccepted(v: str): bool = r::verdictAccepted(v)
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val rows = e.foldl(List(), (out, row) => out.concat(row.attempts))
    all { e.length() == 1, v.length() == 1, rows.length() == h::requests.length(),
      Set(h::headImport, h::tag).forall(op => all {
        rows.select(a => a.op == op and a.status == "ok").length() == 2,
        r::hasMatch(rows, a => a.op == op and a.status == "invalid_state"),
        r::hasMatch(rows, a => a.op == op and a.status == "invalid_payload") }) }
  }
  pure val rejected: r::Attempt = { op: h::headImport,
    args: List("dest", "", "scratch", "origin", "main", "none", "filesystem", "A", "out"),
    status: "invalid_state", value: r::sentinel, count: 0, items: List(), changes: List(), otherChanges: List() }
  pure val expected = { ...r::outcome(r::initial, "dest", "invalid_state"), value: r::sentinel }
  pure val controlsPass = all { r::controlsPass,
    r::verdict(r::initial, expected, { ...rejected, status: "ok" }) == "status",
    r::verdict(r::initial, expected, { ...rejected, changes: List(
      { kind: "added", key: remoteKey, before: "", after: definition("filesystem", "A") }) }) == "inventory",
    r::verdict(r::initial, expected, { ...rejected, value: "wrong-target" }) == "value" }
}
