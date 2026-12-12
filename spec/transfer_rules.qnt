module transfer_rules {
  import transfer_fixture.* from "./transfer_fixture"
  type Change = { kind: str, key: str, before: str, after: str }
  type Attempt = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  type Inventory = str -> str
  type State = { inventories: str -> Inventory, open: Set[str], repo: str, txn: str,
    mode: str, staged: Inventory, poisoned: bool, ids: str -> str, files: Set[str] }
  type Prediction = { state: State, repo: str, status: str, value: str, count: int, items: List[str] }
  pure val byId = objects.foldl(Map(), (out, row) => out.put(row.id, row))
  pure val byPacked = objects.foldl(Map(), (out, row) => out.put(row.packed, row))
  pure val variantByPacked = variants.foldl(Map(), (out, row) => out.put(row.packed, row))
  pure val refKeys = Map("main" -> "726566732f68656164732f6d61696e", "pinned" -> "726566732f68656164732f70696e6e6564",
    "incoming" -> "726566732f68656164732f696e636f6d696e67", "result-pin" -> "726566732f68656164732f726573756c742d70696e")
  pure val trackingKey = "726566732f72656d6f7465732f6f726967696e2f68656164732f6d61696e"
  pure val trackingTagKey = "726566732f72656d6f7465732f6f726967696e2f746167732f6d61696e"
  pure val tagKey = "726566732f746167732f696e636f6d696e67"
  pure val receiveTagReceipt = "repo_import_incremental_file_tag_receipt"
  pure val tagReceiptLookup = "repo_lookup_incremental_file_tag_push_receipt"
  // Independent DMLP v1 vectors at deterministic epoch zero.
  pure def tagReceiptBytes(root: str, digest: str, name: str): str =
    if (name != "incoming") ""
    else if (root == byName.get("oldHead").id and digest == oldDigest)
      "444d4c50010101000000000000000000b6381fd64ce98e5d05c28cc09029c92302a53f1031310d92a192a46aff6946d1857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e01000800696e636f6d696e67000000000000000000000000000000000001964f70d29d2e06523c0fded8f1d94528"
    else if (root == byName.get("root").id and digest == rootDigest)
      "444d4c5001010100000000000000000029864f9cbf495412fe42c0a28d903b060dfc8bfb5c9e382ce0b3949cf25771b20eb4ce2e23c48e05570e2b0a843e85f250d4685989afe5a94c3f239ee7c67ec401000800696e636f6d696e67000000000000000000000000000000000001b76bb109a17266105986a0c38328bf74"
    else ""
  pure val receiptKeys = Map("push-A" -> "6d6574612f707573682d72656365697074732f707573682d41",
    "same-tip" -> "6d6574612f707573682d72656365697074732f73616d652d746970",
    "unused" -> "6d6574612f707573682d72656365697074732f756e75736564")
  pure val receiveReceipt = "repo_import_incremental_file_expected_receipt"
  pure val receiptLookup = "repo_lookup_incremental_file_push_receipt"
  pure val oldDigest = "857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e"
  pure val rootDigest = "0eb4ce2e23c48e05570e2b0a843e85f250d4685989afe5a94c3f239ee7c67ec4"
  // Independent DMLP v1 byte vectors, not derived from observations.
  pure def receiptBytes(root: str, expected: str, digest: str, name: str): str =
    if (name != "incoming") ""
    else if (root == byName.get("oldHead").id and digest == oldDigest and expected == "")
      "444d4c50010101000000000000000000277f2ef98e4b907b4ba5ac81bdfc027e05000a9e1c5793f92ce849d198aa3677857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e00000800696e636f6d696e67000000000000000000000000000000000001964f70d29d2e06523c0fded8f1d94528"
    else if (root == byName.get("oldHead").id and digest == oldDigest and expected == root)
      "444d4c50010101000000000000000000536be7f07d5cc771eedf14729aa201958d49e4c0fe993d9fa90627ae26197efe857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e00000800696e636f6d696e6701964f70d29d2e06523c0fded8f1d9452801964f70d29d2e06523c0fded8f1d94528"
    else if (root == byName.get("root").id and digest == rootDigest and expected == byName.get("oldHead").id)
      "444d4c50010101000000000000000000e9e0f93aa2aad9fc3c06732f04b4c04cb087555f614b2b98feb74c06c4f38fa60eb4ce2e23c48e05570e2b0a843e85f250d4685989afe5a94c3f239ee7c67ec400000800696e636f6d696e6701964f70d29d2e06523c0fded8f1d9452801b76bb109a17266105986a0c38328bf74"
    else ""
  pure val sentinel = "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"
  pure val initial: State = { inventories: Map(), open: Set(), repo: "", txn: "", mode: "",
    staged: Map(), poisoned: false, ids: Map(), files: Set() }
  pure def lookup(rows: Inventory, key: str): str = if (rows.keys().contains(key)) rows.get(key) else ""
  pure def snapshot(s: State, repo: str): Inventory = if (s.inventories.keys().contains(repo)) s.inventories.get(repo) else Map()
  pure def save(s: State, repo: str, rows: Inventory): State = { ...s, inventories: s.inventories.put(repo, rows) }
  pure def outcome(s: State, repo: str, status: str): Prediction =
    { state: s, repo: repo, status: status, value: "", count: 0, items: List() }
  pure def ok(s: State, repo: str): Prediction = outcome(s, repo, "ok")
  pure def unsupported(s: State): Prediction = outcome(s, "", "unsupported_request")
  pure def idOf(s: State, arg: str): str = if (s.ids.keys().contains(arg)) s.ids.get(arg) else arg
  pure def withId(p: Prediction, alias: str, id: str): Prediction =
    { ...p, value: id, state: { ...p.state, ids: p.state.ids.put(alias, id) } }
  pure def existsIn(rows: Inventory, row: Object): bool = rows.keys().contains(row.key)
  pure def reachable(roots: Set[str]): Set[str] = range(0, objects.length()).foldl(roots, (seen, i) => {
    val row = objects[objects.length() - i - 1]
    if (seen.contains(row.name)) row.deps.foldl(seen, (out, dep) => out.union(Set(dep))) else seen
  })
  pure def diff(before: Inventory, after: Inventory): Set[Change] = before.keys().union(after.keys()).map(key => {
    val old = lookup(before, key)
    val current = lookup(after, key)
    { key: key, before: old, after: current, kind: if (old == "") "added" else if (current == "") "removed" else "modified" }
  }).filter(row => row.before != row.after)
  pure def sameDiff(a: Attempt, expected: Set[Change]): bool = a.changes.length() == expected.size()
    and a.changes.foldl(Set(), (out, row) => out.union(Set(row))) == expected and a.otherChanges == List()
  pure def importFile(s: State, op: str, args: List[str]): Prediction = {
    val repo = args[0]
    val unpinned = op == "repo_import_file"
    val staged = op == "repo_import_file_staged"
    val tag = op == receiveTagReceipt or op == "repo_import_file_tracking_tag"
    val tracking = op == "repo_import_file_tracking" or op == "repo_import_file_tracking_tag"
    val receipted = op == receiveReceipt or op == receiveTagReceipt
    val name = if (unpinned) "" else args[if (tracking) 4 else 3]
    val operation = if (receipted) args[if (tag) 4 else 5] else ""
    val rejected = { ...outcome(s, repo, "invalid_state"), value: sentinel }
    if (not(s.open.contains(repo))) unsupported(s)
    else if (s.repo == repo) rejected
    else if (name == "bad/name" or operation == "bad/name" or (tracking and args[3] == "bad/name"))
      { ...outcome(s, repo, "invalid_argument"), value: sentinel }
    else if (not(variantByPacked.keys().contains(args[1]))) unsupported(s)
    else {
      val input = variantByPacked.get(args[1])
      if (input.status != "ok") { ...outcome(s, repo, input.status), value: sentinel }
      else {
        val root = byName.get(input.target)
        val stored = snapshot(s, repo)
        val needed = reachable(Set(root.name))
        val key = if (tracking) (if (tag) trackingTagKey else trackingKey)
          else if (unpinned) "" else if (tag) tagKey else refKeys.get(name)
        val old = lookup(stored, key)
        val guard = if (tracking) 5 else 4
        val expected = if (unpinned or staged or (tag and not(tracking)) or args[guard] == "none") "" else idOf(s, args[guard])
        val output = args[args.length() - 1]
        val receiptKey = if (receipted) receiptKeys.get(operation) else ""
        val digest = if (input.target == "oldHead") oldDigest else rootDigest
        val wanted = if (not(receipted)) "" else if (tag) tagReceiptBytes(root.id, digest, name)
          else receiptBytes(root.id, expected, digest, name)
        val retained = if (receipted) lookup(stored, receiptKey) else ""
        if (retained != "") {
          if (wanted == retained) withId(ok(s, repo), output, root.id) else rejected
        } else if (not(unpinned) and (old != expected or
            (not(staged) and not(tracking) and old != "" and not(needed.contains(byId.get(old).name))))) rejected
        else {
          val imported = needed.fold(stored, (out, name) => { val row = byName.get(name); out.put(row.key, row.packed) })
          val published = if (unpinned) imported else imported.put(key, root.id)
          val rows = if (receipted) published.put(receiptKey, wanted) else published
          withId(ok(save(s, repo, rows), repo), output, root.id)
        }
      }
    }
  }
  pure def lookupReceipt(s: State, args: List[str], tag: bool): Prediction = {
    val repo = args[0]
    val expected = if (tag or args[3] == "none") "" else idOf(s, args[3])
    val root = idOf(s, args[if (tag) 3 else 4])
    val retained = lookup(snapshot(s, repo), receiptKeys.get(args[1]))
    val wanted = if (tag) tagReceiptBytes(root, args[4], args[2]) else receiptBytes(root, expected, args[5], args[2])
    val status = if (s.repo == repo) "invalid_state" else if (retained == "") "not_found"
      else if (wanted == "" or retained != wanted) "invalid_state" else "ok"
    if (status != "ok") { ...outcome(s, repo, status), value: sentinel }
    else withId(ok(s, repo), args[args.length() - 1], root)
  }
  pure def applyTracking(s: State, args: List[str]): Prediction = {
    val repo = args[0]
    val rows = snapshot(s, repo)
    val tip = lookup(rows, trackingKey)
    val key = refKeys.get(args[4])
    val old = lookup(rows, key)
    val expected = if (args[5] == "none") "" else idOf(s, args[5])
    if (s.repo == repo) outcome(s, repo, "invalid_state")
    else if (tip == "") outcome(s, repo, "not_found")
    else if (tip != idOf(s, args[3]) or old != expected) outcome(s, repo, "invalid_state")
    else if (old != "" and not(reachable(Set(byId.get(tip).name)).contains(byId.get(old).name))) outcome(s, repo, "invalid_state")
    else ok(save(s, repo, rows.put(key, tip)), repo)
  }
  pure val decimal = List("0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15",
    "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31", "32", "33", "34", "35", "36", "37", "38", "39", "40", "41", "42", "43", "44", "45", "46", "47", "48")
  pure def liveRefs(rows: Inventory): Set[str] = refKeys.keys().map(name => refKeys.get(name)).union(Set(trackingKey, trackingTagKey, tagKey)).intersect(rows.keys())
  pure def liveObjects(rows: Inventory): Set[str] = reachable(liveRefs(rows).map(key => byId.get(rows.get(key)).name))
  pure def deadObjects(rows: Inventory): List[Object] = objects.select(row => existsIn(rows, row) and not(liveObjects(rows).contains(row.name)))
  pure def txnStep(s: State, op: str, args: List[str]): Prediction = {
    val repo = s.repo
    if (s.txn == "" or args[0] != s.txn) unsupported(s)
    else if (op == "txn_abort" or op == "txn_commit") {
      val ended = { ...s, repo: "", txn: "", mode: "", staged: Map(), poisoned: false }
      if (op == "txn_abort") ok(ended, repo)
      else if (s.poisoned or s.mode != "write") outcome(ended, repo, "invalid_state")
      else ok(save(ended, repo, s.staged), repo)
    } else if (op == "txn_push_receipt_get") {
      if (args[1] == "bad/name") outcome(s, repo, "invalid_argument")
      else {
        val value = lookup(s.staged, receiptKeys.get(args[1]))
        if (value == "") outcome(s, repo, "not_found")
        else withId(ok(s, repo), args[2], value)
      }
    } else if (op == "txn_push_receipt_list") {
      val names = List("push-A", "same-tip", "unused").select(name => lookup(s.staged, receiptKeys.get(name)) != "")
      val hexNames = Map("push-A" -> "707573682d41", "same-tip" -> "73616d652d746970", "unused" -> "756e75736564")
      { ...ok(s, repo), count: names.length(), items: names.foldl(List(), (out, name) =>
          out.concat(List(hexNames.get(name), s.staged.get(receiptKeys.get(name))))) }
    } else if (op == "txn_push_receipt_delete_expected") {
      val expected = idOf(s, args[2])
      val before = lookup(s.staged, receiptKeys.get(args[1]))
      val status = if (s.mode != "write" or s.poisoned) "invalid_state"
        else if (expected == "" or expected == "00") "invalid_argument"
        else if (before == "") "not_found" else if (before != expected) "invalid_state" else "ok"
      if (status != "ok") outcome({ ...s, poisoned: s.mode == "write" }, repo, status)
      else ok({ ...s, staged: s.staged.keys().exclude(Set(receiptKeys.get(args[1]))).mapBy(k => s.staged.get(k)) }, repo)
    } else if (op == "txn_put_datum" or op == "txn_put_object") {
      val datum = op == "txn_put_datum"
      val row = byPacked.get(args[if (datum) 1 else 2])
      withId(ok({ ...s, staged: s.staged.put(row.key, row.packed) }, repo), args[if (datum) 2 else 3], row.id)
    } else if (Set("txn_ref_create", "txn_ref_update", "txn_ref_delete_expected", "txn_tag_create", "txn_tag_delete_expected").contains(op)) {
      val tag = op == "txn_tag_create" or op == "txn_tag_delete_expected"
      val key = if (tag) tagKey else refKeys.get(args[1])
      val before = lookup(s.staged, key)
      val target = idOf(s, args[2])
      val remove = op == "txn_ref_delete_expected" or op == "txn_tag_delete_expected"
      val create = op == "txn_ref_create" or op == "txn_tag_create"
      val status = if (create and before != "") "invalid_state"
        else if (not(create) and before == "") "not_found"
        else if (remove and before != target) "invalid_state" else "ok"
      if (status != "ok") outcome({ ...s, poisoned: true }, repo, status)
      else ok({ ...s, staged: if (remove) s.staged.keys().exclude(Set(key)).mapBy(k => s.staged.get(k)) else s.staged.put(key, target) }, repo)
    } else if (Set("txn_ref_get", "txn_tracking_ref_get", "txn_tag_get", "txn_tracking_tag_get").contains(op)) {
      val tracking = op == "txn_tracking_ref_get" or op == "txn_tracking_tag_get"
      val tag = op == "txn_tag_get" or op == "txn_tracking_tag_get"
      val id = lookup(s.staged, if (tracking) (if (tag) trackingTagKey else trackingKey)
        else if (tag) tagKey else refKeys.get(args[1]))
      if (id == "") outcome(s, repo, "not_found") else withId(ok(s, repo), args[if (tracking) 3 else 2], id)
    } else if (op == "txn_export_record_file") {
      val row = byId.get(idOf(s, args[2]))
      if (s.mode != "read") outcome(s, repo, "invalid_state")
      else if (row.kind != args[1] or not(existsIn(s.staged, row))) outcome(s, repo, "not_found")
      else if (s.files.contains(args[3])) outcome(s, repo, "storage_error")
      else { ...ok({ ...s, files: s.files.union(Set(args[3])) }, repo), items: List(row.tag, row.id, row.packed) }
    } else if (op == "txn_check_integrity") {
      val dead = deadObjects(s.staged)
      val report = List(decimal[liveRefs(s.staged).size()], "0", "0", "0", decimal[liveObjects(s.staged).size()], "0", "0", decimal[dead.length()], "0")
      { ...ok(s, repo), items: dead.foldl(report, (out, row) => out.concat(List(row.tag, row.id))) }
    } else if (op == "txn_collect_garbage") {
      val dead = deadObjects(s.staged)
      val removed = dead.foldl(Set(), (out, row) => out.union(Set(row.key)))
      { ...ok({ ...s, staged: s.staged.keys().exclude(removed).mapBy(k => s.staged.get(k)) }, repo), count: dead.length() }
    } else unsupported(s)
  }
  pure val imports = Set("repo_import_file", "repo_import_file_staged", "repo_import_file_expected", "repo_import_file_tracking", "repo_import_file_tracking_tag", receiveReceipt, receiveTagReceipt)
  pure def predict(s: State, a: Attempt): Prediction = {
    val args = a.args
    if (a.op == "repo_open") {
      val rows = if (args[1] == "create") Map(schemaKey -> schema) else snapshot(s, args[0])
      ok({ ...save(s, args[0], rows), open: s.open.union(Set(args[0])) }, args[0])
    } else if (a.op == "repo_close") ok({ ...s, open: s.open.exclude(Set(args[0])) }, args[0])
    else if (a.op == "txn_begin") ok({ ...s, repo: args[0], txn: args[2], mode: args[1], staged: snapshot(s, args[0]), poisoned: false }, args[0])
    else if (imports.contains(a.op)) importFile(s, a.op, args)
    else if (a.op == receiptLookup or a.op == tagReceiptLookup) lookupReceipt(s, args, a.op == tagReceiptLookup)
    else if (a.op == "repo_apply_tracking") applyTracking(s, args)
    else txnStep(s, a.op, args)
  }
  pure def pairs(items: List[str]): Set[List[str]] = range(9, items.length()).foldl(Set(), (out, i) =>
    if ((i-9) % 2 == 0) out.union(Set(List(items[i], items[i+1]))) else out)
  pure def verdict(s: State, p: Prediction, a: Attempt): str = {
    if (p.status == "unsupported_request") "request"
    else if (p.status != a.status) "status"
    else if (not(sameDiff(a, diff(snapshot(s, p.repo), snapshot(p.state, p.repo))))) "inventory"
    else if (p.value != a.value or p.count != a.count) "value"
    else if (a.op == "txn_check_integrity") {
      if (a.items.length() == p.items.length() and a.items.slice(0, 9) == p.items.slice(0, 9) and pairs(a.items) == pairs(p.items)) "pass" else "integrity"
    } else if (a.items != p.items) "items" else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl({ state: initial, verdicts: List() }, (out, a) => {
    val p = predict(out.state, a)
    { state: p.state, verdicts: out.verdicts.append(verdict(out.state, p, a)) }
  }).verdicts
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def hasMatch(a: List[Attempt], predicate: Attempt => bool): bool = a.select(predicate).length() > 0
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val rows = e.foldl(List(), (out, row) => out.concat(row.attempts))
    all {
      e.length() == 2, v.length() == 2,
      variants.foldl(true, (covered, fixture) => covered and hasMatch(rows, a => a.op == "repo_import_file" and a.args[1] == fixture.packed and a.status == fixture.status)),
      Set("repo_import_file_staged", "repo_import_file_expected", "repo_import_file_tracking", "repo_apply_tracking").forall(op =>
        hasMatch(rows, a => a.op == op and a.status == "ok") and hasMatch(rows, a => a.op == op and a.status == "invalid_state")),
      hasMatch(rows, a => a.op == "txn_collect_garbage" and a.status == "ok"),
      hasMatch(rows, a => a.op == "txn_check_integrity" and a.status == "ok")
    }
  }
  pure val controlsPass = {
    val a: Attempt = { op: "repo_import_file", args: List("dest", variants.select(v => v.name == "thin").head().packed, "scratch", "bad"),
      status: "invalid_payload", value: sentinel, count: 0, items: List(), changes: List(), otherChanges: List() }
    val s = { ...initial, open: Set("dest"), inventories: Map("dest" -> Map(schemaKey -> schema)) }
    val p = predict(s, a)
    val leak: Change = { kind: "added", key: byName.get("ancestor").key, before: "", after: byName.get("ancestor").packed }
    all { verdict(s, p, a) == "pass", verdict(s, p, { ...a, status: "ok" }) == "status",
      verdict(s, p, { ...a, value: byName.get("oldHead").id }) == "value",
      verdict(s, p, { ...a, changes: List(leak) }) == "inventory", verdict(s, p, { ...a, otherChanges: List(leak) }) == "inventory" }
  }
}
