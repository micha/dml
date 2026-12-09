// M6 application workflow rules, separate from one-CAPI core replay. Fixture
// source closure is captured BEFORE public operations; closed inventories compare
// exact full maps, not permissive key-family deltas. Rival writers have explicitly
// planned bytes. The runner observes outcomes; these rules own all verdicts.
module porcelain_sync_workflow_rules {
  pure val schemaKey = "6d6574612f736368656d61"
  pure val schema = "444d4c310100010018000000000000000000000002000000"
  type Snapshot = { heads: List[str], tags: List[str], trackingHeads: List[str], trackingTags: List[str], objects: int, damage: int }
  type Remote = { heads: List[str], tags: List[str], receipts: int }
  type Attempt = { label: str, backend: str, status: str, ack: bool, state: bool,
    operationId: str, bulk: List[str], local: Snapshot, beforeRaw: List[List[str]],
    afterRaw: List[List[str]], goldenObjects: List[List[str]], remote: Remote,
    operations: List[str], replacement: str, fixtureObjects: List[List[str]],
    baseObjects: List[List[str]], definition: str, resultId: str, resultTag: str }
  type Observation = { backend: str, attempts: List[Attempt] }
  pure val headKey = "726566732f72656d6f7465732f6f726967696e2f68656164732f73616d65"
  pure val tagKey = "726566732f72656d6f7465732f6f726967696e2f746167732f73616d65"
  pure val remoteKey = "6d6574612f72656d6f7465732f6f726967696e"
  pure val modes = List("head", "tag", "same-tag", "paused", "resume", "lost", "close", "tracking-race", "definition-race",
    "fetch", "fetch-tracking-race", "fetch-definition-race", "bulk", "delete", "stale-delete")
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure def anyList(xs: List[a], f: a => bool): bool = xs.indices().exists(i => f(xs[i]))
  pure def mapping(rows: List[List[str]]): str -> str = rows.foldl(Map(), (out, row) => out.put(row[0], row[1]))
  pure def expectedStatus(label: str): str =
    if (Set("same-tag", "tracking-race", "definition-race", "fetch-tracking-race", "fetch-definition-race", "stale-delete").contains(label)) "invalid_state"
    else if (label == "paused") "paused" else if (Set("lost", "close").contains(label)) "outcome_unknown" else "ok"
  pure def receiving(label: str): bool = Set("fetch", "fetch-tracking-race", "fetch-definition-race", "bulk").contains(label)
  pure def expectedBefore(a: Attempt): str -> str = {
    val initial = Map(schemaKey -> schema, remoteKey -> a.definition)
    val objects = if (receiving(a.label)) a.baseObjects else a.fixtureObjects
    val stored = objects.foldl(initial, (out, row) => out.put(row[0], row[1]))
    val refs = if (receiving(a.label)) stored.put("726566732f68656164732f6d61696e", "base")
      else stored.put("726566732f68656164732f62617365", "base")
        .put("726566732f68656164732f6d65726765", "merge")
        .put("726566732f68656164732f6e657874", "next")
        .put("726566732f68656164732f73616d65", "merge")
        .put("726566732f68656164732f73696465", "side")
        .put("726566732f746167732f73616d65", "side")
    if (Set("same-tag", "delete", "stale-delete").contains(a.label))
      refs.put(headKey, if (a.label == "stale-delete") "base" else "merge").put(tagKey, "side") else refs
  }
  pure def expectedRows(a: Attempt): str -> str = {
    val before = mapping(a.beforeRaw)
    val base = if (Set("fetch", "bulk").contains(a.label)) a.goldenObjects.foldl(before,
      (out, row) => out.put(row[0], row[1])) else before
    if (Set("head", "resume", "fetch").contains(a.label)) base.put(headKey, "merge")
    else if (a.label == "tag") base.put(tagKey, "side")
    else if (a.label == "bulk") base.put(headKey, "merge").put(tagKey, "side")
    else if (Set("tracking-race", "fetch-tracking-race").contains(a.label)) base.put(headKey, "base")
    else if (Set("definition-race", "fetch-definition-race").contains(a.label)) base.put(remoteKey, a.replacement)
    else base
  }
  pure def verdict(a: Attempt): str = {
    val label = a.label
    val receive = receiving(label)
    val setup = Set("same-tag", "delete", "stale-delete").contains(label)
    val headRows = if (Set("head", "resume", "fetch", "bulk").contains(label) or setup and label != "stale-delete") List("origin/same=merge")
      else if (Set("tracking-race", "fetch-tracking-race", "stale-delete").contains(label)) List("origin/same=base") else List()
    val tags = if (Set("tag", "bulk").contains(label) or setup) List("origin/same=side") else List()
    val expectedAck = Set("head", "tag", "resume", "tracking-race", "definition-race").contains(label)
    val remoteHead = not(Set("tag", "paused", "delete").contains(label))
    val remoteTag = receive or setup or label == "tag"
    val receipts = if (receive or setup) 2 else if (label == "paused") 0 else 1
    if (a.status != expectedStatus(label)) "status"
    else if (a.ack != expectedAck) "acknowledgment"
    else if (a.state != not(Set("bulk", "delete", "stale-delete").contains(label))) "state_custody"
    else if (Set("bulk", "delete", "stale-delete").contains(label) != (a.operationId == "")) "operation_identity"
    else if (a.bulk != (if (label == "bulk") List("heads/same=merge", "tags/same=side") else List())) "bulk_kind_name"
    else if (a.resultId != (if (Set("head", "resume", "fetch").contains(label)) "merge" else if (label == "tag") "side" else "") or
      a.resultTag != "") "returned_snapshot"
    else if (a.local.damage != 0) "integrity"
    else if (a.local.heads != (if (receive) List("main=base") else List("base=base", "merge=merge", "next=next", "same=merge", "side=side")) or
      a.local.tags != (if (receive) List() else List("same=side"))) "local_adoption"
    else if (a.local.trackingHeads != headRows or a.local.trackingTags != tags) "typed_tracking"
    else if (a.local.objects != (if (Set("fetch", "bulk").contains(label)) 15 else if (receive) 5 else 16)) "closure_inventory"
    else if (a.remote.heads != (if (remoteHead) List("same=merge") else List()) or
      a.remote.tags != (if (remoteTag) List("same=side") else List()) or a.remote.receipts != receipts) "remote_effect"
    else if (mapping(a.beforeRaw) != expectedBefore(a) or a.fixtureObjects.length() != 16 or
      a.baseObjects.length() != 5 or a.goldenObjects.length() != 15) "closed_initial_inventory"
    else if (anyList(a.beforeRaw, row => row.length() != 2) or anyList(a.afterRaw, row => row.length() != 2) or
      mapping(a.beforeRaw).keys().size() != a.beforeRaw.length() or mapping(a.afterRaw).keys().size() != a.afterRaw.length() or
      mapping(a.afterRaw) != expectedRows(a)) "closed_raw_inventory"
    else if (anyList(a.operations, op => Set("list_page", "delete_object").contains(op))) "routine_gc_io"
    else "ok"
  }
  pure def historyVerdicts(o: Observation): List[str] = mapList(o.attempts, verdict)
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = all {
    rows.length() == 4, results.length() == 4,
    mapList(rows, o => o.backend) == List("filesystem", "ssh", "testnative", "testcas"),
    rows.indices().forall(i => mapList(rows[i].attempts, a => a.label) == modes.select(mode =>
      not(rows[i].backend == "filesystem" and Set("lost", "close").contains(mode)))) }
  pure val sampleObjects = mapList(List("o0", "o1", "o2", "o3", "o4", "o5", "o6", "o7", "o8", "o9", "o10", "o11", "o12", "o13", "o14", "o15"),
    key => List(key, "fixture-bytes"))
  pure val sampleBefore = sampleObjects.concat(List(List(schemaKey, schema), List(remoteKey, "definition"),
    List("726566732f68656164732f62617365", "base"), List("726566732f68656164732f6d65726765", "merge"),
    List("726566732f68656164732f6e657874", "next"), List("726566732f68656164732f73616d65", "merge"),
    List("726566732f68656164732f73696465", "side"), List("726566732f746167732f73616d65", "side")))
  pure val sample: Attempt = { label: "paused", backend: "filesystem", status: "paused", ack: false,
    state: true, operationId: "original", bulk: List(),
    local: { heads: List("base=base", "merge=merge", "next=next", "same=merge", "side=side"),
      tags: List("same=side"), trackingHeads: List(), trackingTags: List(), objects: 16, damage: 0 },
    beforeRaw: sampleBefore, afterRaw: sampleBefore, goldenObjects: sampleObjects.slice(0, 15),
    fixtureObjects: sampleObjects, baseObjects: sampleObjects.slice(0, 5), definition: "definition", resultId: "", resultTag: "",
    remote: { heads: List(), tags: List(), receipts: 0 }, operations: List(), replacement: "target" }
  pure val controlsPass = all { verdict(sample) == "ok",
    verdict({ ...sample, ack: true }) == "acknowledgment",
    verdict({ ...sample, state: false }) == "state_custody",
    verdict({ ...sample, local: { ...sample.local, trackingHeads: List("origin/same=merge") } }) == "typed_tracking",
    verdict({ ...sample, local: { ...sample.local, heads: List() } }) == "local_adoption",
    verdict({ ...sample, afterRaw: sample.afterRaw.append(List("extra", "row")) }) == "closed_raw_inventory",
    verdict({ ...sample, afterRaw: List(List("schema", "wrong")) }) == "closed_raw_inventory",
    verdict({ ...sample, beforeRaw: sampleBefore.append(List("extra", "row")), afterRaw: sampleBefore.append(List("extra", "row")) }) == "closed_initial_inventory",
    verdict({ ...sample, resultId: "unrelated" }) == "returned_snapshot",
    verdict({ ...sample, operations: List("delete_object") }) == "routine_gc_io" }
}
