module named_remotes_rules {
  import ref_rules as r from "./ref_rules"
  import named_remotes_histories as h from "./named_remotes_histories"
  type Observation = { attempts: List[r::Attempt] }
  pure val names = List("corrupt", "missing", "origin", "origin2", "orphan")
  pure val remoteKeys = Map("corrupt" -> "6d6574612f72656d6f7465732f636f7272757074",
    "orphan" -> "6d6574612f72656d6f7465732f6f727068616e", "origin" -> "6d6574612f72656d6f7465732f6f726967696e",
    "origin2" -> "6d6574612f72656d6f7465732f6f726967696e32", "missing" -> "6d6574612f72656d6f7465732f6d697373696e67")
  pure val hexNames = Map("corrupt" -> "636f7272757074", "orphan" -> "6f727068616e", "origin" -> "6f726967696e", "origin2" -> "6f726967696e32", "missing" -> "6d697373696e67")
  pure val targets = Map(h::one -> "6f6e65", h::two -> "74776f")
  // Packed native header: DMLR, v1, backend length 3, opaque target length 3 LE.
  pure def packed(target: str): str = if (target == h::one) "444d4c52010303007373686f6e65"
    else "444d4c520103030073736874776f"
  pure def targetOf(value: str): str = if (value == packed(h::one)) targets.get(h::one) else targets.get(h::two)
  pure val badKey = "6d6574612f72656d6f7465732f6261642f6e616d65"
  pure val orphanKey = "726566732f72656d6f7465732f6f727068616e2f68656164732f64616e676c696e67"
  pure val zero = "00000000000000000000000000000000"
  pure val damaged = Map(r::schemaKey -> r::schema, remoteKeys.get("corrupt") -> "626164",
    badKey -> "444d4c52010101007879", orphanKey -> zero)
  pure def corrupt(s: r::State): bool = s.staged.keys().contains(badKey) or
    r::lookup(s.staged, remoteKeys.get("corrupt")) == "626164"
  pure def failure(s: r::State, status: str, write: bool, label: str): r::Prediction =
    r::predict(if (write and s.mode == "write") { ...s, poisoned: true } else s, status, "", 0, label)
  pure def remote(s: r::State, op: str, args: List[str]): r::Prediction = {
    val write = Set("txn_remote_create", "txn_remote_delete_expected").contains(op)
    if (s.txn == "" or s.txn != args[0] or write and (s.mode != "write" or s.poisoned))
      failure(s, "invalid_state", write, "remote_readonly")
    else if (op == "txn_remote_list" and corrupt(s)) failure(s, "integrity_error", false, "remote_corrupt")
    else if (op == "txn_remote_list") {
      val selected = names.select(name => s.staged.keys().contains(remoteKeys.get(name)))
      { ...r::success(s, "remote_list"), count: selected.length(), items: selected.foldl(List(), (out, name) =>
        out.concat(List(hexNames.get(name), "737368", targetOf(s.staged.get(remoteKeys.get(name)))))) }
    } else if (not(names.indices().exists(i => names[i] == args[1]))) failure(s, "invalid_argument", write, "remote_invalid")
    else if (write and (args[2] != "ssh" or not(targets.keys().contains(args[3]))))
      failure(s, "invalid_argument", write, "remote_invalid")
    else {
      val key = remoteKeys.get(args[1])
      val value = r::lookup(s.staged, key)
      val tracked = r::refRows.select(row => row.remote == args[1] and s.staged.keys().contains(row.key)).length() > 0 or
        args[1] == "orphan" and s.staged.keys().contains(orphanKey)
      if (value == "626164") failure(s, "integrity_error", write, "remote_corrupt")
      else if (op == "txn_remote_get") {
        if (value == "") failure(s, "not_found", false, "remote_missing")
        else { ...r::success(s, "remote_get"), count: 2, items: List("737368", targetOf(value)) }
      } else if (op == "txn_remote_create") {
        if (value != "" or tracked) failure(s, "invalid_state", true, if (tracked) "remote_orphan_guard" else "remote_exists")
        else r::success({ ...s, staged: s.staged.put(key, packed(args[3])) }, "remote_created")
      } else if (value == "") failure(s, "not_found", true, "remote_missing")
      else if (value != packed(args[3])) failure(s, "invalid_state", true, "remote_mismatch")
      else if (tracked) failure(s, "invalid_state", true, "remote_tracking_guard")
      else r::success({ ...s, staged: s.staged.keys().exclude(Set(key)).mapBy(k => s.staged.get(k)) }, "remote_deleted")
    }
  }
  pure def transition(s: r::State, op: str, args: List[str]): r::Prediction =
    if (op == "repo_open" and args == List("remote-damage", "existing"))
      r::success({ ...s, repo: "remote-damage", committed: damaged }, "fixture_opened")
    else if (op == "txn_collect_garbage" and corrupt(s)) failure(s, "integrity_error", true, "remote_gc_corrupt")
    else if (op == "txn_check_integrity") { ...r::success(s, "remote_integrity"),
      items: List("1", "1", "2", "0", "0", "0", "0", "0", "0") }
    else if (op == "txn_tracking_ref_delete_expected" and args[1] == "orphan")
      r::success({ ...s, staged: s.staged.keys().exclude(Set(orphanKey)).mapBy(k => s.staged.get(k)) }, "tracking_deleted")
    else if (Set("txn_remote_create", "txn_remote_get", "txn_remote_list", "txn_remote_delete_expected").contains(op))
      remote(s, op, args) else r::transition(s, op, args)
  pure def historyVerdicts(o: Observation): List[str] =
    o.attempts.foldl({ state: r::initial, verdicts: List() }, (out, a) => {
      val p = transition(out.state, a.op, a.args)
      { state: p.state, verdicts: out.verdicts.append(r::stepVerdict(out.state, p, a)) }
    }).verdicts
  pure def verdictAccepted(v: str): bool = r::verdictAccepted(v) or Set("remote_list", "remote_get", "remote_missing",
    "remote_created", "remote_deleted", "remote_readonly", "remote_invalid", "remote_exists", "remote_mismatch",
    "remote_orphan_guard", "remote_tracking_guard", "remote_corrupt", "remote_gc_corrupt", "remote_integrity").contains(v)
  pure def coveragePass(e: List[Observation], verdicts: List[List[str]]): bool = e.length() == 3 and
    e[0].attempts.foldl(List(), (out, a) => out.append({ op: a.op, args: a.args })) == h::fullBasic and
    e[1].attempts.foldl(List(), (out, a) => out.append({ op: a.op, args: a.args })) == h::fullTracking and
    e[2].attempts.foldl(List(), (out, a) => out.append({ op: a.op, args: a.args })) == h::damaged and
    Set("remote_list", "remote_get", "remote_missing", "remote_created", "remote_deleted", "remote_readonly",
      "remote_invalid", "remote_exists", "remote_mismatch", "remote_orphan_guard", "remote_tracking_guard", "poisoned", "collected",
      "remote_corrupt", "remote_gc_corrupt", "remote_integrity")
      .subseteq(verdicts.foldl(Set(), (out, row) => out.union(row.foldl(Set(), (seen, v) => seen.union(Set(v)))))) and
    e.select(o => o.attempts.select(a => a.op == "txn_remote_list" and a.count == 2).length() > 0).length() > 0
  pure val staged = { ...r::initial, repo: "repo", txn: "t", mode: "write",
    staged: Map(remoteKeys.get("origin") -> packed(h::one)), committed: Map(remoteKeys.get("origin") -> packed(h::one)) }
  pure val observed: r::Attempt = { op: "txn_remote_get", args: List("t", "origin"), status: "ok", value: "", count: 2,
    items: List("737368", targets.get(h::one)), changes: List(), otherChanges: List() }
  pure def control(a: r::Attempt): str = r::stepVerdict(staged, transition(staged, a.op, a.args), a)
  pure val controlsPass = all {
    control(observed) == "remote_get",
    control({ ...observed, status: "not_found" }) == "status",
    control({ ...observed, items: List("737368", targets.get(h::two)) }) == "value",
    control({ ...observed, count: 1 }) == "value",
    control({ ...observed, changes: List({ kind: "removed", key: remoteKeys.get("origin"), before: packed(h::one), after: "" }) }) == "inventory",
    control({ ...observed, op: "txn_remote_delete_expected", args: List("t", "origin", "ssh", h::two),
      count: 0, items: List() }) == "status",
  }
}
