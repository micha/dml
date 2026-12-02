module transfer_rules {
  import transfer_fixture.* from "./transfer_fixture"

  type Change = { kind: str, key: str, before: str, after: str }
  type Attempt = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  type Inventory = str -> str
  type State = {
    inventories: str -> Inventory, open: Set[str], repo: str, txn: str, mode: str, staged: Inventory,
    poisoned: bool, ids: str -> str, buffers: str -> Object, views: str -> Object,
    bundles: str -> str
  }
  type Prediction = { state: State, repo: str, status: str, value: str, count: int, items: List[str] }

  pure val byId = objects.foldl(Map(), (out, row) => out.put(row.id, row))
  pure val byPacked = objects.foldl(Map(), (out, row) => out.put(row.packed, row))
  pure val variantByPacked = variants.foldl(Map(), (out, row) => out.put(row.packed, row))
  pure val refKeys = Map(
    "main" -> "726566732f68656164732f6d61696e",
    "pinned" -> "726566732f68656164732f70696e6e6564",
    "incoming" -> "726566732f68656164732f696e636f6d696e67",
    "result-pin" -> "726566732f68656164732f726573756c742d70696e"
  )
  pure val trackingKey = "726566732f72656d6f7465732f6f726967696e2f6d61696e" // refs/remotes/origin/main
  pure val receiptedPush = "repo_import_commit_expected_receipt"
  pure val receiptLookup = "repo_lookup_push_receipt"
  pure val receiptKeys = Map(
    "push-A" -> "6d6574612f707573682d72656365697074732f707573682d41",
    "same-tip" -> "6d6574612f707573682d72656365697074732f73616d652d746970",
    "unused" -> "6d6574612f707573682d72656365697074732f756e75736564",
    "initial" -> "6d6574612f707573682d72656365697074732f696e697469616c"
  )
  pure val receiptVariant = variants.select(v => v.name == "alternative").head().packed
  pure val sameTipVariant = variants.select(v => v.name == "valid").head().packed
  // Independent byte vectors: DMLP/version/expectation, expected, root,
  // hashlib.sha256 over the fixture's entire DMLB file, then the head name.
  pure def receiptBytes(bundle: str, name: str, expected: str): str =
    if (bundle == sameTipVariant and name == "pinned" and expected == "")
      "444d4c50010000000000000000000000000000000000964f70d29d2e06523c0fded8f1d9452850ce77d6f0d23de7d302a7c1a9eed2dc6e9a0bcbb563c82dcb37a02adf46310070696e6e6564"
    else if (name != "incoming" or expected != byName.get("oldHead").id) ""
    else if (bundle == sameTipVariant)
      "444d4c500101964f70d29d2e06523c0fded8f1d94528964f70d29d2e06523c0fded8f1d9452850ce77d6f0d23de7d302a7c1a9eed2dc6e9a0bcbb563c82dcb37a02adf463100696e636f6d696e67"
    else if (bundle == receiptVariant)
      "444d4c500101964f70d29d2e06523c0fded8f1d94528b76bb109a17266105986a0c38328bf74de5d3971bce8262f87aa822bca9e66391f442b029cbced2928af4fa6357879f1696e636f6d696e67"
    else ""
  pure val sentinel = "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"
  pure val initial: State = { inventories: Map(), open: Set(), repo: "", txn: "", mode: "",
    staged: Map(), poisoned: false, ids: Map(), buffers: Map(), views: Map(), bundles: Map() }

  pure def lookup(rows: Inventory, key: str): str = if (rows.keys().contains(key)) rows.get(key) else ""
  pure def snapshot(s: State, repo: str): Inventory =
    if (s.inventories.keys().contains(repo)) s.inventories.get(repo) else Map()
  pure def save(s: State, repo: str, rows: Inventory): State =
    { ...s, inventories: s.inventories.put(repo, rows) }
  pure def outcome(s: State, repo: str, status: str): Prediction =
    { state: s, repo: repo, status: status, value: "", count: 0, items: List() }
  pure def ok(s: State, repo: str): Prediction = outcome(s, repo, "ok")
  pure def unsupported(s: State): Prediction = outcome(s, "", "unsupported_request")
  pure def idOf(s: State, operand: str): str = if (s.ids.keys().contains(operand)) s.ids.get(operand) else operand
  pure def withId(p: Prediction, alias: str, id: str): Prediction =
    { ...p, value: id, state: { ...p.state, ids: p.state.ids.put(alias, id) } }
  pure def existsIn(rows: Inventory, object: Object): bool = rows.keys().contains(object.key)

  // Fixtures are topologically ordered. Traverse from consumers back to their dependencies.
  pure def reachable(roots: Set[str]): Set[str] =
    range(0, objects.length()).foldl(roots, (seen, i) => {
      val obj = objects[objects.length() - i - 1]
      if (seen.contains(obj.name)) obj.deps.foldl(seen, (out, dep) => out.union(Set(dep))) else seen
    })

  pure def diff(before: Inventory, after: Inventory): Set[Change] =
    before.keys().union(after.keys()).map(key => {
      val old = lookup(before, key)
      val current = lookup(after, key)
      { key: key, before: old, after: current,
        kind: if (old == "") "added" else if (current == "") "removed" else "modified" }
    }).filter(row => row.before != row.after)

  pure def isExport(op: str): bool = op == "repo_export_commit" or op == "repo_export_ref"
  pure def exportRoot(s: State, op: str, args: List[str]): str =
    if (op == "repo_export_commit") idOf(s, args[1])
    else lookup(snapshot(s, args[0]), refKeys.get(args[1]))

  pure def transfer(s: State, op: str, args: List[str]): Prediction = {
    val repo = args[0]
    val stored = snapshot(s, repo)
    if (not(s.open.contains(repo))) unsupported(s)
    else if (isExport(op)) {
      if (s.repo == repo) outcome(s, repo, "invalid_state")
      else if (op == "repo_export_ref" and args[1] == "bad/name") outcome(s, repo, "invalid_argument")
      else {
        val root = exportRoot(s, op, args)
        if (not(byId.keys().contains(root))) outcome(s, repo, "not_found")
        else if (not(existsIn(stored, byId.get(root)))) outcome(s, repo, "not_found")
        else ok({ ...s, bundles: s.bundles.put(args[2], byId.get(root).name) }, repo)
      }
    } else {
      val value = args[1]
      val input = if (s.bundles.keys().contains(value)) {status: "ok", target: s.bundles.get(value)}
                  else if (variantByPacked.keys().contains(value)) {
                    val fixture = variantByPacked.get(value)
                    {status: fixture.status, target: fixture.target}
                  } else {status: "unsupported_request", target: ""}
      val tracking = op == "repo_import_commit_tracking"
      val receipted = op == receiptedPush
      val operation = if (receipted) args[4] else ""
      val guarded = tracking or receipted or op == "repo_import_commit_expected"
      val name = if (tracking) args[3] else if (guarded) args[2] else ""
      val status = if (s.repo == repo) "invalid_state"
        else if (name == "bad/name" or (tracking and args[2] == "bad/name") or operation == "bad/name") "invalid_argument"
        else input.status
      if (status != "ok") { ...outcome(s, repo, status), value: sentinel }
      else {
        val root = byName.get(input.target)
        val needed = reachable(Set(root.name))
        val imported = needed.fold(stored, (out, name) => {
          val row = byName.get(name)
          out.put(row.key, row.packed)
        })
        if (not(guarded)) withId(ok(save(s, repo, imported), repo), args[2], root.id)
        else {
          val key = if (tracking) trackingKey else refKeys.get(name)
          val old = lookup(stored, key)
          val guard = if (tracking) 4 else 3
          val expected = if (args[guard] == "none") "" else idOf(s, args[guard])
          val receiptKey = if (receipted) receiptKeys.get(operation) else ""
          val occupied = receipted and stored.keys().contains(receiptKey)
          val wanted = if (receipted) receiptBytes(value, name, expected) else ""
          val output = args[guard + (if (receipted) 2 else 1)]
          val rejected = { ...outcome(s, repo, "invalid_state"), value: sentinel }
          if (occupied) {
            if (wanted != "" and lookup(stored, receiptKey) == wanted) withId(ok(s, repo), output, root.id)
            else rejected
          } else if (old != expected or (not(tracking) and old != "" and not(needed.contains(byId.get(old).name)))) rejected
          else if (receipted and wanted == "") unsupported(s)
          else {
            val published = imported.put(key, root.id)
            val rows = if (receipted) published.put(receiptKey, wanted) else published
            withId(ok(save(s, repo, rows), repo), output, root.id)
          }
        }
      }
    }
  }

  pure def lookupReceipt(s: State, args: List[str]): Prediction = {
    val repo = args[0]
    val operation = args[1]
    val name = args[2]
    val expected = if (args[3] == "none") "" else idOf(s, args[3])
    val root = idOf(s, args[4])
    val digest = args[5]
    val bundle = if (digest == receiptSha256 and root == byName.get("root").id) receiptVariant
      else if (digest == sameTipSha256 and root == byName.get("oldHead").id) sameTipVariant else ""
    val wanted = receiptBytes(bundle, name, expected)
    val retained = if (receiptKeys.keys().contains(operation))
      lookup(snapshot(s, repo), receiptKeys.get(operation)) else ""
    if (not(s.open.contains(repo))) unsupported(s)
    else if (s.repo == repo) { ...outcome(s, repo, "invalid_state"), value: sentinel }
    else if (operation == "bad/name" or name == "bad/name") { ...outcome(s, repo, "invalid_argument"), value: sentinel }
    else if (retained == "") { ...outcome(s, repo, "not_found"), value: sentinel }
    else if (wanted != retained) { ...outcome(s, repo, "invalid_state"), value: sentinel }
    else withId(ok(s, repo), args[6], root)
  }

  pure def applyTracking(s: State, args: List[str]): Prediction = {
    val repo = args[0]
    if (not(s.open.contains(repo))) unsupported(s)
    else if (s.repo == repo) outcome(s, repo, "invalid_state")
    else if (Set(args[1], args[2], args[4]).contains("bad/name")) outcome(s, repo, "invalid_argument")
    else {
      val rows = snapshot(s, repo)
      val tip = if (args[1] == "origin" and args[2] == "main") lookup(rows, trackingKey) else ""
      val headKey = refKeys.get(args[4])
      val old = lookup(rows, headKey)
      val expectedHead = if (args[5] == "none") "" else idOf(s, args[5])
      if (tip == "") outcome(s, repo, "not_found")
      else if (tip != idOf(s, args[3]) or old != expectedHead) outcome(s, repo, "invalid_state")
      else if (old != "" and not(reachable(Set(byId.get(tip).name)).contains(byId.get(old).name)))
        outcome(s, repo, "invalid_state")
      else ok(save(s, repo, rows.put(headKey, tip)), repo)
    }
  }

  pure def editRef(s: State, op: str, args: List[str]): Prediction = {
    val key = refKeys.get(args[1])
    val target = idOf(s, args[2])
    val before = lookup(s.staged, key)
    val remove = op == "txn_ref_delete_expected"
    val status = if (not(remove) and not(existsIn(s.staged, byId.get(target)))) "not_found"
                 else if (op == "txn_ref_create") (if (before == "") "ok" else "invalid_state")
                 else if (before == "") "not_found"
                 else if (remove and before != target) "invalid_state"
                 else "ok"
    if (status != "ok") outcome({ ...s, poisoned: true }, s.repo, status)
    else ok({ ...s, staged: if (remove) s.staged.keys().exclude(Set(key)).mapBy(k => s.staged.get(k))
                            else s.staged.put(key, target) }, s.repo)
  }

  pure val decimal = List("0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13",
    "14", "15", "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30",
    "31", "32", "33", "34", "35", "36", "37", "38", "39", "40", "41", "42", "43", "44", "45", "46", "47", "48")

  pure def liveRefs(rows: Inventory): Set[str] =
    refKeys.keys().map(name => refKeys.get(name)).union(Set(trackingKey)).intersect(rows.keys())
  pure def liveObjects(rows: Inventory): Set[str] = reachable(liveRefs(rows).map(key => byId.get(rows.get(key)).name))
  pure def unreachableObjects(rows: Inventory): List[Object] = {
    val live = liveObjects(rows)
    objects.select(row => existsIn(rows, row) and not(live.contains(row.name)))
  }

  pure def checkIntegrity(s: State): Prediction = {
    val dead = unreachableObjects(s.staged)
    val report = List(decimal[liveRefs(s.staged).size()], "0", "0", "0", decimal[liveObjects(s.staged).size()],
      "0", "0", decimal[dead.length()], "0")
    { ...ok(s, s.repo), items: dead.foldl(report, (out, row) => out.concat(List(row.tag, row.id))) }
  }

  pure def txnStep(s: State, op: str, args: List[str]): Prediction = {
    val repo = s.repo
    if (s.txn == "" or args[0] != s.txn) unsupported(s)
    else if (op == "txn_abort" or op == "txn_commit") {
      val ended = { ...s, repo: "", txn: "", mode: "", staged: Map(), poisoned: false }
      if (op == "txn_abort") ok(ended, repo)
      else if (s.poisoned or s.mode != "write") outcome(ended, repo, "invalid_state")
      else ok(save(ended, repo, s.staged), repo)
    } else if (op == "txn_put_datum" or op == "txn_put_object") {
      val datum = op == "txn_put_datum"
      val row = byPacked.get(if (datum) args[1] else args[2])
      val kind = if (datum) "datum" else args[1]
      if (s.mode != "write" or s.poisoned or row.kind != kind
          or not(row.deps.foldl(true, (present, dep) => present and existsIn(s.staged, byName.get(dep))))) unsupported(s)
      else withId(ok({ ...s, staged: s.staged.put(row.key, row.packed) }, repo),
        if (datum) args[2] else args[3], row.id)
    } else if (Set("txn_ref_create", "txn_ref_update", "txn_ref_delete_expected").contains(op))
      editRef(s, op, args)
    else if (op == "txn_ref_get" or op == "txn_tracking_ref_get") {
      val tracking = op == "txn_tracking_ref_get"
      if (tracking and (args[1] == "bad/name" or args[2] == "bad/name")) outcome(s, repo, "invalid_argument")
      else {
        val id = lookup(s.staged, if (tracking) trackingKey else refKeys.get(args[1]))
        if (id == "") outcome(s, repo, "not_found") else withId(ok(s, repo), args[if (tracking) 3 else 2], id)
      }
    } else if (op == "txn_lookup_node") {
      val dag = byId.get(idOf(s, args[1]))
      val binding = dag.entries.select(entry => entry.name == args[2])
      if (binding.length() == 0) outcome(s, repo, "not_found")
      else withId(ok(s, repo), args[3], byName.get(binding.head().target).id)
    } else if (op == "txn_get_object" or op == "txn_get_datum") {
      val datum = op == "txn_get_datum"
      val row = byId.get(idOf(s, if (datum) args[1] else args[2]))
      val kind = if (datum) "datum" else args[1]
      val alias = if (datum) args[2] else args[3]
      if (row.kind != kind or not(existsIn(s.staged, row))) unsupported(s)
      else { ...ok({ ...s, buffers: s.buffers.put(alias, row) }, repo), value: row.packed }
    } else if (op == "txn_check_integrity" and s.mode == "read") checkIntegrity(s)
    else if (op == "txn_collect_garbage" and s.mode == "write" and not(s.poisoned)) {
      val dead = unreachableObjects(s.staged)
      val kept = s.staged.keys().exclude(dead.foldl(Set(), (removed, row) => removed.union(Set(row.key))))
      { ...ok({ ...s, staged: kept.mapBy(key => s.staged.get(key)) }, repo), count: dead.length() }
    } else unsupported(s)
  }

  pure def viewStep(s: State, op: str, args: List[str]): Prediction =
    if (op == "object_decode") {
      val row = s.buffers.get(args[0])
      val decoded = { ...s, views: s.views.put(args[1], row), ids: s.ids.put(args[1], row.reference) }
      { ...ok(decoded, ""), value: row.reference, count: row.count }
    } else if (op == "datum_decode") {
      val row = s.buffers.get(args[0])
      { ...ok(s, ""), value: row.payload, count: row.datumKind }
    } else {
      val row = s.views.get(args[0])
      val index = if (args[1] == "0") 0 else 1
      if (op == "object_view_parent") withId(ok(s, ""), args[2], byName.get(row.deps[index + 1]).id)
      else {
        val entry = row.entries[index]
        { ...withId(ok(s, ""), args[2], byName.get(entry.target).id), items: List(entry.hexName) }
      }
    }

  pure def predict(s: State, a: Attempt): Prediction = {
    val args = a.args
    val op = a.op
    if (op == "repo_open") {
      val repo = args[0]
      if (s.open.contains(repo)) unsupported(s)
      else if (args[1] == "create" and not(s.inventories.keys().contains(repo)))
        ok(save({ ...s, open: s.open.union(Set(repo)) }, repo, Map(schemaKey -> schema)), repo)
      else if (args[1] == "existing" and snapshot(s, repo).keys().contains(schemaKey))
        ok({ ...s, open: s.open.union(Set(repo)) }, repo)
      else unsupported(s)
    } else if (op == "repo_close") ok({ ...s, open: s.open.exclude(Set(args[0])) }, args[0])
    else if (op == "txn_begin" and s.txn == "" and s.open.contains(args[0]))
      ok({ ...s, repo: args[0], mode: args[1], txn: args[2], staged: snapshot(s, args[0]) }, args[0])
    else if (isExport(op) or Set("repo_import_commit", "repo_import_commit_expected", receiptedPush,
                                   "repo_import_commit_tracking").contains(op))
      transfer(s, op, args)
    else if (op == receiptLookup) lookupReceipt(s, args)
    else if (op == "repo_apply_tracking") applyTracking(s, args)
    else if (Set("object_decode", "datum_decode", "object_view_parent", "object_view_entry").contains(op))
      viewStep(s, op, args)
    else txnStep(s, op, args)
  }

  pure def sameDiff(a: Attempt, expected: Set[Change]): bool = a.otherChanges == List()
    and a.changes.length() == expected.size() and a.changes.foldl(Set(), (rows, row) => rows.union(Set(row))) == expected
  pure def pairs(items: List[str], offset: int): Set[List[str]] = items.indices().filter(i => i >= offset and (i - offset) % 2 == 0)
    .map(i => List(items[i], items[i + 1]))
  pure def exportMatches(a: Attempt, root: Object): bool = {
    val needed = reachable(Set(root.name))
    if (a.value == "" or a.items.length() != 1 + 3 * needed.size()) false
    else {
      val rows = range(0, needed.size()).foldl(List(), (out, i) =>
        out.append(List(a.items[3*i + 1], a.items[3*i + 2], a.items[3*i + 3])))
      val actual = rows.foldl({ seen: Set(), valid: true }, (out, frame) => {
        val id = frame[1]
        if (not(byId.keys().contains(id))) { ...out, valid: false }
        else {
          val row = byId.get(id)
          { seen: out.seen.union(Set(row.name)), valid: out.valid and not(out.seen.contains(row.name))
            and frame == List(row.tag, row.id, row.packed)
            and row.deps.foldl(true, (passed, dep) => passed and out.seen.contains(dep)) }
        }
      })
      a.items.head() == root.id and rows[rows.length() - 1][1] == root.id and actual.valid and actual.seen == needed
    }
  }

  pure def verdict(s: State, p: Prediction, a: Attempt, seen: Inventory): str = {
    val expected = diff(snapshot(s, p.repo), snapshot(p.state, p.repo))
    if (p.status == "unsupported_request") "request"
    else if (p.status != a.status) "status"
    else if (not(sameDiff(a, expected))) "inventory"
    else if (isExport(a.op) and p.status == "ok") {
      val root = byId.get(exportRoot(s, a.op, a.args))
      if (not(exportMatches(a, root))) "bundle"
      else if (seen.keys().contains(root.id) and seen.get(root.id) != a.value) "determinism"
      else "pass"
    } else if (p.value != a.value or p.count != a.count) "value"
    else if (a.op == "txn_check_integrity") {
      if (a.items.length() == p.items.length() and a.items.slice(0, 9) == p.items.slice(0, 9)
          and pairs(a.items, 9) == pairs(p.items, 9)) "pass" else "integrity"
    } else if (a.items != p.items) "items"
    else "pass"
  }

  pure def historyVerdicts(observed: Observation): List[str] =
    observed.attempts.foldl({ state: initial, seen: Map(), verdicts: List() }, (out, a) => {
      val p = predict(out.state, a)
      val v = verdict(out.state, p, a, out.seen)
      val seen = if (v == "pass" and isExport(a.op) and a.status == "ok")
        out.seen.put(a.items[0], a.value) else out.seen
      { state: p.state, seen: seen, verdicts: out.verdicts.append(v) }
    }).verdicts
  pure def verdictAccepted(verdict: str): bool = verdict == "pass"

  pure def hasMatch(attempts: List[Attempt], predicate: Attempt => bool): bool =
    attempts.select(predicate).length() > 0
  pure def has(attempts: List[Attempt], op: str, args: List[str], status: str, value: str): bool =
    hasMatch(attempts, a => a.op == op and a.args == args and a.status == status and a.value == value)
  pure def exactExport(a: Attempt, repo: str, root: str, alias: str): bool =
    a.op == "repo_export_commit" and a.args == List(repo, root, alias) and a.status == "ok"

  pure def roundTrips(evidence: List[Observation]): bool = {
    val thin = variants.select(v => v.name == "thin").head().packed
    val alternative = variants.select(v => v.name == "alternative").head().packed
    val root = byName.get("root").id
    val direct = evidence.select(row => {
      val a = row.attempts
      val replay = a.select(step => step.op == "repo_export_commit" or step.op == "repo_import_commit")
      if (replay.length() != 6) false
      else all {
        exactExport(replay[0], "source", "root", "exported"),
        has(List(replay[1]), "repo_import_commit", List("dest", "exported", "imported"), "ok", root),
        exactExport(replay[2], "dest", "imported", "reexported"),
        exactExport(replay[3], "source", "root", "repeated"),
        replay[0].value == replay[2].value and replay[0].value == replay[3].value,
        has(List(replay[5]), "repo_import_commit", List("dest", thin, "thinOverExisting"), "invalid_payload", sentinel)
      }
    })
    val reordered = evidence.select(row => {
      val a = row.attempts.select(step => step.op == "repo_export_commit" or step.op == "repo_import_commit")
      if (a.length() != 3) false
      else all {
        has(List(a[0]), "repo_import_commit", List("dest", alternative, "alternative"), "ok", root),
        exactExport(a[1], "dest", "alternative", "altExport"),
        exactExport(a[2], "source", "root", "firstExport"),
        a[1].value == a[2].value
      }
    })
    direct.length() > 0 and reordered.length() > 0
  }

  pure def guardedRoundTrip(evidence: List[Observation]): bool = evidence.select(row => {
    val a = row.attempts
    val publish = "repo_import_commit_expected"
    val root = byName.get("root").id
    val old = byName.get("oldHead").id
    val thin = variants.select(v => v.name == "thin").head().packed
    all {
      has(a, "repo_export_ref", List("source", "incoming", "missingRef"), "not_found", ""),
      has(a, "repo_export_ref", List("source", "bad/name", "invalidRef"), "invalid_argument", ""),
      has(a, "repo_export_ref", List("dest", "main", "busyExport"), "invalid_state", ""),
      hasMatch(a, x => x.op == "repo_export_ref" and x.args == List("source", "pinned", "candidate")
        and exportMatches(x, byName.get("root"))),
      has(a, publish, List("dest", "prior", "incoming", "none", "busyPush"), "invalid_state", sentinel),
      has(a, publish, List("dest", "prior", "bad/name", "none", "invalidPushRef"), "invalid_argument", sentinel),
      has(a, publish, List("dest", "prior", "incoming", "oldHead", "absent"), "invalid_state", sentinel),
      has(a, publish, List("dest", "prior", "incoming", "none", "created"), "ok", old),
      has(a, publish, List("dest", "prior", "incoming", "none", "staleSameTip"), "invalid_state", sentinel),
      has(a, publish, List("dest", thin, "incoming", "oldHead", "thinSameTip"), "invalid_payload", sentinel),
      has(a, publish, List("dest", "prior", "incoming", "oldHead", "sameTip"), "ok", old),
      has(a, publish, List("dest", "divergent", "incoming", "oldHead", "notFastForward"), "invalid_state", sentinel),
      has(a, publish, List("dest", "candidate", "incoming", "ancestor", "staleFastForward"), "invalid_state", sentinel),
      has(a, "repo_export_commit", List("source", "root", "collectedSourceTip"), "not_found", ""),
      hasMatch(a, x => x.op == "repo_export_ref" and x.args == List("source", "pinned", "movedTip")
        and exportMatches(x, byName.get("other"))),
      has(a, publish, List("dest", "candidate", "incoming", "oldHead", "fastForward"), "ok", root),
      has(a, "txn_ref_get", List("snapshot", "incoming", "tip"), "ok", root),
      has(a, "txn_ref_get", List("snapshot", "main", "tip"), "ok", byName.get("keep").id),
      hasMatch(a, x => x.op == "txn_collect_garbage" and x.status == "ok" and x.count == 5)
    }
  }).length() > 0

  pure def trackingRoundTrip(evidence: List[Observation]): bool = evidence.select(row => {
    val a = row.attempts
    val receive = "repo_import_commit_tracking"
    val root = byName.get("root").id
    val old = byName.get("oldHead").id
    val thin = variants.select(v => v.name == "thin").head().packed
    all {
      has(a, "txn_tracking_ref_get", List("busy", "origin", "main", "noTracking"), "not_found", ""),
      has(a, receive, List("dest", "candidate", "origin", "main", "none", "busyFetch"), "invalid_state", sentinel),
      has(a, receive, List("dest", "candidate", "bad/name", "main", "none", "invalidRemote"), "invalid_argument", sentinel),
      has(a, receive, List("dest", "candidate", "origin", "bad/name", "none", "invalidTrackingName"), "invalid_argument", sentinel),
      has(a, receive, List("dest", "candidate", "origin", "main", "none", "trackingCreated"), "ok", root),
      has(a, receive, List("dest", "candidate", "origin", "main", "root", "trackingSameTip"), "ok", root),
      has(a, receive, List("dest", thin, "origin", "main", "root", "thinFetch"), "invalid_payload", sentinel),
      has(a, receive, List("dest", "prior", "origin", "main", "oldHead", "staleRewind"), "invalid_state", sentinel),
      has(a, receive, List("dest", "prior", "origin", "main", "root", "rewound"), "ok", old),
      hasMatch(a, x => x.op == "txn_collect_garbage" and x.status == "ok" and x.count > 0),
      has(a, "txn_tracking_ref_get", List("tracking", "origin", "main", "fetchedTip"), "ok", old),
      has(a, "txn_ref_get", List("tracking", "main", "unmovedHead"), "ok", byName.get("keep").id)
    }
  }).length() > 0

  pure def applyRoundTrip(evidence: List[Observation]): bool = evidence.select(row => {
    val a = row.attempts
    val op = "repo_apply_tracking"
    val applies = a.select(step => step.op == op)
    all {
      applies.length() == 16,
      has(a, op, List("dest", "origin", "main", "oldHead", "incoming", "none"), "not_found", ""),
      has(a, op, List("dest", "origin", "main", "oldHead", "incoming", "none"), "ok", ""),
      has(a, op, List("dest", "origin", "main", "inspectedTracking", "incoming", "inspectedHead"), "invalid_state", ""),
      has(a, op, List("dest", "origin", "main", "inspectedTracking", "incoming", "oldHead"), "invalid_state", ""),
      has(a, op, List("dest", "origin", "main", "root", "main", "keep"), "invalid_state", ""),
      has(a, op, List("dest", "origin", "main", "root", "incoming", "oldHead"), "ok", ""),
      has(a, op, List("dest", "origin", "main", "root", "incoming", "root"), "ok", ""),
      has(a, op, List("dest", "origin", "main", "oldHead", "incoming", "root"), "invalid_state", ""),
      has(a, "txn_ref_get", List("snapshot", "incoming", "tip"), "ok", byName.get("root").id),
      has(a, "txn_tracking_ref_get", List("afterApply", "origin", "main", "stillTracking"), "ok", byName.get("oldHead").id),
      has(a, "txn_ref_get", List("afterApply", "main", "oldMain"), "ok", byName.get("keep").id)
    }
  }).length() > 0

  pure def receipts(evidence: List[Observation]): bool = evidence.select(row => {
    val a = row.attempts
    val steps = a.select(x => x.op == receiptedPush)
    val lookups = a.select(x => x.op == receiptLookup)
    val root = byName.get("root").id
    val old = byName.get("oldHead").id
    val thin = variants.select(v => v.name == "thin").head().packed
    all {
      hasMatch(a, x => exactExport(x, "source", "root", "receiptCanonical") and x.value != receiptVariant),
      has(steps, receiptedPush, List("dest", sameTipVariant, "incoming", "none", "unused", "noBackfill"),
        "invalid_state", sentinel),
      has(steps, receiptedPush, List("dest", thin, "incoming", "oldHead", "push-A", "truncatedIntent"),
        "invalid_payload", sentinel),
      has(steps, receiptedPush, List("dest", receiptVariant, "incoming", "oldHead", "push-A", "firstReceipt"),
        "ok", root),
      hasMatch(steps, x => x.args[5] == "sameTipReceipt" and x.status == "ok" and x.changes.length() == 1
        and x.changes[0].key == receiptKeys.get("same-tip")),
      Set("expectedCollision", "refCollision", "selectedCollision", "payloadCollision").subseteq(
        steps.select(x => x.status == "invalid_state").foldl(Set(), (ids, x) => ids.union(Set(x.args[5])))),
      has(a, "repo_export_commit", List("dest", "root", "collectedReceiptRoot"), "not_found", ""),
      has(a, "repo_export_commit", List("dest", "oldHead", "collectedSameTipRoot"), "not_found", ""),
      has(steps, receiptedPush, List("dest", receiptVariant, "incoming", "oldHead", "push-A", "retryAfterCollection"),
        "ok", root),
      has(steps, receiptedPush, List("dest", sameTipVariant, "incoming", "oldHead", "same-tip", "sameTipRetryAfterCollection"),
        "ok", old),
      has(lookups, receiptLookup, List("dest", "unused", "incoming", "none", "oldHead", sameTipSha256,
        "missingLegacy"), "not_found", sentinel),
      has(lookups, receiptLookup, List("dest", "push-A", "incoming", "oldHead", "root", receiptSha256,
        "notYetRecorded"), "not_found", sentinel),
      Set("lookupWrongHead", "lookupWrongExpectedTip", "lookupWrongExpectedTag", "lookupWrongRoot",
        "lookupWrongDigest", "busyLookup").subseteq(lookups.select(x => x.status == "invalid_state")
          .foldl(Set(), (ids, x) => ids.union(Set(x.args[6])))),
      has(lookups, receiptLookup, List("dest", "push-A", "incoming", "oldHead", "root", receiptSha256,
        "immediateLookup"), "ok", root),
      has(lookups, receiptLookup, List("dest", "push-A", "incoming", "oldHead", "root", receiptSha256,
        "lookupAfterCollection"), "ok", root),
      has(lookups, receiptLookup, List("dest", "same-tip", "incoming", "oldHead", "oldHead", sameTipSha256,
        "lookupSameTipAfterCollection"), "ok", old),
      has(lookups, receiptLookup, List("dest", "initial", "pinned", "none", "oldHead", sameTipSha256,
        "lookupExpectedAbsent"), "ok", old),
      lookups.foldl(true, (passed, x) => passed and x.changes == List() and x.otherChanges == List())
    }
  }).length() > 0

  pure def coveragePass(evidence: List[Observation], _verdicts: List[List[str]]): bool = {
    val ids = byName
    val allAttempts = evidence.foldl(List(), (out, row) => out.concat(row.attempts))
    val imports = allAttempts.select(a => a.op == "repo_import_commit")
    val missing = "ffffffffffffffffffffffffffffffff"
    val rounds = evidence.select(row => {
      val a = row.attempts
      all {
        has(a, "txn_ref_create", List("result", "result-pin", "resultA"), "ok", ""),
        has(a, "txn_ref_create", List("result", "result-pin", "resultB"), "invalid_state", ""),
        has(a, "txn_commit", List("result"), "invalid_state", ""),
        has(a, "repo_import_commit", List("source", "returnedBundle", "returnedAgain"), "ok", ids.get("resultA").id),
        has(a, "txn_ref_get", List("capture", "main", "originalMain"), "ok", ids.get("other").id),
        has(a, "txn_ref_get", List("stale", "main", "staleActual"), "ok", ids.get("other").id),
        ids.get("other").id != ids.get("root").id,
        has(a, "txn_abort", List("stale"), "ok", ""),
        has(a, "txn_ref_get", List("publish", "main", "publishActual"), "ok", ids.get("other").id),
        has(a, "txn_ref_get", List("lineage", "main", "publishedResult"), "ok", ids.get("resultA").id),
        has(a, "txn_ref_get", List("lineage", "result-pin", "releasedResult"), "ok", ids.get("resultA").id),
        has(a, "txn_ref_get", List("noPin", "result-pin", "noPin"), "not_found", ""),
        has(a, "txn_ref_delete_expected", List("release", "incoming", "keep"), "invalid_state", ""),
        has(a, "txn_ref_delete_expected", List("release", "incoming", "imported"), "not_found", ""),
        has(a, "txn_ref_get", List("noStage", "incoming", "noStage"), "not_found", ""),
        a.select(step => step.op == "txn_check_integrity" and step.status == "ok").length() == 4
      }
    }).length() > 0
    all {
      variants.foldl(true, (covered, fixture) => covered
        and hasMatch(imports, a => a.args[1] == fixture.packed and a.status == fixture.status)),
      has(allAttempts, "repo_export_commit", List("dest", missing, "missingBundle"), "not_found", ""),
      has(allAttempts, "repo_export_commit", List("dest", "keep", "busyBundle"), "invalid_state", ""),
      hasMatch(imports, a => a.args[2] == "busyId" and a.status == "invalid_state"),
      hasMatch(allAttempts, a => a.op == "txn_lookup_node" and a.status == "not_found"),
      has(allAttempts, "object_view_parent", List("inputView", "0", "firstParent"), "ok", ids.get("otherParent").id),
      has(allAttempts, "object_view_parent", List("inputView", "1", "secondParent"), "ok", ids.get("oldHead").id),
      hasMatch(allAttempts, a => a.op == "datum_decode" and a.value == ids.get("first").payload),
      hasMatch(allAttempts, a => a.op == "datum_decode" and a.value == ids.get("fifth").payload),
      roundTrips(evidence),
      guardedRoundTrip(evidence),
      trackingRoundTrip(evidence),
      applyRoundTrip(evidence),
      receipts(evidence),
      rounds
    }
  }

  pure val badImport = variants.select(v => v.name == "thin").head()
  pure val dest = { ...initial, open: Set("dest"), inventories: Map("dest" -> Map(schemaKey -> schema)) }
  pure val rejet: Attempt = { op: "repo_import_commit", args: List("dest", badImport.packed, "bad"),
    status: "invalid_payload", value: sentinel, count: 0, items: List(), changes: List(), otherChanges: List() }
  pure val leak = { kind: "added", key: byName.get("ancestor").key, before: "", after: byName.get("ancestor").packed }
  pure val controlsPass = {
    val p = predict(dest, rejet)
    val tip = byName.get("root").id
    val old = byName.get("oldHead").id
    val headKey = refKeys.get("incoming")
    val before = save(dest, "dest", snapshot(dest, "dest").put(headKey, old).put(trackingKey, old))
    val staleApply: Attempt = { ...rejet, op: "repo_apply_tracking",
      args: List("dest", "origin", "main", tip, "incoming", old), status: "invalid_state", value: "" }
    val q = predict(before, staleApply)
    val slipped = { kind: "modified", key: headKey, before: old, after: tip }
    val retryCase: Attempt = { ...rejet, op: receiptedPush,
      args: List("dest", receiptVariant, "incoming", old, "push-A", "retry"), status: "ok", value: tip }
    val receiptsOnly = save(dest, "dest", snapshot(dest, "dest").put(receiptKeys.get("push-A"),
      receiptBytes(receiptVariant, "incoming", old)))
    val retry = predict(receiptsOnly, retryCase)
    val lookupCase: Attempt = { ...retryCase, op: receiptLookup,
      args: List("dest", "push-A", "incoming", old, tip, receiptSha256, "lookup") }
    val historical = predict(receiptsOnly, lookupCase)
    all {
      verdict(receiptsOnly, historical, lookupCase, Map()) == "pass",
      verdict(receiptsOnly, historical, { ...lookupCase, status: "not_found" }, Map()) == "status",
      verdict(receiptsOnly, historical, { ...lookupCase, changes: List(leak) }, Map()) == "inventory",
      verdict(receiptsOnly, historical, { ...lookupCase, value: old }, Map()) == "value",
      verdict(receiptsOnly, retry, retryCase, Map()) == "pass",
      verdict(receiptsOnly, retry, { ...retryCase, changes: List(leak) }, Map()) == "inventory",
      verdict(receiptsOnly, retry, { ...retryCase, value: old }, Map()) == "value",
      verdict(before, q, staleApply, Map()) == "pass",
      verdict(before, q, { ...staleApply, status: "ok" }, Map()) == "status",
      verdict(before, q, { ...staleApply, changes: List(slipped) }, Map()) == "inventory",
      verdict(dest, p, rejet, Map()) == "pass",
      verdict(dest, p, { ...rejet, changes: List(leak) }, Map()) == "inventory",
      verdict(dest, p, { ...rejet, otherChanges: List(leak) }, Map()) == "inventory",
      verdict(dest, p, { ...rejet, value: byName.get("ancestor").id }, Map()) == "value",
      not(exportMatches({ ...rejet, value: "abcd", items: List(byName.get("oldHead").id) }, byName.get("oldHead")))
    }
  }
}
