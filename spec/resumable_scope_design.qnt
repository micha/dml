// Strict M1 supplement to resumable_sync_design. Two different captured streams
// share one stable piece hash. The other stream starts completely staged.
// Only the exact selected stream's durable completions can skip transmission.
// One restart and one lost piece acknowledgment; hashes/auth/storage atomicity
// are assumptions. Publication/typed closure are checked in the companion model.
module resumable_scope_design {
  pure def pieces(scope: int): Set[int] = if (scope == 1) Set(1, 2) else Set(1, 3)
  type Completion = int -> Set[int]
  type State = { selected: int, completions: Completion, known: Set[int], sends: int -> int,
    restarted: bool, lost: bool, wrongResume: bool, published: bool,
    rejectedBefore: Completion, rejectedAfter: Completion }
  var s: State
  action init = {
    nondet selected = Set(1, 2).oneOf()
    val completions = Map(1 -> (if (selected == 1) Set() else pieces(1)),
                          2 -> (if (selected == 2) Set() else pieces(2)))
    s' = { selected: selected, completions: completions, known: Set(), sends: Map(1 -> 0, 2 -> 0, 3 -> 0),
      restarted: false, lost: false, wrongResume: false, published: false,
      rejectedBefore: completions, rejectedAfter: completions }
  }
  // A new client probes only the exact stream namespace, never a global cache.
  action probe(p: int): bool = all {
    not(s.published), not(s.known.contains(p)), s.completions.get(s.selected).contains(p),
    s' = { ...s, known: s.known.union(Set(p)) }
  }
  action upload(p: int, loseAck: bool): bool = all {
    not(s.published), not(s.completions.get(s.selected).contains(p)),
    s' = { ...s, completions: s.completions.put(s.selected, s.completions.get(s.selected).union(Set(p))),
      sends: s.sends.put(p, s.sends.get(p) + 1),
      known: if (loseAck) s.known else s.known.union(Set(p)), lost: s.lost or loseAck }
  }
  action restart = all {
    not(s.published), not(s.restarted),
    s' = { ...s, restarted: true, known: Set() }
  }
  action wrongResume = all {
    not(s.published), s.restarted, not(s.wrongResume),
    s' = { ...s, wrongResume: true, rejectedBefore: s.completions, rejectedAfter: s.completions }
  }
  action publish = all {
    not(s.published), s.known == pieces(s.selected),
    s' = { ...s, published: true }
  }
  action step = any {
    nondet p = pieces(s.selected).oneOf()
    probe(p),
    nondet p = pieces(s.selected).oneOf()
    nondet loseAck = Set(false, true).oneOf()
    upload(p, loseAck),
    restart, wrongResume, publish, s' = s,
  }
  invariant scopedCompletion = Set(1, 2, 3).forall(p =>
    s.sends.get(p) == (if (s.completions.get(s.selected).contains(p)) 1 else 0))
  invariant noCrossSnapshotSkip = not(s.published) or pieces(s.selected).forall(p => s.sends.get(p) == 1)
  invariant sameCaptureNoRetransmission = Set(1, 2, 3).forall(p => 0 <= s.sends.get(p) and s.sends.get(p) <= 1)
  invariant knownWithinExactScope = s.known.subseteq(s.completions.get(s.selected))
  invariant otherScopeUnchanged = s.completions.get(3 - s.selected) == pieces(3 - s.selected)
  invariant completeBeforePublication = not(s.published) or s.completions.get(s.selected) == pieces(s.selected)
  invariant refusedResumeUnchanged = s.rejectedBefore == s.rejectedAfter
  observation oldSnapshotDoesNotCompleteNew = s.completions.get(3 - s.selected).contains(1) and
    not(s.completions.get(s.selected).contains(1)) and s.sends.get(1) == 0
  observation sharedPieceRetransferredForNewStream = s.completions.get(3 - s.selected).contains(1) and s.sends.get(1) == 1
  observation firstStreamComplete = s.selected == 1 and s.published
  observation secondStreamComplete = s.selected == 2 and s.published
  observation newProcessReusesExactCompletion = s.restarted and s.published and s.sends.get(1) == 1
  observation lostPieceAckRecovered = s.restarted and s.lost and s.published
  observation changedStreamResumeRefused = s.wrongResume and s.published
}
