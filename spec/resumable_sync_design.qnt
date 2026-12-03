// Finite safety design: one selected two-parent root, three immutable pieces,
// one restarted client, one competing writer and two receiver namespaces.
// Hash verification, canonical typed records, LMDB transactions and authenticated
// identity are abstract assumptions. Staging is external to the live repository.
// No fairness/liveness, byte parsing, fault allocator or resource bound proof.
module resumable_sync_design {
  pure val closure = Set(1, 2, 3, 10, 20, 30)
  pure val original = Set(1, 10)
  pure val pieces = Set(1, 2, 3)
  type Repo = { head: int, tracking: int, objects: Set[int], receipt: bool, unrelated: int }
  type Stage = { verified: Set[int], repo: Repo }
  type State = { mode: str, phase: str, verified: Set[int], sends: int -> int,
    rejectedBefore: Stage, rejectedAfter: Stage,
    restarted: bool, badResume: bool, corruptRejected: bool, moved: bool,
    writer: bool, oldIntact: bool, published: bool, lost: bool, acknowledged: bool,
    before: Repo, after: Repo, repo: Repo }
  var s: State
  action init = {
    nondet mode = Set("push", "fetch").oneOf()
    val repo = { head: 1, tracking: 1, objects: original, receipt: false, unrelated: 7 }
    val stage = { verified: Set(), repo: repo }
    s' = { mode: mode, phase: "copy", verified: Set(), sends: Map(1 -> 0, 2 -> 0, 3 -> 0),
      rejectedBefore: stage, rejectedAfter: stage, restarted: false,
      badResume: false, corruptRejected: false, moved: false, writer: false,
      oldIntact: true, published: false, lost: false, acknowledged: false,
      before: repo, after: repo, repo: repo }
  }
  action piece(p: int): bool = all {
    s.phase == "copy", not(s.verified.contains(p)),
    s' = { ...s, verified: s.verified.union(Set(p)), sends: s.sends.put(p, s.sends.get(p) + 1) }
  }
  action corruptPiece = all {
    s.phase == "copy", not(s.corruptRejected),
    s' = { ...s, corruptRejected: true,
      rejectedBefore: { verified: s.verified, repo: s.repo },
      rejectedAfter: { verified: s.verified, repo: s.repo } }
  }
  action restart = all {
    s.phase == "copy", not(s.restarted),
    s' = { ...s, restarted: true }
  }
  action wrongIntent = all {
    s.phase == "copy", s.restarted, not(s.badResume),
    s' = { ...s, badResume: true,
      rejectedBefore: { verified: s.verified, repo: s.repo },
      rejectedAfter: { verified: s.verified, repo: s.repo } }
  }
  action sourceMovesAndCollects = all {
    not(s.moved), s' = { ...s, moved: true }
  }
  action concurrentWriter = all {
    not(s.writer),
    s' = { ...s, writer: true, repo: if (s.mode == "push")
      { ...s.repo, head: 4, objects: original.union(Set(4, 40)) }
      else { ...s.repo, tracking: 4, objects: original.union(Set(4, 40)) } }
  }
  action damageOld = all {
    s.phase == "copy", s.oldIntact,
    s' = { ...s, oldIntact: false }
  }
  action finalize = {
    val tip = if (s.mode == "push") s.repo.head else s.repo.tracking
    val accept = s.verified == pieces and tip == 1 and s.oldIntact
    val updated = if (s.mode == "push") { ...s.repo, head: 3, objects: closure, receipt: true }
      else { ...s.repo, tracking: 3, objects: closure }
    all {
      s.phase == "copy",
      s' = { ...s, phase: "finished", before: s.repo, published: accept,
        after: if (accept) updated else s.repo, repo: if (accept) updated else s.repo }
    }
  }
  action loseReply = all {
    s.phase == "finished", not(s.lost), s' = { ...s, lost: true }
  }
  action lookupReceipt = all {
    s.phase == "finished", s.repo.receipt, not(s.acknowledged),
    s' = { ...s, acknowledged: true }
  }
  action step = any {
    nondet p = pieces.oneOf()
    piece(p), corruptPiece, restart, wrongIntent, sourceMovesAndCollects,
    concurrentWriter, damageOld, finalize, loseReply, lookupReceipt, s' = s,
  }
  invariant externalStage = s.phase != "copy" or s.repo.objects ==
    (if (s.writer) original.union(Set(4, 40)) else original)
  invariant verifiedOnlyOnce = pieces.forall(p =>
    s.sends.get(p) == (if (s.verified.contains(p)) 1 else 0))
  invariant rejectionPreservesStage = s.rejectedBefore == s.rejectedAfter
  invariant completeBeforePublish = not(s.published) or s.verified == pieces
  invariant exactGuard = s.phase != "finished" or s.published ==
    (s.verified == pieces and s.oldIntact and
      (if (s.mode == "push") s.before.head == 1 else s.before.tracking == 1))
  invariant atomicReject = s.phase != "finished" or s.published or s.after == s.before
  invariant completeClosure = not(s.published) or s.after.objects == closure
  invariant namespaceIsolation = if (s.mode == "fetch") s.repo.head == 1 else s.repo.tracking == 1
  invariant historicalReceipt = all {
    s.repo.receipt == (s.mode == "push" and s.published),
    not(s.acknowledged) or s.published,
    s.repo.unrelated == 7,
  }
  observation resumed = s.restarted and s.published and s.verified == pieces
  observation refusedChangedIntent = s.badResume and s.published
  observation corruptThenRecovered = s.corruptRejected and s.published
  observation capturedBeforeSourceMove = s.moved and s.published
  observation noEarlyPublication = s.phase == "finished" and s.verified != pieces and not(s.published)
  observation staleRejected = s.phase == "finished" and s.before.head == 4 and not(s.published)
  observation damagedClosureRejected = s.phase == "finished" and not(s.oldIntact) and not(s.published)
  observation trackingOnly = s.mode == "fetch" and s.published and s.repo.head == 1
  observation lostAckAfterGC = s.acknowledged and s.lost and s.writer and not(s.repo.objects.contains(3))
}
