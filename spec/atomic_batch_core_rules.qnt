// Independent exact persisted-state predictions for single-C-call M3 replay.
// Fixture bytes and receipt hashes are fixed goldens, never learned from DML.
module atomic_batch_core_rules {
  type Change = { kind: str, key: str, before: str, after: str }
  type Attempt = { label: str, op: str, args: List[str], status: str, value: str,
    count: int, items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  type Inventory = str -> str
  pure val base = "d371ef52cac51307726f79c02f367a56"
  pure val child = "964f70d29d2e06523c0fded8f1d94528"
  pure val schema = Map("6d6574612f736368656d61" -> "444d4c310100010018000000000000000000000001000000")
  pure val objects = Map(
    "6f626a656374732f74726565732f3364353961366139653937326535303634333937363463303733343738313634" -> "444d4c310100050018000000000000000000000000000000",
    "6f626a656374732f636f6d6d6974732f6433373165663532636163353133303737323666373963303266333637613536" -> "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000",
    "6f626a656374732f636f6d6d6974732f3936346637306432396432653036353233633066646564386631643934353238" -> "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56")
  pure val headKey = "726566732f68656164732f6d61696e"
  pure val force = "726566732f68656164732f666f726365"
  pure val gone = "726566732f68656164732f676f6e65"
  pure val goneTag = "726566732f746167732f676f6e65"
  pure val newTag = "726566732f746167732f6e6577"
  pure val trackHead = "726566732f72656d6f7465732f6f726967696e2f68656164732f6d61696e"
  pure val trackTag = "726566732f72656d6f7465732f6f726967696e2f746167732f6e6577"
  pure val seedKey = "6d6574612f707573682d72656365697074732f73656564"
  pure val mixedKey = "6d6574612f707573682d72656365697074732f6d69786564"
  pure val deleteKey = "6d6574612f707573682d72656365697074732f64656c6574652d6f6e6c79"
  pure val seedReceipt = "444d4c50010104000a0000000000000004c4308705e18713b5693dec1f4764a2084e29a376d057ee15c7d92754f24c30557251b14f0436fbdec4f8bf06ddb061fa8b331ea49af088053bf8daefd2568100000500666f726365000000000000000000000000000000000001964f70d29d2e06523c0fded8f1d9452800000400676f6e65000000000000000000000000000000000001d371ef52cac51307726f79c02f367a56000004006d61696e000000000000000000000000000000000001d371ef52cac51307726f79c02f367a5601000400676f6e65000000000000000000000000000000000001d371ef52cac51307726f79c02f367a56"
  pure val mixedReceipt = "444d4c50010105001400000000000000abfd5f13625f3a70dc60ff85424ca64833810894dedd11c6daa4099a1b9fbb18557251b14f0436fbdec4f8bf06ddb061fa8b331ea49af088053bf8daefd2568100010500666f72636501964f70d29d2e06523c0fded8f1d9452801d371ef52cac51307726f79c02f367a5600020400676f6e6501d371ef52cac51307726f79c02f367a560000000000000000000000000000000000000004006d61696e01d371ef52cac51307726f79c02f367a5601964f70d29d2e06523c0fded8f1d9452801020400676f6e6501d371ef52cac51307726f79c02f367a560000000000000000000000000000000000010003006e6577000000000000000000000000000000000001964f70d29d2e06523c0fded8f1d94528"
  pure val deleteReceipt = "444d4c50010103001e00000000000000cfa2a54b6e990727f5b6328a11299db7496b4fc94a521c0d57ea483d1a8bd652f6863d35ff5e68a9011bfc51b0b577512b0fc9d5e47c1b5a03be60f7ce598eec00020500666f72636501d371ef52cac51307726f79c02f367a560000000000000000000000000000000000000204006d61696e01964f70d29d2e06523c0fded8f1d945280000000000000000000000000000000000010203006e657701964f70d29d2e06523c0fded8f1d945280000000000000000000000000000000000"
  pure def remove(rows: Inventory, removed: Set[str]): Inventory = rows.keys().exclude(removed).mapBy(k => rows.get(k))
  pure def lookup(rows: Inventory, key: str): str = if (rows.keys().contains(key)) rows.get(key) else ""
  pure def add(rows: Inventory, extra: Inventory): Inventory = extra.keys().fold(rows, (out, k) => out.put(k, extra.get(k)))
  pure def after(rows: Inventory, label: str): Inventory =
    if (label == "open") schema
    else if (label == "seed") add(add(rows, objects), Map(headKey -> base, force -> child, gone -> base, goneTag -> base, seedKey -> seedReceipt))
    else if (label == "mixed") remove(rows, Set(gone, goneTag)).put(headKey, child).put(force, base).put(newTag, child).put(mixedKey, mixedReceipt)
    else if (label == "definition-commit") rows.put("6d6574612f72656d6f7465732f6f726967696e", "444d4c52010a010066696c6573797374656d41")
    else if (label == "tracking-first") rows.put(trackHead, base).put(trackTag, child)
    else if (label == "tracking-advance") rows.put(trackHead, child).put(trackTag, base)
    else if (label == "delete-only") remove(rows, Set(headKey, force, newTag)).put(deleteKey, deleteReceipt)
    else if (label == "prune-commit") remove(rows, Set(seedKey, mixedKey)) else rows
  pure def status(label: str): str =
    if (Set("empty", "duplicate", "tag-force").contains(label)) "invalid_argument"
    else if (Set("root-mismatch", "duplicate-roots", "missing-root", "extra-frame").contains(label)) "invalid_payload"
    else if (label == "root-limit") "invalid_bounds"
    else if (Set("one-conflict", "cross-root-ancestry", "op-alias", "stream-alias", "ttl-failure", "stale-token",
      "changed-definition", "tracking-conflict", "tracking-definition-same-tip").contains(label)) "invalid_state"
    else if (Set("missing-head", "pruned-lookup").contains(label)) "not_found" else "ok"
  pure def value(label: str): str = if (label == "get-seed") seedReceipt
    else if (label == "get-mixed") mixedReceipt else if (label == "tracking-head") child
    else if (label == "tracking-tag") base else ""
  pure def rowDiff(before: Inventory, current: Inventory): Set[Change] = before.keys().union(current.keys()).map(key => {
    val old = lookup(before, key)
    val fresh = lookup(current, key)
    { key: key, before: old, after: fresh, kind: if (old == "") "added" else if (fresh == "") "removed" else "modified" }
  }).filter(c => c.before != c.after)
  pure def accepted(rows: Inventory, a: Attempt): bool = {
    val changes = rowDiff(rows, after(rows, a.label))
    all { a.status == status(a.label), a.value == value(a.label),
      a.count == (if (a.label == "prune-age") 2 else 0), a.items == List(),
      a.otherChanges == List(), a.changes.length() == changes.size(), a.changes.foldl(Set(), (out, c) => out.union(Set(c))) == changes }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl({ rows: Map(), verdicts: List() }, (out, a) =>
    { rows: after(out.rows, a.label), verdicts: out.verdicts.append(if (accepted(out.rows, a)) "pass" else "atomic_core_contract") }).verdicts
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure val labels = List("open", "empty", "duplicate", "tag-force", "root-mismatch", "duplicate-roots", "missing-root", "extra-frame", "root-limit",
    "seed", "one-conflict", "cross-root-ancestry", "mixed", "retry", "lookup", "op-alias", "stream-alias", "ttl-failure", "historical", "read", "get-seed", "get-mixed",
    "end-read", "write", "stale-token", "abort-stale", "define", "remote-create", "definition-commit", "changed-definition", "tracking-first", "tracking-conflict",
    "tracking-advance", "tracking-definition-same-tip", "delete-only", "historical-deleted", "final-read", "tracking-head", "tracking-tag", "missing-head", "final-abort",
    "prune-write", "prune-age", "prune-commit", "pruned-lookup", "close")
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.foldl(List(), (out, a) => out.append(a.label)) == labels
  pure val control: Attempt = { label: "one-conflict", op: "repo_apply_batch_file_receipt", args: List(), status: "invalid_state", value: "", count: 0,
    items: List(), changes: List(), otherChanges: List() }
  pure val controlsPass = accepted(schema, control) and not(accepted(schema, { ...control, status: "ok" })) and
    not(accepted(schema, { ...control, changes: List({ kind: "added", key: headKey, before: "", after: child }) })) and
    not(accepted(schema, { ...control, label: "tracking-head", status: "ok", value: base }))
}
