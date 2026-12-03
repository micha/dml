module file_transfer_rules {
  import transfer_rules as r from "./transfer_rules"
  type Change = { kind: str, key: str, before: str, after: str }
  type Attempt = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  import transfer_fixture.* from "./transfer_fixture"
  type Inventory = str -> str
  type State = { inventories: str -> Inventory, open: Set[str], repo: str, txn: str, mode: str, staged: Inventory,
    poisoned: bool, ids: str -> str, buffers: str -> Object, views: str -> Object, bundles: str -> str }
  type Prediction = { state: State, repo: str, status: str, value: str, count: int, items: List[str] }
  pure val exports = Set("repo_export_commit_file", "repo_export_ref_file")
  pure val imports = Set("repo_import_file_expected", "repo_import_file_tracking")
  pure def predict(s: State, a: Attempt): Prediction =  {
    val args = a.args
    if (exports.contains(a.op)) {
      val op = if (a.op == "repo_export_ref_file") "repo_export_ref" else "repo_export_commit"
      val p = r::transfer(s, op, List(args[0], args[1], args[2]))
      if (p.status != "ok") { ...p, value: "" }
      else r::withId(p, args[4], r::exportRoot(s, op, args))
    } else if (imports.contains(a.op)) {
      val op = if (a.op == "repo_import_file_tracking") "repo_import_commit_tracking" else "repo_import_commit_expected"
      val old = List(args[0], args[1]).concat(args.slice(3, args.length()))
      val p = r::transfer(s, op, old)
      if (p.status == "ok") p else { ...p, value: "" }
    } else r::predict(s, a)
  }
  pure def verdict(s: State, p: Prediction, a: Attempt): str =
    if (exports.contains(a.op) and p.status == "ok") {
      if (a.status != "ok" or a.value != p.value) "selection"
      else if (not(r::sameDiff(a, Set()))) "export-mutated"
      else if (not(r::exportMatches(a, r::byId.get(p.value)))) "typed-closure"
      else "pass"
    } else r::verdict(s, p, a, Map())
  pure def historyVerdicts(o: Observation): List[str] =
    o.attempts.foldl({ state: r::initial, verdicts: List() }, (s, a) => {
      val p = predict(s.state, a)
      { state: p.state, verdicts: s.verdicts.append(verdict(s.state, p, a)) }
    }).verdicts
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val attempts = e.foldl(List(), (out, row) => out.concat(row.attempts))
    all {
      e.length() == 1, v.length() == 1,
      attempts.select(a => exports.contains(a.op) and a.status == "ok").length() == 2,
      attempts.select(a => a.op == "repo_import_file_expected" and a.status == "ok").length() == 3,
      attempts.select(a => a.op == "repo_import_file_expected" and a.status == "invalid_state").length() == 2,
      attempts.select(a => a.op == "repo_import_file_tracking" and a.status == "ok").length() == 2,
      attempts.select(a => a.op == "repo_import_file_tracking" and a.status == "invalid_state").length() == 1,
      attempts.select(a => a.op == "txn_check_integrity" and a.status == "ok").length() == 1,
    }
  }
  pure val controlsPass = {
    val a: Attempt = { op: "repo_export_commit_file", args: List("source", "root", "wire", "scratch", "selected"),
      status: "ok", value: "wrong", count: 0, items: List(), changes: List(), otherChanges: List() }
    val p = r::ok(r::initial, "source")
    not(verdictAccepted(verdict(r::initial, { ...p, value: "expected" }, a)))
  }
}
