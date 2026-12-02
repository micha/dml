// Design model, not the wire format or SDK implementation.
module s3_remote_design {
  // Two receipted writers, two initialized refs, two possible IDs, and
  // five valid DMLB digests. First creation from absence is covered by replay.
  // The receiver follows this protocol; GET is strongly consistent, successful
  // conditional PUTs serialize against one opaque, non-repeating index token,
  // and staging is immutable. SHA-256 collisions, deletions, and arbitrary
  // external writes are outside this model. Fairness/delivery are not assumed.
  pure val base = 1
  pure val left = 2
  pure val right = 3
  pure val merge = 4
  pure val main = 0
  pure val other = 1
  pure val firstId = 1
  pure val secondId = 2
  pure val writers = Set(0, 1)
  type Intent = { ref: int, expected: int, root: int, digest: int }
  type Attempt = { id: int, intent: Intent, phase: str, revision: int }
  type Index = { heads: List[int], pointers: List[int], receipts: int -> Intent, revision: int }
  type Event = { index: Index, staged: Set[int], writer: int, kind: str }
  pure val start: Index = { heads: List(base, base), pointers: List(base, base), receipts: Map(), revision: 0 }
  pure val initialBundles = Set(base)
  pure val none: Event = { index: start, staged: initialBundles, writer: 0, kind: "" }
  pure val first: Intent = { ref: main, expected: base, root: left, digest: left }
  pure def attempt(id: int, intent: Intent): Attempt = { id: id, intent: intent, phase: "read", revision: 0 }
  pure def ff(old: int, root: int): bool = old == root or (old == base and root > base) or root == merge

  var index: Index
  var staged: Set[int]
  var calls: List[Attempt]
  var accepted: List[int] // ghost publication order for independent reconstruction
  var lost: Set[int]
  var event: Event

  action init = {
    nondet fixture = Set(
      (firstId, first), // exact replay
      (firstId, { ...first, ref: other }), // global ID collision on disjoint ref
      (firstId, { ...first, digest: 5 }), // valid alternative bytes for same root
      (secondId, { ...first, ref: other }), // disjoint ref lost ETag race
      (secondId, { ...first, root: right, digest: right }), // competing update on same ref
      (secondId, { ...first, expected: left, root: merge, digest: merge }), // subsequent advance
      (secondId, { ...first, expected: left, root: right, digest: right }), // divergence
      (secondId, { ...first, root: base, digest: 5 }) // same-tip receipt, alternative valid bytes
    ).oneOf()
    all {
      index' = start, staged' = initialBundles, calls' = List(attempt(firstId, first), attempt(fixture._1, fixture._2)),
      accepted' = List(), lost' = Set(), event' = none,
    }
  }

  action update(r: Index, blobs: Set[int], cs: List[Attempt], order: List[int], unknown: Set[int], who: int, kind: str): bool = all {
    index' = r, staged' = blobs, calls' = cs, accepted' = order, lost' = unknown,
    event' = { index: index, staged: staged, writer: who, kind: kind },
  }
  action move(i: int, phase: str, kind: str): bool = update(index, staged,
    calls.replaceAt(i, { ...calls[i], phase: phase }), accepted, lost, i, kind)

  action read(i: int): bool = {
    val a = calls[i]
    val w = a.intent
    val old = index.heads[w.ref]
    val occupied = index.receipts.keys().contains(a.id)
    all {
      a.phase == "read",
      if (occupied) move(i, "done", if (index.receipts.get(a.id) == w) "match" else "collision")
      else if (old != w.expected or not(ff(old, w.root))) move(i, "done", "reject")
      else update(index, staged, calls.replaceAt(i, { ...a, phase: "stage", revision: index.revision }), accepted, lost, i, "read"),
    }
  }
  action stage(i: int): bool = {
    val a = calls[i]
    all {
      a.phase == "stage",
      update(index, staged.union(Set(a.intent.digest)), calls.replaceAt(i, { ...a, phase: "cas" }), accepted, lost, i, "stage"),
    }
  }
  action cas(i: int): bool = {
    val a = calls[i]
    val w = a.intent
    all {
      a.phase == "cas",
      if (a.revision != index.revision) move(i, "resolve", "casLost")
      else update({ heads: index.heads.replaceAt(w.ref, w.root),
        pointers: if (index.heads[w.ref] == w.root) index.pointers else index.pointers.replaceAt(w.ref, w.digest),
        receipts: index.receipts.put(a.id, w), revision: index.revision + 1 }, staged,
        calls.replaceAt(i, { ...a, phase: "ack" }), accepted.append(i), lost, i, "commit"),
    }
  }
  // A definite CAS rejection gets one fresh read, not another PUT. Only a
  // subsequent explicit invocation can attempt to publish again.
  action resolve(i: int): bool = {
    val a = calls[i]
    val w = a.intent
    all {
      a.phase == "resolve",
      move(i, "done", if (index.receipts.keys().contains(a.id))
        (if (index.receipts.get(a.id) == w) "match" else "collision")
        else if (index.heads[w.ref] != w.expected) "reject" else "conflict"),
    }
  }
  action ack(i: int, lose: bool): bool = {
    val a = calls[i]
    all {
      a.phase == "ack",
      update(index, staged, calls.replaceAt(i, { ...a, phase: "done" }), accepted,
        if (lose) lost.union(Set(a.id)) else lost, i, if (lose) "unknown" else "success"),
    }
  }
  action status(i: int): bool = {
    val a = calls[i]
    move(i, a.phase, if (index.receipts.keys().contains(a.id))
      (if (index.receipts.get(a.id) == a.intent) "present" else "lookupCollision") else "absent")
  }

  action step = if (event.kind != "") all {
    index' = index, staged' = staged, calls' = calls, accepted' = accepted, lost' = lost, event' = none,
  } else any {
    nondet i = writers.oneOf()
    read(i),
    nondet i = writers.oneOf()
    stage(i),
    nondet i = writers.oneOf()
    cas(i),
    nondet i = writers.oneOf()
    resolve(i),
    nondet i = writers.oneOf()
    all { Set("stage", "cas").contains(calls[i].phase), move(i, "done", "abort") },
    nondet i = writers.oneOf()
    nondet lose = Set(false, true).oneOf()
    ack(i, lose),
    nondet i = writers.oneOf()
    status(i),
    nondet i = writers.oneOf()
    all { calls[i].phase == "done", move(i, "read", "retry") },
  }

  val a = calls[event.writer]
  val w = a.intent
  val before = event.index
  val old = before.heads[w.ref]
  val occupied = before.receipts.keys().contains(a.id)
  val directlyAllowed = old == w.expected and (old == w.root or
    (old == base and Set(left, right, merge).contains(w.root)) or
    (Set(left, right).contains(old) and w.root == merge))
  val replayed = accepted.foldl(start, (acc, i) => {
    val acceptedCall = calls[i]
    val intent = acceptedCall.intent
    { heads: acc.heads.replaceAt(intent.ref, intent.root),
      pointers: if (acc.heads[intent.ref] == intent.root) acc.pointers else acc.pointers.replaceAt(intent.ref, intent.digest),
      receipts: acc.receipts.put(acceptedCall.id, intent), revision: acc.revision + 1 }
  })
  invariant exactPublicationOrder = index == replayed and index.revision == index.receipts.keys().size()
  invariant bundlesBeforePublication = index.receipts.keys().forall(id => staged.contains(index.receipts.get(id).digest)) and
    writers.forall(ref => staged.contains(index.pointers[ref]))
  invariant priorReceiptsSurvive = event.kind == "" or before.receipts.keys().forall(id =>
    index.receipts.keys().contains(id) and index.receipts.get(id) == before.receipts.get(id))
  invariant changesAreAtomic = event.kind == "" or (if (event.kind == "commit")
    not(occupied) and directlyAllowed and a.revision == before.revision and event.staged.contains(w.digest) and
    index.heads[w.ref] == w.root and index.heads[1 - w.ref] == before.heads[1 - w.ref] and
    index.pointers[w.ref] == (if (old == w.root) before.pointers[w.ref] else w.digest) and
    index.pointers[1 - w.ref] == before.pointers[1 - w.ref] and
    index.receipts == before.receipts.put(a.id, w) else index == before)
  invariant stagingIsIndependent = event.kind == "" or (if (event.kind == "stage")
    staged == event.staged.union(Set(w.digest)) else staged == event.staged)
  invariant matchesAreForExactIntent = event.kind != "match" or (occupied and before.receipts.get(a.id) == w)
  invariant collisionsCannotPublish = event.kind != "collision" or (occupied and before.receipts.get(a.id) != w)
  invariant statusReadsOnlyIndex = not(Set("present", "absent", "lookupCollision").contains(event.kind)) or
    event.kind == (if (not(occupied)) "absent" else if (before.receipts.get(a.id) == w) "present" else "lookupCollision")
  invariant lostAcknowledgementsRecoverable = lost.subseteq(index.receipts.keys())

  observation disjointConflict = event.kind == "conflict" and w.ref == other and old == w.expected and not(occupied)
  observation sameRefReject = event.kind == "reject" and w.expected == base and w.root == right and old == left
  observation globalIdCollision = event.kind == "collision" and before.receipts.get(a.id).ref != w.ref
  observation statusCollision = event.kind == "lookupCollision"
  observation exactBytesCollision = event.kind == "collision" and before.receipts.get(a.id).root == w.root and
    before.receipts.get(a.id).digest != w.digest
  observation stagedOrphan = event.kind == "abort" and not(occupied) and staged.contains(w.digest)
  observation absentInFlight = event.kind == "absent" and a.phase == "cas" and staged.contains(w.digest)
  observation recoverAfterAdvance = event.kind == "match" and lost.contains(a.id) and old == merge and w.root == left
  observation sameTipReceipt = event.kind == "commit" and old == w.root and not(occupied)
}
