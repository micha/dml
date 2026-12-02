// Bounded ordering design, not a storage format or an SSH implementation.
module guarded_push_receipt_design {
  // Two callers, two heads, two possible receipt IDs, and a fixed DAG.
  // The winner's selected bundle is retained by its caller independently of
  // the source ref and object lifetime. Bundle numbers stand for exact byte
  // strings, including an alternative valid ordering of the same closure.
  // Authenticated framing, collision-resistant digesting, and trusted intact
  // receiver storage are assumed. Transactions serialize; frame I/O never
  // holds a write transaction. This model checks safety, not delivery fairness.
  pure val absent = 0
  pure val base = 1
  pure val left = 2
  pure val right = 3
  pure val merge = 4 // Ordered parents [left, right].
  pure val unrelated = 5
  pure val parents = Map(absent -> Set(), base -> Set(), left -> Set(base),
    right -> Set(base), merge -> Set(left, right), unrelated -> Set())
  pure def ancestry(root: int): Set[int] = {
    val direct = parents.get(root)
    direct.fold(direct, (acc, p) => acc.union(parents.get(p)))
  }
  pure def closure(root: int): Set[int] = if (root == absent) Set() else {
    val commits = ancestry(root).union(Set(root))
    commits.union(commits.map(c => c + 10))
  }

  type Intent = { profile: str, head: int, expected: int, root: int, bytes: int }
  type Attempt = { key: int, intent: Intent, phase: str }
  type Repo = { heads: List[int], objects: Set[int], receipts: int -> Intent }
  type Event = { before: Repo, attempt: Attempt, stage: str, fault: bool, outcome: str }
  pure val bare = 0
  pure val firstKey = 1
  pure val secondKey = 2
  pure val primary = 0
  pure val other = 1
  pure val push = "guarded-dmlb-v1"
  pure val initial: Repo = { heads: List(absent, absent), objects: Set(), receipts: Map() }
  pure val first: Intent = { profile: push, head: primary, expected: base, root: left, bytes: 1 }
  pure def attempt(key: int, intent: Intent): Attempt = { key: key, intent: intent, phase: "selected" }
  pure val blank: Event = { before: initial, attempt: attempt(bare, first), stage: "", fault: false, outcome: "" }
  pure def reachable(heads: List[int]): Set[int] = closure(heads[primary]).union(closure(heads[other]))

  var repo: Repo
  var callers: List[Attempt]
  var sourceCollected: bool
  var dropped: Set[int]
  var event: Event

  action init = {
    // Cover exact replay, collisions along each operand, competing distinct
    // keys, unavailable bytes, and a fresh one-shot legacy push. Initial
    // state and both callers' inputs stay finite across arbitrarily many retries.
    nondet fixture = Set(
      (base, attempt(firstKey, first), attempt(firstKey, first)),
      (base, attempt(firstKey, first), attempt(firstKey, { ...first, head: other })),
      (base, attempt(firstKey, first), attempt(firstKey, { ...first, expected: left })),
      (base, attempt(firstKey, first), attempt(firstKey, { ...first, root: right })),
      (base, attempt(firstKey, first), attempt(firstKey, { ...first, bytes: 2 })),
      (base, attempt(firstKey, first), attempt(firstKey, { ...first, profile: "unsupported" })),
      (base, attempt(firstKey, first), attempt(firstKey, { ...first, bytes: 0 })),
      (base, attempt(firstKey, first), attempt(secondKey, { ...first, root: right })),
      (base, attempt(bare, first), attempt(firstKey, first)),
      (right, attempt(firstKey, { ...first, expected: right, root: merge }), attempt(bare, first)),
      (right, attempt(firstKey, { ...first, expected: right }), attempt(bare, first)),
      (left, attempt(firstKey, { ...first, expected: left }), attempt(bare, first)),
      (absent, attempt(firstKey, { ...first, expected: absent }), attempt(secondKey, first))
    ).oneOf()
    val tips = List(fixture._1, fixture._1)
    all {
      repo' = { ...initial, heads: tips, objects: reachable(tips) },
      callers' = List(fixture._2, fixture._3), sourceCollected' = false,
      dropped' = Set(), event' = blank,
    }
  }

  action update(r: Repo, cs: List[Attempt], collected: bool, ds: Set[int], ev: Event): bool = all {
    repo' = r, callers' = cs, sourceCollected' = collected, dropped' = ds, event' = ev,
  }
  action advance(i: int, phase: str, nextPhase: str): bool = {
    val a = callers[i]
    all {
      a.phase == phase,
      update(repo, callers.replaceAt(i, { ...a, phase: nextPhase }), sourceCollected, dropped, blank),
    }
  }
  action abort(i: int): bool = {
    val a = callers[i]
    all {
      Set("partial", "body").contains(a.phase),
      update(repo, callers.replaceAt(i, { ...a, phase: "done" }), sourceCollected, dropped,
        { before: repo, attempt: a, stage: "input", fault: false, outcome: "abort" }),
    }
  }
  // The body phase alone is insufficient. Receive runs only once the other
  // end has sent the complete frame and closed input without trailing data.
  action receive(i: int, fault: bool): bool = {
    val a = callers[i]
    val w = a.intent
    val old = repo.heads[w.head]
    val have = repo.receipts.keys().contains(a.key)
    val ff = old == absent or old == w.root or ancestry(w.root).contains(old)
    val outcome = if (w.profile != push or w.bytes == 0) "reject"
      else if (have) (if (repo.receipts.get(a.key) == w) "retry" else "collision")
      else if (old != w.expected or not(ff)) "reject"
      else if (old == w.root and a.key == bare) "same"
      else if (fault) "reject"
      else "commit"
    val recorded = if (a.key == bare) repo.receipts else repo.receipts.put(a.key, w)
    val published = if (outcome == "commit") {
      ...repo, heads: repo.heads.replaceAt(w.head, w.root),
      objects: repo.objects.union(closure(w.root)), receipts: recorded
    } else repo
    val success = Set("retry", "same", "commit").contains(outcome)
    all {
      a.phase == "ready",
      update(published, callers.replaceAt(i, { ...a, phase: if (success) "reply-ok" else "reply-error" }),
        sourceCollected, dropped, { before: repo, attempt: a, stage: "receive", fault: fault, outcome: outcome }),
    }
  }
  action finish(i: int, lose: bool): bool = {
    val a = callers[i]
    all {
      Set("reply-ok", "reply-error").contains(a.phase),
      update(repo, callers.replaceAt(i, { ...a, phase: "done" }), sourceCollected,
        if (lose and a.phase == "reply-ok" and a.key != bare) dropped.union(Set(a.key)) else dropped,
        { before: repo, attempt: a, stage: "reply", fault: false, outcome: if (lose) "unknown" else a.phase }),
    }
  }
  action step = if (event.stage != "") update(repo, callers, sourceCollected, dropped, blank) else any {
    nondet i = Set(0, 1).oneOf()
    advance(i, "selected", "partial"),
    nondet i = Set(0, 1).oneOf()
    advance(i, "partial", "body"),
    nondet i = Set(0, 1).oneOf()
    advance(i, "body", "ready"),
    nondet i = Set(0, 1).oneOf()
    abort(i),
    nondet i = Set(0, 1).oneOf()
    nondet fault = Set(false, true).oneOf()
    receive(i, fault),
    nondet i = Set(0, 1).oneOf()
    nondet lose = Set(false, true).oneOf()
    finish(i, lose),
    nondet i = Set(0, 1).oneOf()
    advance(i, "done", "selected"),
    all { not(sourceCollected), update(repo, callers, true, dropped, blank) },
    // An independent local writer can replace a head outside the push API;
    // this and receiver GC can happen before, during, or after frame I/O.
    update({ ...repo, heads: repo.heads.replaceAt(primary, unrelated),
      objects: repo.objects.union(closure(unrelated)) }, callers, sourceCollected, dropped, blank),
    update({ ...repo, objects: reachable(repo.heads) }, callers, sourceCollected, dropped,
      { ...blank, before: repo, stage: "collect" }),
  }

  val before = event.before
  val request = event.attempt
  val wanted = request.intent
  val old = before.heads[wanted.head]
  val occupied = before.receipts.keys().contains(request.key)
  val matched = occupied and before.receipts.get(request.key) == wanted
  val receiving = event.stage == "receive"
  // Independent decision oracle: list the admissible head transitions, not
  // the implementation's parent traversal or state update.
  val directlyAllowed = old == wanted.expected and (
    old == absent or old == wanted.root or
    (old == base and Set(left, right, merge).contains(wanted.root)) or
    (Set(left, right).contains(old) and wanted.root == merge))
  val validBody = wanted.profile == push and wanted.bytes != 0
  val canWrite = directlyAllowed and not(occupied) and validBody and not(event.fault)
  invariant exactDecision = not(receiving) or event.outcome == (
    if (not(validBody)) "reject"
    else if (matched) "retry"
    else if (occupied) "collision"
    else if (directlyAllowed and request.key == bare and old == wanted.root) "same"
    else if (canWrite) "commit"
    else "reject")
  invariant atomicFirst = not(receiving and event.outcome == "commit") or (
    repo.heads[wanted.head] == wanted.root and repo.heads[1 - wanted.head] == before.heads[1 - wanted.head] and
    repo.objects == before.objects.union(closure(wanted.root)) and
    repo.receipts == (if (request.key == bare) before.receipts else before.receipts.put(request.key, wanted)))
  invariant noWrites = not(Set("input", "reply", "receive").contains(event.stage)) or
    event.outcome == "commit" or repo == before
  invariant retainedReceiptDoesNotPin = event.stage != "collect" or (
    repo.receipts == before.receipts and repo.heads == before.heads and repo.objects == reachable(before.heads))
  invariant onlyLiveHeadsRootObjects = reachable(repo.heads).subseteq(repo.objects)
  invariant failuresCannotLookCommitted = dropped.subseteq(repo.receipts.keys())
  invariant acceptedIntentsRemainImmutable = repo.receipts.keys().forall(k =>
    Set(0, 1).exists(i => callers[i].key == k and callers[i].intent == repo.receipts.get(k)))

  observation firstPublish = receiving and event.outcome == "commit" and request.key != bare and old != wanted.root
  observation sameTipWithReceipt = receiving and event.outcome == "commit" and old == wanted.root and request.key != bare
  observation firstFromAbsence = firstPublish and old == absent
  observation allParentsCount = firstPublish and old == right and wanted.root == merge
  observation nonFastForward = receiving and validBody and not(occupied) and not(event.fault) and
    old == right and wanted.expected == right and wanted.root == left and event.outcome == "reject"
  observation partialAbort = event.stage == "input" and request.phase == "partial" and not(occupied)
  observation completeBodyWithoutEOF = event.stage == "input" and request.phase == "body" and not(occupied)
  observation invalidBundle = receiving and directlyAllowed and wanted.bytes == 0 and not(occupied)
  observation abortAtomicWrite = receiving and validBody and directlyAllowed and not(occupied) and event.fault and
    request.key != bare and event.outcome == "reject"
  observation abortSameTipReceiptWrite = abortAtomicWrite and old == wanted.root
  observation lostReply = event.stage == "reply" and event.outcome == "unknown" and
    request.phase == "reply-ok" and occupied
  observation retryAfterBothCollections = receiving and event.outcome == "retry" and dropped.contains(request.key) and
    sourceCollected and old == unrelated and not(before.objects.contains(wanted.root))
  observation noRetroactiveLegacyReceipt = receiving and validBody and request.key != bare and not(occupied) and
    old == wanted.root and wanted.expected == base and event.outcome == "reject"
  observation collisionEvenIfGuardMatches = receiving and directlyAllowed and event.outcome == "collision"
  observation competingSameKeyReadyAtCommit = firstPublish and Set(0, 1).exists(i =>
    callers[i].phase == "ready" and callers[i].key == request.key and callers[i].intent != wanted)
  observation sameCommitOtherExactBytesCollision = receiving and event.outcome == "collision" and
    before.receipts.get(request.key) == { ...wanted, bytes: 1 } and wanted.bytes == 2
  observation competingNewKeyFailsCAS = receiving and not(event.fault) and request.key == secondKey and not(occupied) and
    before.receipts.keys().contains(firstKey) and old == left and wanted.root == right and event.outcome == "reject"
}
