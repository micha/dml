module incremental_native_rules {
  import transfer_rules as r from "./transfer_rules"
  import file_transfer_rules as f from "./file_transfer_rules"
  import incremental_native_histories as h from "./incremental_native_histories"
  import transfer_fixture.* from "./transfer_fixture"
  type Observation = { attempts: List[r::Attempt] }
  // Independent documented byte vectors, not learned from native observations.
  // SHA-256 over DMLL header + emptyTree, ancestor, oldHead fixture frames.
  pure def receipt(profile: str, expected: str): str =
    if (profile == "03" and expected == "none")
      "444d4c50030000000000000000000000000000000000964f70d29d2e06523c0fded8f1d94528857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e696e636f6d696e67"
    else if (profile == "03")
      "444d4c500301964f70d29d2e06523c0fded8f1d94528964f70d29d2e06523c0fded8f1d94528857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e696e636f6d696e67"
    else if (expected == "none")
      "444d4c50020000000000000000000000000000000000964f70d29d2e06523c0fded8f1d94528857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e696e636f6d696e67"
    else
      "444d4c500201964f70d29d2e06523c0fded8f1d94528964f70d29d2e06523c0fded8f1d94528857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e696e636f6d696e67"
  pure def predict(s: r::State, a: r::Attempt, files: Set[str]): r::Prediction = {
    val args = a.args
    if (a.op == "txn_export_record_file") {
      val row = r::byId.get(r::idOf(s, args[2]))
      if (s.mode != "read") r::outcome(s, s.repo, "invalid_state")
      else if (row.kind != args[1] or not(r::existsIn(s.staged, row))) r::outcome(s, s.repo, "not_found")
      else if (files.contains(args[3])) r::outcome(s, s.repo, "storage_error")
      else { ...r::ok(s, s.repo), items: List(row.tag, row.id, row.packed) }
    } else if (Set(h::receive, "repo_import_file_expected_receipt").contains(a.op)) {
      val profile = if (a.op == h::receive) "03" else "02"
      val key = r::receiptKeys.get(args[5])
      val retained = r::lookup(r::snapshot(s, args[0]), key)
      val wanted = receipt(profile, args[4])
      if (retained != "") {
        if (retained == wanted) r::withId(r::ok(s, args[0]), args[6], byName.get("oldHead").id)
        else r::outcome(s, args[0], "invalid_state")
      } else {
        val p = f::predict(s, { ...a, op: "repo_import_file_expected",
          args: List(args[0], args[1], args[2], args[3], args[4], args[6]) })
        if (p.status != "ok") p else {
          ...p, state: r::save(p.state, args[0], r::snapshot(p.state, args[0]).put(key, wanted))
        }
      }
    } else if (Set(h::inspect, "repo_lookup_file_push_receipt").contains(a.op)) {
      val retained = r::lookup(r::snapshot(s, args[0]), r::receiptKeys.get(args[1]))
      val profile = if (a.op == h::inspect) "03" else "02"
      if (retained == "") r::outcome(s, args[0], "not_found")
      else if (retained != receipt(profile, args[3])) r::outcome(s, args[0], "invalid_state")
      else r::withId(r::ok(s, args[0]), args[6], byName.get("oldHead").id)
    } else f::predict(s, a)
  }
  pure def historyVerdicts(o: Observation): List[str] =
    o.attempts.foldl({ core: r::initial, files: Set(), verdicts: List() }, (s, a) => {
      val p = predict(s.core, a, s.files)
      { core: p.state,
        files: if (a.op == "txn_export_record_file" and p.status == "ok") s.files.union(Set(a.args[3])) else s.files,
        verdicts: s.verdicts.append(f::verdict(s.core, p, a)) }
    }).verdicts
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    if (e.length() != 1 or v.length() != 1) false else {
      val rows = e[0].attempts
      all {
        rows.length() == h::requests.length(),
        rows.select(a => a.op == "txn_export_record_file" and a.status == "ok").length() == 5,
        Set("storage_error", "not_found", "invalid_state").forall(status =>
          r::hasMatch(rows, a => a.op == "txn_export_record_file" and a.status == status)),
        rows.select(a => a.op == h::receive and a.status == "ok").length() == 4,
        rows.select(a => a.op == h::inspect and a.status == "ok").length() == 2,
        r::hasMatch(rows, a => a.op == h::receive and a.status == "invalid_state"),
        r::hasMatch(rows, a => a.op == h::inspect and a.status == "not_found"),
        r::hasMatch(rows, a => a.op == "repo_lookup_file_push_receipt" and a.status == "invalid_state"),
        r::hasMatch(rows, a => a.op == "txn_collect_garbage" and a.status == "ok"),
      }
    }
  }
  pure val controlsPass = {
    val row = byName.get("first")
    val a: r::Attempt = { op: "txn_export_record_file", args: List("txn", "datum", "first", "frame"),
      status: "ok", value: "", count: 0, items: List(row.tag, row.id, "wrong"), changes: List(), otherChanges: List() }
    val p = { ...r::ok(r::initial, ""), items: List(row.tag, row.id, row.packed) }
    not(verdictAccepted(f::verdict(r::initial, p, a)))
  }
}
