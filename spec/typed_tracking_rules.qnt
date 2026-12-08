module typed_tracking_rules {
  import python_binding_fixture.* from "./python_binding_fixture"
  import typed_tracking_histories as h from "./typed_tracking_histories"
  type Change = { kind: str, key: str, before: str, after: str }
  type Attempt = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  type Inventory = str -> str
  // Closed golden inventories for this finite history. IDs are XXH3-128 over
  // the documented masked record domain, independently computed from literal
  // packed records, never inferred from replay outcomes.
  pure val records = Map(
    "tree" -> { id: "3d59a6a9e972e506439764c073478164", key: "6f626a656374732f74726565732f3364353961366139653937326535303634333937363463303733343738313634", packed: "444d4c310100050018000000000000000000000000000000" },
    "root" -> { id: "d371ef52cac51307726f79c02f367a56", key: "6f626a656374732f636f6d6d6974732f6433373165663532636163353133303737323666373963303266333637613536", packed: "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000" },
    "child" -> { id: "964f70d29d2e06523c0fded8f1d94528", key: "6f626a656374732f636f6d6d6974732f3936346637306432396432653036353233633066646564386631643934353238", packed: "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56" },
    "grandchild" -> { id: "ed7516c78c69ccc5a7271db6a4da1653", key: "6f626a656374732f636f6d6d6974732f6564373531366337386336396363633561373237316462366134646131363533", packed: "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000964f70d29d2e06523c0fded8f1d94528" },
    "divergent" -> { id: "8aed546949977cb02cf00c424befa66d", key: "6f626a656374732f636f6d6d6974732f3861656435343639343939373763623032636630306334323462656661363664", packed: "444d4c31010006004800000000000000000000003d59a6a9e972e506439764c07347816402000000d371ef52cac51307726f79c02f367a56964f70d29d2e06523c0fded8f1d94528" })
  pure val schema: Inventory = Map("6d6574612f736368656d61" -> "444d4c310100010018000000000000000000000002000000")
  pure val localHead = "726566732f68656164732f6d61696e"
  pure val localTag = "726566732f746167732f6d61696e"
  pure val trackingHead = "726566732f72656d6f7465732f6f726967696e2f68656164732f6d61696e"
  pure val trackingTag = "726566732f72656d6f7465732f6f726967696e2f746167732f6d61696e"
  pure val adjacentTag = "726566732f72656d6f7465732f6f726967696e322f746167732f6d61696e"
  pure val seeded = records.keys().fold(schema, (out, alias) => {
    val record = records.get(alias)
    out.put(record.key, record.packed)
  }).put(localHead, records.get("root").id).put(localTag, records.get("root").id)
    .put(trackingHead, records.get("child").id).put(trackingTag, records.get("grandchild").id)
    .put(adjacentTag, records.get("root").id)
  pure val advanced = seeded.put(trackingHead, records.get("grandchild").id).put(trackingTag, records.get("divergent").id)
  pure val tagOnly = advanced.keys().exclude(Set(localHead, localTag, trackingHead, adjacentTag, records.get("grandchild").key))
    .mapBy(key => advanced.get(key))
  pure val publications = List(schema, seeded, advanced, tagOnly, schema)
  pure def lookup(rows: Inventory, key: str): str = if (rows.keys().contains(key)) rows.get(key) else ""
  pure def diff(before: Inventory, after: Inventory): Set[Change] =
    before.keys().union(after.keys()).map(key => {
      val old = lookup(before, key)
      val current = lookup(after, key)
      { key: key, before: old, after: current,
        kind: if (old == "") "added" else if (current == "") "removed" else "modified" }
    }).filter(row => row.before != row.after)
  pure def changeSet(changes: List[Change]): Set[Change] = changes.foldl(Set(), (out, row) => out.union(Set(row)))
  pure def changeList(before: Inventory, after: Inventory): List[Change] = diff(before, after).fold(List(), (out, row) => out.append(row))
  pure def exactChanges(a: Attempt, before: Inventory, after: Inventory): bool =
    a.changes.length() == changeSet(a.changes).size() and changeSet(a.changes) == diff(before, after)
  pure def matches(saved: str -> str, value: str, expected: Value): bool = match expected {
    | NoValue => true
    | Exact(text) => value == text
    | Saved(key) => saved.keys().contains(key) and value == saved.get(key)
    | SavedPacked(key) => saved.keys().contains(key) and value == saved.get(key)
  }
  pure def requests(history: List[Check]): List[Request] = history.mapList(c => c.request)
  pure def verdict(a: Attempt, c: Check, saved: str -> str): str =
    if (a.status != c.expect.status) "wrong_status"
    else if (a.op == "object_encode" and a.value != records.get(a.args[a.args.length() - 1]).packed) "wrong_record"
    else if (a.op == "txn_put_object" and a.value != records.get(c.save).id) "wrong_id"
    else if (a.count != c.expect.count or not(matches(saved, a.value, c.expect.value))) "wrong_result"
    else if (a.items.length() != c.expect.items.length() or
      not(c.expect.items.indices().forall(i => matches(saved, a.items[i], c.expect.items[i])))) "wrong_items"
    else if ((a.changes.length() > 0) != c.expect.writes or a.otherChanges.length() != 0) "wrong_inventory"
    else "ok"
  pure def historyVerdicts(row: Observation): List[str] = {
    val found = h::cases.select(history => requests(history) == row.attempts.mapList(a => { op: a.op, args: a.args }))
    if (found.length() != 1) row.attempts.mapList(_ => "unknown_history") else {
      val checks = found[0]
      val initial: { saved: str -> str, verdicts: List[str], committed: Inventory, publication: int } =
        { saved: Map(), verdicts: List(), committed: Map(), publication: 0 }
      range(0, checks.length()).foldl(initial, (out, i) => {
        val c = checks[i]
        val a = row.attempts[i]
        val basic = verdict(a, c, out.saved)
        val after = if (c.expect.writes) publications[out.publication] else out.committed
        val result = if (basic == "ok" and not(exactChanges(a, out.committed, after))) "wrong_exact_inventory" else basic
        { saved: if (result == "ok" and c.save != "") out.saved.put(c.save, a.value) else out.saved,
          committed: after, publication: out.publication + (if (c.expect.writes) 1 else 0),
          verdicts: out.verdicts.append(result) }
      }).verdicts
    }
  }
  pure val probe: Attempt = { op: "txn_tracking_tag_list", args: List("txn", "origin"), status: "ok", value: "", count: 1,
    items: List("6f726967696e", "6d61696e", "id"), changes: List(), otherChanges: List() }
  pure val probeRule = h::listing("tag", "origin", 1, List(Exact("6f726967696e"), Exact("6d61696e"), Exact("id")))
  pure val controlsPass = and {
    verdict(probe, probeRule, Map()) == "ok",
    verdict({ ...probe, status: "not_found" }, probeRule, Map()) == "wrong_status",
    verdict({ ...probe, count: 0 }, probeRule, Map()) == "wrong_result",
    verdict({ ...probe, items: List("6f726967696e", "6d61696e", "wrong") }, probeRule, Map()) == "wrong_items",
    verdict(probe, { ...probeRule, expect: { ...probeRule.expect, writes: true } }, Map()) == "wrong_inventory",
    exactChanges({ ...probe, changes: changeList(schema, seeded) }, schema, seeded),
    not(exactChanges({ ...probe, changes: changeList(schema, seeded.put("unrelated", "bad")) }, schema, seeded)),
    not(exactChanges({ ...probe, changes: changeList(schema, seeded.put(trackingTag, records.get("root").id)) }, schema, seeded)),
    not(exactChanges({ ...probe, changes: changeList(schema, seeded).append({ kind: "added", key: localTag, before: "", after: records.get("root").id }) }, schema, seeded))
  }
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool =
    rows.mapList(row => row.attempts.mapList(a => { op: a.op, args: a.args })) == h::cases.mapList(requests) and
    results.indices().forall(i => results[i].length() == h::cases[i].length() and results[i].indices().forall(j => verdictAccepted(results[i][j])))
}
