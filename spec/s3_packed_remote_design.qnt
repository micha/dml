// M00 PREIMPLEMENTATION DESIGN; not a model of the shipped per-record engine.
// Finite bounds: two writers, one operation each; A has at most two explicitly
// requested CAS attempts and one payload-free lookup. One online repack, reader,
// metadata-only administrator update, and GC inspection/collection. Four records:
// shared dependency 0, base commit 1, FF merge 2 with parents 1 AND 3, and
// divergent commit 3. Four pack keys: base {0,1}, A/FF delta {3,2}, divergent
// delta {3}, and one self-contained repack output.
// Initial tag is absent or already exists. B chooses FF, guarded force, tag
// create, or a deliberately invalid ordinary non-FF put. Every actor can
// interleave between capture, immutable upload, and conditional publication.
//
// Assumptions: atomic metadata CAS, strong non-reused ETags (revision), trusted
// immutable content-addressed packs, collision-resistant semantic intent IDs,
// correct index/record validation and the fixed all-parent dependency relation.
// Quiescence excludes writers, repackers and readers throughout GC deletion;
// an unexpected metadata-only admin update remains possible and must abort GC.
// GC inspection may precede quiescence, so its token can genuinely become stale.
// Receipts acknowledge history but do not retain records. No receipt pruning,
// time, pagination, foreign keys, codec/IO/IAM proof or liveness claim. No fairness
// is assumed. TLC must exhaust the reachable graph, not just a trace-depth bound.
//
// Run pinned Quint 0.33.1 with Java 21, using a private server endpoint:
// quint typecheck spec/s3_packed_remote_design.qnt
// quint verify spec/s3_packed_remote_design.qnt --backend=tlc \
//   --invariant=safety --server-endpoint=localhost:8833
// Repeat with --step=<each of the six bad... actions>. Every negative must report
// an actual TLC invariant counterexample, not a parse/type/server failure.
module s3_packed_remote_design {
  type Metadata = { head: int, tag: int, packs: Set[int], receiptA: int,
    receiptB: bool, admin: int, revision: int }
  type WriterA = { phase: int, captured: Metadata, uploaded: bool,
    attempts: int, commits: int, lookup: str, recovery: str, rebased: bool }
  type WriterB = { phase: int, mode: str, expected: int,
    captured: Metadata, uploaded: bool }
  type Repacker = { phase: int, captured: Metadata, contents: Set[int] }
  type Reader = { phase: int, packs: Set[int], root: int }
  type Collector = { phase: int, captured: Metadata, remaining: Set[int], result: str }
  type State = { meta: Metadata, objects: Set[int], a: WriterA, b: WriterB,
    repack: Repacker, reader: Reader, gc: Collector, adminDone: bool,
    quiet: bool, metadataPresent: bool, linear: bool, guarded: bool,
    identitySafe: bool, onlineNoDelete: bool, gcGuarded: bool }
  var s: State

  pure val initial: Metadata = { head: 1, tag: 0, packs: Set(0), receiptA: 0,
    receiptB: false, admin: 0, revision: 0 }
  pure def closure(root: int): Set[int] =
    if (root == 1) Set(0, 1) else if (root == 2) Set(0, 1, 2, 3)
    else if (root == 3) Set(0, 3) else Set()
  pure def live(meta: Metadata): Set[int] =
    closure(meta.head).union(closure(meta.tag))
  pure def packRecords(packs: Set[int], compacted: Set[int]): Set[int] =
    packs.fold(Set(), (records, pack) => records.union(
      if (pack == 0) Set(0, 1) else if (pack == 1) Set(2, 3)
      else if (pack == 2) Set(3) else compacted))
  pure def subset(left: Set[int], right: Set[int]): bool = left.exclude(right) == Set()
  pure def bGuard(meta: Metadata, mode: str, expected: int): bool =
    if (mode == "tag") meta.tag == 0 else meta.head == expected
  pure def bAncestry(mode: str, expected: int): bool =
    mode == "tag" or mode == "force" or closure(bTarget(mode)).contains(expected)
  pure def bPack(mode: str): int = if (mode == "ff") 1 else 2
  pure def bTarget(mode: str): int = if (mode == "ff") 2 else 3

  action init = {
    nondet tag = Set(0, 1).oneOf()
    val meta = { ...initial, tag: tag }
    s' = { meta: meta, objects: Set(0),
      a: { phase: 0, captured: initial, uploaded: false, attempts: 0,
        commits: 0, lookup: "none", recovery: "none", rebased: false },
      b: { phase: 0, mode: "none", expected: 0, captured: initial, uploaded: false },
      repack: { phase: 0, captured: initial, contents: Set() },
      reader: { phase: 0, packs: Set(), root: 0 },
      gc: { phase: 0, captured: initial, remaining: Set(), result: "none" },
      adminDone: false, quiet: false, metadataPresent: true,
      linear: true, guarded: true, identitySafe: true,
      onlineNoDelete: true, gcGuarded: true }
  }

  // A's sealed intent is operation_id=A, intent=1, expected head=1, target=2.
  // Re-capture on explicit resume refreshes ONLY the ETag/catalog, never this
  // expected ref guard. There is no second CAS inside a single attempt.
  action aCapture = all {
    not(s.quiet), s.a.phase == 0,
    s' = { ...s, a: { ...s.a, captured: s.meta,
      phase: if (s.meta.head == 1) 1 else 4 } }
  }
  action aUpload = all {
    not(s.quiet), Set(1, 3).contains(s.a.phase), not(s.a.uploaded),
    s' = { ...s, objects: s.objects.union(Set(1)),
      a: { ...s.a, uploaded: true } }
  }
  action aSend(skipEtag: bool): bool = {
    nondet delivered = Set(false, true).oneOf()
    val accepted = delivered and
      (s.meta == s.a.captured or skipEtag)
    val candidate = { ...s.a.captured, head: 2,
      packs: s.a.captured.packs.union(Set(1)), receiptA: 1,
      revision: s.meta.revision + 1 }
    all { not(s.quiet), Set(1, 3).contains(s.a.phase), s.a.uploaded,
      s' = { ...s,
        meta: if (accepted) candidate else s.meta,
        a: { ...s.a, phase: if (s.a.phase == 1) 2 else 4,
          attempts: s.a.attempts + 1,
          commits: s.a.commits + (if (accepted) 1 else 0) },
        // Sticky history monitors are computed from actual successful events.
        // They do not predict/replace the resulting metadata or pack contents.
        linear: s.linear and (not(accepted) or s.meta == s.a.captured),
        guarded: s.guarded and (not(accepted) or s.meta.head == 1) }
    }
  }
  action aLookup(skipCollision: bool): bool = {
    nondet requested = Set(1, 2).oneOf()
    val found = s.meta.receiptA != 0
    val exact = s.meta.receiptA == requested
    val acknowledged = found and (exact or skipCollision)
    all { Set(2, 4).contains(s.a.phase), s.a.lookup == "none",
      // No payload, source repository or metadata write is involved.
      s' = { ...s,
        a: { ...s.a, lookup: if (not(found)) "not_found"
          else if (acknowledged) "ack" else "collision" },
        identitySafe: s.identitySafe and (not(acknowledged) or exact) }
    }
  }
  action aResume(skipCollision: bool): bool = {
    // A different caller intent can collide with an existing receipt. Without
    // a receipt this action resumes only A's original sealed intent.
    nondet requested = (if (s.meta.receiptA == 0) Set(1) else Set(1, 2)).oneOf()
    val found = s.meta.receiptA != 0
    val exact = s.meta.receiptA == requested
    val acknowledged = found and (exact or skipCollision)
    val retry = not(found) and s.meta.head == 1
    all { not(s.quiet), s.a.phase == 2,
      s' = { ...s, a: { ...s.a,
        phase: if (retry) 3 else 4, captured: s.meta,
        recovery: if (acknowledged) "ack" else if (found) "collision"
          else if (retry) "retry" else "guard_rejected",
        rebased: retry and s.meta.admin != s.a.captured.admin },
        identitySafe: s.identitySafe and (not(acknowledged) or exact) }
    }
  }

  // B captures a non-null expected head even for force and never refreshes it
  // in that attempt. Tag uses expected absent, never force. An existing tag or
  // ordinary non-FF update is rejected before staging.
  action bCapture(skipAncestry: bool): bool = {
    nondet mode = Set("ff", "force", "tag", "nonff").oneOf()
    val expected = if (mode == "tag") 0 else s.meta.head
    val allowed = bGuard(s.meta, mode, expected) and
      (bAncestry(mode, expected) or skipAncestry)
    all { not(s.quiet), s.b.phase == 0,
      s' = { ...s, b: { ...s.b, mode: mode, expected: expected, captured: s.meta,
        phase: if (allowed) 1 else 3 } }
    }
  }
  action bUpload = all {
    not(s.quiet), s.b.phase == 1, not(s.b.uploaded),
    s' = { ...s, objects: s.objects.union(Set(bPack(s.b.mode))),
      b: { ...s.b, uploaded: true } }
  }
  action bSend(skipEtag: bool): bool = {
    val accepted = s.meta == s.b.captured or skipEtag
    val candidate = { ...s.b.captured,
      head: if (s.b.mode == "tag") s.b.captured.head else bTarget(s.b.mode),
      tag: if (s.b.mode == "tag") 3 else s.b.captured.tag,
      packs: s.b.captured.packs.union(Set(bPack(s.b.mode))),
      receiptB: true, revision: s.meta.revision + 1 }
    all { not(s.quiet), s.b.phase == 1, s.b.uploaded,
      s' = { ...s, meta: if (accepted) candidate else s.meta,
        b: { ...s.b, phase: 3 },
        linear: s.linear and (not(accepted) or s.meta == s.b.captured),
        guarded: s.guarded and (not(accepted) or
          (bGuard(s.meta, s.b.mode, s.b.expected) and
            bAncestry(s.b.mode, s.b.expected))) }
    }
  }

  // One repack rewrites the complete live head/tag closure, NOT receipt roots.
  // Its single CAS uses the captured catalog and preserves refs and receipts.
  action repackCapture = all {
    not(s.quiet), s.repack.phase == 0,
    s' = { ...s, repack: { ...s.repack, phase: 1, captured: s.meta } }
  }
  action repackUpload(dropLive: bool): bool = all {
    not(s.quiet), s.repack.phase == 1,
    s' = { ...s, objects: s.objects.union(Set(3)),
      repack: { ...s.repack, phase: 2,
        contents: if (dropLive) live(s.repack.captured).exclude(Set(0))
          else live(s.repack.captured) } }
  }
  action repackSend(deleteOld: bool): bool = {
    val accepted = s.meta == s.repack.captured
    val afterObjects = if (accepted and deleteOld)
      s.objects.exclude(s.repack.captured.packs) else s.objects
    all { not(s.quiet), s.repack.phase == 2,
      s' = { ...s,
        meta: if (accepted) { ...s.repack.captured, packs: Set(3),
          revision: s.meta.revision + 1 } else s.meta,
        objects: afterObjects,
        repack: { ...s.repack, phase: 3 },
        onlineNoDelete: s.onlineNoDelete and afterObjects == s.objects }
    }
  }

  action readerCapture = {
    nondet selectTag = Set(false, true).oneOf()
    val root = if (selectTag and s.meta.tag != 0) s.meta.tag else s.meta.head
    all { not(s.quiet), s.reader.phase == 0,
      s' = { ...s, reader: { phase: 1, packs: s.meta.packs, root: root } }
    }
  }
  action readerFetch = all {
    not(s.quiet), s.reader.phase == 1,
    // The reader uses its original catalog even after refs/repack have changed.
    s' = { ...s, reader: { ...s.reader, phase: 2 } }
  }
  action adminBump = all {
    not(s.adminDone),
    s' = { ...s, adminDone: true,
      meta: { ...s.meta, admin: 1, revision: s.meta.revision + 1 } }
  }

  // Inspection is read-only. Collection requires all data-plane actors finished;
  // its original token/catalog must still match, then match before EVERY delete.
  action gcInspect = all {
    s.gc.phase == 0,
    s' = { ...s, gc: { phase: 1, captured: s.meta,
      remaining: s.objects.exclude(s.meta.packs), result: "none" } }
  }
  val dataPlaneFinished = s.a.phase == 4 and s.b.phase == 3 and
    s.repack.phase == 3 and s.reader.phase == 2
  action gcBegin(skipEtag: bool): bool = all {
    s.gc.phase == 1, dataPlaneFinished,
    s' = { ...s, quiet: true, gc: { ...s.gc,
      phase: if (s.meta == s.gc.captured or skipEtag) 2 else 3,
      result: if (s.meta == s.gc.captured or skipEtag) "none" else "drift" } }
  }
  action gcDelete(skipEtag: bool): bool = {
    nondet pack = s.gc.remaining.oneOf()
    val allowed = s.meta == s.gc.captured or skipEtag
    all { s.gc.phase == 2, s.quiet,
      s' = { ...s,
        objects: if (allowed) s.objects.exclude(Set(pack)) else s.objects,
        gc: { ...s.gc, phase: if (allowed) 2 else 3,
          remaining: s.gc.remaining.exclude(Set(pack)),
          result: if (allowed) "none" else "drift" },
        gcGuarded: s.gcGuarded and (not(allowed) or
          (s.meta == s.gc.captured and not(s.meta.packs.contains(pack)))) }
    }
  }
  action gcComplete(skipEtag: bool): bool = {
    val stable = s.meta == s.gc.captured
    val acknowledged = stable or skipEtag
    all { s.gc.phase == 2, s.gc.remaining == Set(),
      // A final admin bump after the last delete is not clean collection.
      s' = { ...s, gc: { ...s.gc, phase: 3,
        result: if (acknowledged) "ok" else "drift" },
        gcGuarded: s.gcGuarded and (not(acknowledged) or stable) }
    }
  }

  action protocol(skipEtag: bool, deleteOld: bool, dropLive: bool,
      skipAncestry: bool, skipCollision: bool, gcSkipEtag: bool): bool = any {
    aCapture, aUpload, aSend(skipEtag), aLookup(skipCollision), aResume(skipCollision),
    bCapture(skipAncestry), bUpload, bSend(skipEtag),
    repackCapture, repackUpload(dropLive), repackSend(deleteOld),
    readerCapture, readerFetch, adminBump, gcInspect,
    gcBegin(gcSkipEtag), gcDelete(gcSkipEtag), gcComplete(gcSkipEtag), s' = s
  }
  action step = protocol(false, false, false, false, false, false)

  val completeRefClosure = subset(live(s.meta),
    packRecords(s.meta.packs.intersect(s.objects), s.repack.contents))
  val oldReaderSurvives = s.reader.phase != 1 or subset(closure(s.reader.root),
    packRecords(s.reader.packs.intersect(s.objects), s.repack.contents))
  val atMostOnce = s.a.commits <= 1 and s.a.attempts <= 2
  val safety = completeRefClosure and oldReaderSurvives and s.linear and
    s.guarded and atMostOnce and s.identitySafe and s.onlineNoDelete and
    s.gcGuarded and s.metadataPresent

  // Reachability targets, not liveness obligations. Search their negations as
  // invariants to obtain concrete histories in addition to exhaustive safety.
  val unknownCommitted = s.a.phase == 2 and s.a.commits == 1
  val unknownUncommitted = s.a.phase == 2 and s.a.commits == 0
  val recoveredAfterAdmin = s.a.phase == 4 and s.a.rebased and
    s.a.commits == 1 and s.adminDone
  val collisionRejected = s.a.lookup == "collision" or s.a.recovery == "collision"
  val historicalLookupWithoutPayload = s.a.lookup == "ack" and
    not(subset(closure(2), packRecords(s.objects, s.repack.contents)))
  val forcedHead = s.meta.head == 3 and s.meta.receiptB and s.b.mode == "force"
  val tagCreated = s.meta.tag == 3 and s.meta.receiptB and s.b.mode == "tag"
  val oldReaderAfterRepack = s.reader.phase == 1 and
    s.repack.phase == 3 and s.meta.packs == Set(3) and s.reader.packs != Set(3)
  val collected = s.gc.result == "ok" and s.quiet and s.objects != Set(0) and
    s.objects == s.meta.packs

  // Genuine protocol mutations: normal histories remain available in each run;
  // only the named check/transition differs. No direct invariant falsification.
  action badSkipEtag = protocol(true, false, false, false, false, false)
  action badRepackDeletesOldPack = protocol(false, true, false, false, false, false)
  action badRepackDropsLive = protocol(false, false, true, false, false, false)
  action badNonFfWithoutForce = protocol(false, false, false, true, false, false)
  action badSkipOpCollision = protocol(false, false, false, false, true, false)
  action badGcSkipEtagCheck = protocol(false, false, false, false, false, true)
}
