// M2 S3 publication supplement. A candidate captured locally contains all old
// history bytes; this must not bypass remote checksum/size verification.
// One metadata reader, one unrelated protocol writer, three candidate frames,
// another head's frame (50), and a receipt-only historical manifest (99).
// Optional missing/corrupt protected content before preflight. GET/HEAD checksums
// are trusted full-object SHA-256. Protocol writers never delete/overwrite
// completed frames; out-of-protocol deletion after HEAD is outside this model,
// just as for M1. Strong native complete-closure validation is assumed.
module incremental_s3_design {
  pure val old = Set(1, 10)
  pure val candidate = Set(1, 2, 10)
  pure val protected = old.union(Set(50, 99))
  type State = { phase: str, remote: Set[int], bad: Set[int], checked: Set[int],
    sent: Set[int], revision: int, capturedRevision: int, other: int,
    conflict: bool, damaged: bool, published: bool, receipt: bool, lost: bool,
    acknowledged: bool, beforeRevision: int, beforeOther: int, beforeReceipt: bool }
  var s: State
  action init = s' = { phase: "preflight", remote: protected, bad: Set(), checked: Set(),
    sent: Set(), revision: 0, capturedRevision: 0, other: 7, conflict: false,
    damaged: false, published: false, receipt: false, lost: false,
    acknowledged: false, beforeRevision: 0, beforeOther: 7, beforeReceipt: false }
  action preflight(p: int): bool = all {
    s.phase == "preflight", not(s.checked.contains(p)),
    s' = if (s.remote.contains(p) and not(s.bad.contains(p)))
      { ...s, checked: s.checked.union(Set(p)),
        phase: if (s.checked.union(Set(p)) == protected) "upload" else "preflight" }
      else { ...s, phase: "done" }
  }
  action upload = all {
    s.phase == "upload", s.checked == protected,
    // Shared bodies need not be uploaded or downloaded for local validation.
    s' = { ...s, phase: "validate", remote: s.remote.union(Set(2)), sent: Set(2) }
  }
  action damage(p: int, corrupt: bool): bool = all {
    s.phase == "preflight", s.checked == Set(), not(s.damaged),
    s' = { ...s, damaged: true,
      remote: if (corrupt) s.remote else s.remote.exclude(Set(p)),
      bad: if (corrupt) s.bad.union(Set(p)) else s.bad }
  }
  action checksum(p: int): bool = all {
    s.phase == "validate", not(s.checked.contains(p)),
    s' = if (s.remote.contains(p) and not(s.bad.contains(p)))
      { ...s, checked: s.checked.union(Set(p)) } else { ...s, phase: "done" }
  }
  action writer = all {
    s.phase != "done", not(s.conflict),
    s' = { ...s, conflict: true, revision: s.revision + 1, other: 8 }
  }
  action publish = all {
    s.phase == "validate", candidate.union(protected).subseteq(s.checked),
    s' = { ...s, phase: "done", beforeRevision: s.revision,
      beforeOther: s.other, beforeReceipt: s.receipt,
      published: s.revision == s.capturedRevision,
      receipt: s.revision == s.capturedRevision,
      revision: if (s.revision == s.capturedRevision) s.revision + 1 else s.revision }
  }
  action loseAck = all {
    s.phase == "done", s.published, not(s.lost), s' = { ...s, lost: true }
  }
  action lookup = all {
    s.phase == "done", s.receipt, not(s.acknowledged),
    s' = { ...s, acknowledged: true }
  }
  action step = any {
    nondet p = protected.oneOf()
    preflight(p),
    upload,
    nondet p = protected.oneOf()
    nondet corrupt = Set(false, true).oneOf()
    damage(p, corrupt),
    nondet p = candidate.oneOf()
    checksum(p),
    writer, publish, loseAck, lookup, s' = s,
  }
  invariant allRemoteChecked = not(s.published) or
    (candidate.union(protected).subseteq(s.checked) and candidate.union(protected).subseteq(s.remote) and s.bad == Set())
  invariant independentOldRemoteCheck = s.sent == Set() or protected.subseteq(s.checked)
  invariant noStagingRepair = not(s.damaged) or (s.sent == Set() and not(s.published))
  invariant noHiddenOldBodies = s.sent.subseteq(Set(2))
  invariant singleExactCAS = not(s.published) or
    (s.beforeRevision == s.capturedRevision and s.revision == s.beforeRevision + 1)
  invariant unrelatedWriterPreserved = s.other == (if (s.conflict) 8 else 7)
  invariant receiptAtomic = s.receipt == s.published and (not(s.acknowledged) or s.published)
  observation sharedOldBytesNoTransfer = s.published and s.sent == Set(2)
  observation missingOldRejected = s.phase == "done" and not(s.remote.contains(1)) and s.sent == Set() and not(s.published)
  observation corruptOldRejected = s.phase == "done" and s.bad.contains(1) and s.sent == Set() and not(s.published)
  observation otherHeadMissingRejected = s.phase == "done" and not(s.remote.contains(50)) and s.sent == Set() and not(s.published)
  observation historicalManifestMissingRejected = s.phase == "done" and not(s.remote.contains(99)) and s.sent == Set() and not(s.published)
  observation unrelatedCASLost = s.phase == "done" and s.conflict and candidate.subseteq(s.checked) and not(s.published)
  observation historicalAck = s.lost and s.acknowledged
}
