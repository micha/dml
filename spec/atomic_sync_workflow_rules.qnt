// Independent workflow oracle: exact typed inventories and submitted input plans.
// IDs/guards are opaque caller-selection observations, never runner verdicts.
module atomic_sync_workflow_rules {
  type Ref = { kind: str, name: str, id: str }
  type Update = { kind: str, name: str, op: str, expected: str, target: str, trackingExpected: str }
  type Attempt = { backend: str, label: str, status: str, updates: List[Update],
    beforeRefs: List[Ref], afterRefs: List[Ref], beforeTracking: List[Ref], afterTracking: List[Ref],
    beforeReceipts: int, afterReceipts: int, acknowledged: bool }
  type Observation = { attempts: List[Attempt] }
  pure val backends = List("filesystem", "ssh", "testnative", "testcas")
  pure def labels(backend: str): List[str] = List("initial", "conflict", "advance", "delete", "historical", "fetch", "paused", "resumed")
    .concat(if (backend != "filesystem") List("unknown", "unknown-recover", "close-unknown", "close-unknown-recover") else List())
    .concat(List("cli-push", "cli-lookup", "cli-resume", "cli-fetch"))
    .concat(if (backend == "testnative") List("unsupported") else List())
    .concat(if (backend == "testcas") List("etag", "delete-last") else List())
    .concat(List("wide", if (backend == "testcas") "wide-fetch" else "overflow-fetch", "wide-prune"))
  pure def status(label: str): str = if (label == "conflict") "invalid_state"
    else if (label == "paused") "paused"
    else if (Set("unknown", "close-unknown").contains(label)) "outcome_unknown"
    else if (label == "unsupported") "unsupported_profile"
    else if (label == "etag") "conflict" else if (label == "overflow-fetch") "invalid_argument" else "ok"
  type Refs = (str, str) -> str
  pure def refMap(refs: List[Ref]): Refs = refs.indices().map(i => ((refs[i].kind, refs[i].name), refs[i].id)).setToMap()
  pure def tip(refs: Refs, known: Set[(str, str)], kind: str, name: str): str =
    if (known.contains((kind, name))) refs.get((kind, name)) else ""
  pure def apply(refs: Refs, updates: List[Update], tracking: bool): Refs = {
    val selected = updates.indices().filter(i => not(tracking) or updates[i].op != "delete")
    val touched = selected.map(i => (updates[i].kind, updates[i].name))
    val puts = selected.filter(i => updates[i].op != "delete")
      .map(i => ((updates[i].kind, updates[i].name), updates[i].target))
    refs.keys().exclude(touched).map(k => (k, refs.get(k))).union(puts).setToMap()
  }
  pure def validPlan(updates: List[Update], tracking: bool): bool =
    (if (tracking) updates.length() >= 0 else updates.length() >= 1) and updates.length() <= 256 and
    updates.indices().forall(i => {
      val u = updates[i]
      Set("head", "tag").contains(u.kind) and
      (if (tracking) u.op == "put" and u.target != "" else
        if (u.op == "delete") u.expected != "" and u.target == ""
        else if (u.op == "force_put") u.kind == "head" and u.expected != "" and u.target != ""
        else u.op == "put" and u.target != "" and (u.kind == "head" or u.expected == ""))
    }) and updates.indices().map(i => (updates[i].kind, updates[i].name)).size() == updates.length()
  pure def accepted(a: Attempt): bool = {
    val published = Set("initial", "advance", "delete", "resumed", "unknown", "close-unknown", "delete-last", "cli-push", "wide").contains(a.label)
    val tracked = Set("initial", "advance", "resumed", "fetch", "unknown-recover", "close-unknown-recover", "cli-fetch", "wide").contains(a.label)
    val fetched = Set("fetch", "cli-fetch", "wide-fetch").contains(a.label)
    val recovered = Set("historical", "unknown-recover", "close-unknown-recover").contains(a.label)
    val beforeRefs = refMap(a.beforeRefs)
    val afterRefs = refMap(a.afterRefs)
    val beforeTracking = refMap(a.beforeTracking)
    val afterTracking = refMap(a.afterTracking)
    val refKeys = beforeRefs.keys()
    val trackingKeys = beforeTracking.keys()
    val expectedRefs = if (published) apply(beforeRefs, a.updates, false) else beforeRefs
    val expectedTracking = if (tracked or fetched) apply(beforeTracking, a.updates, true) else beforeTracking
    all {
      a.status == status(a.label),
      beforeRefs.keys().size() == a.beforeRefs.length() and afterRefs.keys().size() == a.afterRefs.length(),
      beforeTracking.keys().size() == a.beforeTracking.length() and afterTracking.keys().size() == a.afterTracking.length(),
      afterRefs == expectedRefs,
      afterTracking == expectedTracking,
      not(published) or validPlan(a.updates, false),
      not(fetched) or validPlan(a.updates, true),
      not(published) or a.updates.indices().forall(i =>
        tip(beforeRefs, refKeys, a.updates[i].kind, a.updates[i].name) == a.updates[i].expected),
      not(tracked or fetched) or a.updates.indices().forall(i => a.updates[i].op == "delete" or
        tip(beforeTracking, trackingKeys, a.updates[i].kind, a.updates[i].name) == a.updates[i].trackingExpected),
      not(fetched) or beforeRefs == apply(Map(), a.updates, false),
      a.afterReceipts == a.beforeReceipts + (if (published) 1 else if (a.label == "wide-prune") -1 else 0),
      not(recovered) or a.acknowledged,
      not(Set("unknown", "close-unknown", "paused", "etag").contains(a.label)) or not(a.acknowledged),
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) => out.append(if (accepted(a)) "pass" else "atomic_batch_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.foldl(List(), (out, a) => out.append((a.backend, a.label))) == backends.foldl(List(), (out, b) => labels(b).foldl(out, (rows, l) => rows.append((b, l))))
  pure val keep: Ref = { kind: "tag", name: "untouched", id: "old" }
  pure val first: Ref = { kind: "head", name: "one", id: "new-one" }
  pure val second: Ref = { kind: "head", name: "two", id: "new-two" }
  pure val firstPut: Update = { kind: "head", name: "one", op: "put", expected: "", target: "new-one", trackingExpected: "" }
  pure val secondPut: Update = { kind: "head", name: "two", op: "put", expected: "", target: "new-two", trackingExpected: "" }
  pure val control: Attempt = { backend: "filesystem", label: "initial", status: "ok", updates: List(firstPut, secondPut),
    beforeRefs: List(keep), afterRefs: List(keep, first, second), beforeTracking: List(keep), afterTracking: List(keep, first, second),
    beforeReceipts: 0, afterReceipts: 1, acknowledged: false }
  pure val fetchControl: Attempt = { ...control, label: "fetch", beforeRefs: List(first, second),
    afterRefs: List(first, second), afterReceipts: 0 }
  pure val controlsPass = all { accepted(control), accepted(fetchControl),
    accepted({ ...control, updates: List(secondPut, firstPut), afterRefs: List(second, keep, first) }),
    // A successful prefix plus a receipt is NOT atomic publication.
    not(accepted({ ...control, afterRefs: List(keep, first) })),
    // Nor may successful ACK/fetch publish only a prefix of tracking changes.
    not(accepted({ ...control, afterTracking: List(keep, first) })),
    not(accepted({ ...fetchControl, afterTracking: List(keep, first) })),
    not(accepted({ ...control, afterRefs: List(first, second) })),
    not(accepted({ ...control, afterRefs: List(keep, first, { ...second, id: "wrong" }) })),
    not(accepted({ ...control, afterReceipts: 0 })),
    not(accepted({ ...control, status: "invalid_state" })),
    not(accepted({ ...control, label: "unknown", status: "outcome_unknown", afterTracking: List(keep), acknowledged: true })),
    not(accepted({ ...control, updates: List(firstPut, firstPut) })),
  }
}
