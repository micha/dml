// M26 finite design recheck: one retained root, one candidate piece, one rival
// metadata writer, one immutable PUT and one metadata CAS. Strong immutable
// checksum/ETag semantics and native all-parent closure validation are assumed.
// Staging writes affect session uncertainty, not saved publication-attempt state.
// No crash persistence, arbitrary deletion, unbounded concurrency or liveness claim.
module cas_publication_design {
  var phase: int
  var oldGood: bool
  var rival: bool
  var checked: bool
  var staged: bool
  var wireAttempt: bool
  var publicationAttempt: bool
  var pending: int // 0 none, 1 immutable PUT, 2 metadata CAS
  var uncertain: bool
  var accepted: bool
  var publicationEtag: int
  var ack: bool
  action init = {
    nondet good = Set(false, true).oneOf()
    nondet changed = Set(false, true).oneOf()
    all { phase' = 0, oldGood' = good, rival' = changed, checked' = false,
      staged' = false, wireAttempt' = false, publicationAttempt' = false,
      pending' = 0, uncertain' = false, accepted' = false,
      publicationEtag' = 0, ack' = false }
  }
  action advance(p: int, c: bool, s: bool, w: bool, a: bool, io: int,
      u: bool, ok: bool, etag: int, acknowledged: bool): bool = all {
    phase' = p, oldGood' = oldGood, rival' = rival, checked' = c,
    staged' = s, wireAttempt' = w, publicationAttempt' = a, pending' = io,
    uncertain' = u, accepted' = ok, publicationEtag' = etag, ack' = acknowledged }
  action step = any {
    all { phase == 0, advance(if (oldGood) 1 else 6, oldGood, false,
      false, false, 0, false, false, 0, false) },
    // Missing immutable piece: actual first-write attempt after complete preflight.
    all { phase == 1, advance(2, checked, false, true, false, 1, false, false, 0, false) },
    all { phase == 2, advance(3, checked, true, wireAttempt, false, 0, false, false, 0, false) },
    all { phase == 2, advance(6, checked, false, wireAttempt, false, 0, true, false, 0, false) },
    // A clean budget pause after staging does not manufacture publication ACK.
    all { Set(1,3).contains(phase), advance(6, checked, staged, wireAttempt,
      false, 0, false, false, 0, false) },
    // Already-present shared piece takes no PUT.
    all { phase == 1, advance(3, checked, false, false, false, 0, false, false, 0, false) },
    all { phase == 3, advance(4, checked, staged, true, true, 2, false, false, 1, false) },
    all { phase == 4, advance(6, checked, staged, wireAttempt, publicationAttempt,
      0, false, not(rival), publicationEtag, false) },
    all { phase == 4, advance(6, checked, staged, wireAttempt, publicationAttempt,
      0, true, false, publicationEtag, false) },
    all { phase == 6, advance(7, checked, staged, wireAttempt, publicationAttempt,
      0, uncertain, accepted, publicationEtag, accepted and not(uncertain)) },
    all { phase == 6, advance(7, checked, staged, wireAttempt, publicationAttempt,
      0, wireAttempt, accepted, publicationEtag, false) },
    all { phase == 7, advance(7, checked, staged, wireAttempt, publicationAttempt,
      pending, uncertain, accepted, publicationEtag, ack) }
  }
  action badRepair = any { step, all { phase == 0, not(oldGood),
    advance(2, false, true, true, false, 1, false, false, 0, false) } }
  action badRefresh = any { step, all { phase == 3, rival,
    advance(4, checked, staged, true, true, 2, false, false, 2, false) } }
  action badStageAck = any { step, all { phase == 6, not(publicationAttempt), wireAttempt,
    advance(7, checked, staged, wireAttempt, false, 0, uncertain, false, 0, true) } }
  val safety = all {
    not(staged) or (checked and oldGood),
    not(publicationAttempt) or (checked and oldGood),
    publicationEtag == 0 or publicationEtag == 1,
    not(ack) or (phase == 7 and publicationAttempt and accepted and not(uncertain)),
    not(uncertain) or (wireAttempt and not(ack))
  }
}
