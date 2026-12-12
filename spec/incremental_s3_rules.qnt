module incremental_s3_rules {
  type Attempt = { mode: str, setup: str, status: str, root: str, head: str,
    changedReceipt: bool, initialReceipt: bool, racerReceipt: bool, other: bool, originalOther: bool,
    metadataChanged: bool, sharedUnchanged: bool, puts: int, metadataPuts: int,
    piecePutBytes: int, pieceGetBytes: int, manifestPutBytes: int, manifestGetBytes: int, oldManifestGetBytes: int,
    heads: int, preflightHeads: int, preflightDuplicates: int,
    oldFrames: int, newFrames: int, nestedStatus: str, lookupStatus: str, lookupPayload: int,
    tracking: str, nativeUnchanged: bool,
    candidateRows: List[str], oldRows: List[str], candidateBatches: List[int], oldBatches: List[int],
    candidateProbes: List[str], oldProbes: List[str], publishScalarPieces: int, publishPayloadBytes: int,
    injected: bool, injectedDigest: str, cachedRows: List[str], damagedUnchanged: bool,
    postInjectionPuts: int, postInjectionPayloadBytes: int }
  type Observation = { attempts: List[Attempt] }
  pure val modes = List("changed-shared", "same-tip", "missing-old", "corrupt-old", "missing-other-head", "missing-historical-manifest", "stale",
    "wrong-head-hash", "missing-head-checksum", "wrong-head-size", "metadata-race", "lost-ack",
    "fetch-missing-source", "fetch-corrupt-source",
    "publish-candidate-missing", "publish-candidate-corrupt", "publish-candidate-wrong-size", "publish-candidate-missing-checksum",
    "publish-old-missing", "publish-old-corrupt", "publish-old-wrong-size", "publish-old-missing-checksum")
  pure val candidateFaults = Set("publish-candidate-missing", "publish-candidate-corrupt", "publish-candidate-wrong-size", "publish-candidate-missing-checksum")
  pure val oldFaults = Set("publish-old-missing", "publish-old-corrupt", "publish-old-wrong-size", "publish-old-missing-checksum")
  pure val failures = Set("missing-old", "corrupt-old", "missing-other-head", "missing-historical-manifest", "stale", "wrong-head-hash", "missing-head-checksum", "wrong-head-size", "fetch-missing-source", "fetch-corrupt-source")
  pure def verdict(a: Attempt): str = {
    val late = candidateFaults.contains(a.mode) or oldFaults.contains(a.mode)
    val early = failures.contains(a.mode)
    val rejected = early or late
    val race = a.mode == "metadata-race"
    val lost = a.mode == "lost-ack"
    val same = a.mode == "same-tip"
    val fetching = Set("fetch-missing-source", "fetch-corrupt-source").contains(a.mode)
    val status = if (a.mode == "stale") "invalid_state" else if (rejected) "integrity_error"
      else if (race) "conflict" else if (lost) "outcome_unknown" else "ok"
    val accepted = not(rejected or race or lost)
    if (not(modes.indices().exists(i => modes[i] == a.mode))) "unknown-case"
    else if (a.setup != "ok" or a.oldFrames != 5 or a.newFrames != (if (same or fetching) 5 else 15) or
             a.oldRows.length() != a.oldFrames or a.candidateRows.length() != a.newFrames) "fixture"
    else if (a.status != status or a.root != (if (accepted) (if (same) "base" else "merge") else "")) "outcome"
    else if (a.head != (if (a.mode == "missing-historical-manifest") "merge" else if (rejected or race or same) "base" else "merge")) "head"
    else if (not(a.initialReceipt) or a.changedReceipt != not(rejected or race) or a.racerReceipt != race) "receipt"
    else if (not(a.originalOther) or a.other != race or a.nestedStatus != (if (race) "ok" else "")) "unrelated-writer"
    else if (a.metadataChanged != not(rejected)) "metadata-atomicity"
    else if (not(a.sharedUnchanged)) "old-history-repaired"
    else if (a.puts != (if (early) 0 else if (late) 11 else if (same) 1 else if (race) 13 else 12)) "unexpected-write-or-retry"
    else if (a.metadataPuts != (if (rejected) 0 else if (race) 2 else 1)) "metadata-cas-retry"
    // Golden packed lengths: base closure 340 frame bytes; two new literal
    // histories add 712 frame bytes. GET includes all independent PUT readbacks.
    else if (a.piecePutBytes != (if (early or same) 0 else 712) or
             a.pieceGetBytes != (if (early or same) 0 else 712)) "hidden-or-retransferred-body"
    else if ((a.manifestPutBytes > 0) != not(early or same)) "manifest-upload"
    else if (if (fetching) a.oldManifestGetBytes <= 0 or a.manifestGetBytes != a.oldManifestGetBytes
             else a.oldManifestGetBytes != 0 or a.manifestGetBytes != a.manifestPutBytes) "warm-control-cache"
    else if (a.preflightDuplicates != 0) "repeated-protected-head"
    else if (not(early) and a.preflightHeads != (if (race) 12 else 6)) "protected-scan"
    else if ((a.heads > 0) != (a.mode != "stale")) "checksum-preflight"
    else if (a.publishScalarPieces != 0) "scalar-final-piece-probe"
    else if (a.candidateBatches != (if (early) List() else if (same) List(3, 2) else List(3, 3, 3, 3, 3)) or
             a.oldBatches != (if (early or same or candidateFaults.contains(a.mode)) List() else List(3, 2))) "final-batch-bound"
    else if (a.candidateProbes != (if (early) List() else a.candidateRows) or
             a.oldProbes != (if (early or same or candidateFaults.contains(a.mode)) List() else a.oldRows)) "final-piece-membership-order"
    else if (a.publishPayloadBytes != 0) "warm-publish-payload"
    else if (a.injected != late or a.cachedRows != (if (late) a.candidateRows else List()) or
             a.injectedDigest != (if (candidateFaults.contains(a.mode)) a.candidateRows[14]
                                  else if (oldFaults.contains(a.mode)) a.oldRows[4] else "")) "late-fault-fixture"
    else if (not(a.damagedUnchanged) or a.postInjectionPuts != 0 or a.postInjectionPayloadBytes != 0) "late-fault-repaired"
    else if (a.lookupStatus != (if (lost) "ok" else "") or a.lookupPayload != 0) "historical-lookup"
    else if (not(a.nativeUnchanged) or a.tracking != (if (fetching) "not_found" else "unobserved")) "native-fetch-atomicity"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != modes.length()) List("missing-cases")
    else range(0, modes.length()).foldl(List(), (out, i) => out.append(
      if (o.attempts[i].mode != modes[i]) "wrong-request" else verdict(o.attempts[i])))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == modes.length()
  pure val controlsPass = {
    val rejected: Attempt = { mode: "missing-old", setup: "ok", status: "integrity_error", root: "", head: "base",
      changedReceipt: false, initialReceipt: true, racerReceipt: false, other: false, originalOther: true, metadataChanged: false,
      sharedUnchanged: true, puts: 0, metadataPuts: 0, piecePutBytes: 0, pieceGetBytes: 0, manifestPutBytes: 0,
      manifestGetBytes: 0, oldManifestGetBytes: 0, heads: 2, preflightHeads: 2, preflightDuplicates: 0,
      oldFrames: 5, newFrames: 15, nestedStatus: "", lookupStatus: "", lookupPayload: 0,
      tracking: "unobserved", nativeUnchanged: true,
      candidateRows: List("a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o"),
      oldRows: List("a", "b", "c", "d", "e"), candidateBatches: List(), oldBatches: List(),
      candidateProbes: List(), oldProbes: List(), publishScalarPieces: 0, publishPayloadBytes: 0,
      injected: false, injectedDigest: "", cachedRows: List(), damagedUnchanged: true,
      postInjectionPuts: 0, postInjectionPayloadBytes: 0 }
    val published: Attempt = { ...rejected, mode: "changed-shared", status: "ok", root: "merge", head: "merge",
      changedReceipt: true, metadataChanged: true, puts: 12, metadataPuts: 1, piecePutBytes: 712, pieceGetBytes: 712,
      manifestPutBytes: 100, manifestGetBytes: 100, preflightHeads: 6,
      candidateBatches: List(3, 3, 3, 3, 3), oldBatches: List(3, 2),
      candidateProbes: rejected.candidateRows, oldProbes: rejected.oldRows }
    val late: Attempt = { ...published, mode: "publish-old-missing", status: "integrity_error", root: "", head: "base",
      changedReceipt: false, metadataChanged: false, puts: 11, metadataPuts: 0,
      injected: true, injectedDigest: "e", cachedRows: rejected.candidateRows }
    val candidateLate: Attempt = { ...late, mode: "publish-candidate-corrupt", sharedUnchanged: true,
      oldBatches: List(), oldProbes: List(), injectedDigest: "o" }
    all {
      verdictAccepted(verdict(rejected)),
      verdictAccepted(verdict(published)),
      verdictAccepted(verdict(late)),
      verdictAccepted(verdict(candidateLate)),
      not(verdictAccepted(verdict({ ...published, publishScalarPieces: 1 }))),
      not(verdictAccepted(verdict({ ...published, candidateBatches: List(15) }))),
      not(verdictAccepted(verdict({ ...published, oldBatches: List(5) }))),
      not(verdictAccepted(verdict({ ...published, candidateProbes: List() }))),
      not(verdictAccepted(verdict({ ...published, oldProbes: List() }))),
      not(verdictAccepted(verdict({ ...published, publishPayloadBytes: 1 }))),
      not(verdictAccepted(verdict({ ...late, metadataPuts: 1 }))),
      not(verdictAccepted(verdict({ ...late, postInjectionPuts: 1 }))),
      not(verdictAccepted(verdict({ ...late, postInjectionPayloadBytes: 1 }))),
      not(verdictAccepted(verdict({ ...late, damagedUnchanged: false }))),
      not(verdictAccepted(verdict({ ...late, cachedRows: List() }))),
      not(verdictAccepted(verdict({ ...candidateLate, injected: false }))),
      not(verdictAccepted(verdict({ ...rejected, puts: 1 }))),
      not(verdictAccepted(verdict({ ...rejected, sharedUnchanged: false }))),
      not(verdictAccepted(verdict({ ...rejected, changedReceipt: true }))),
      not(verdictAccepted(verdict({ ...rejected, pieceGetBytes: 72 }))),
    }
  }
}
