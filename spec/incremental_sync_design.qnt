// M2 preimplementation safety design. One captured all-parent closure, one
// shared unpinned native record, two transports' publication namespaces, one
// native read snapshot, one GC, restart, competing writer, corruption/deletion
// and lost acknowledgment. Strong hashes/types, canonical records, authenticated
// identity, native atomic write transactions and S3 CAS are assumptions.
// No byte parsing, resource-limit, arbitrary malicious writer or liveness proof.
module incremental_sync_design {
  pure val oldClosure = Set(10, 100)
  pure val closure = Set(1, 2, 3, 10, 100)
  pure val initialNative = oldClosure.union(Set(1))
  type Live = { head: int, tracking: int, objects: Set[int], receipt: bool, other: int }
  type State = { mode: str, phase: str, live: Live, before: Live, after: Live,
    good: Set[int], bad: Set[int], hints: Set[int], known: Set[int], copied: Set[int],
    sends: int -> int, snapshot: Set[int], reading: bool, readStarted: bool,
    gc: bool, nativeBad: bool, stageFault: bool, oldBad: bool, writer: bool,
    restarted: bool, sourceGone: bool, sourceBad: bool, wrongResume: bool, inventoryLie: bool,
    published: bool, rejected: bool, lost: bool, acknowledged: bool }
  var s: State
  action init = {
    nondet mode = Set("push", "fetch").oneOf()
    val live = { head: 10, tracking: 10, objects: initialNative, receipt: false, other: 7 }
    s' = { mode: mode, phase: "copy", live: live, before: live, after: live,
      good: oldClosure, bad: Set(), hints: Set(), known: Set(), copied: Set(),
      sends: Map(1 -> 0, 2 -> 0, 3 -> 0, 10 -> 0, 100 -> 0),
      snapshot: Set(), reading: false, readStarted: false, gc: false,
      nativeBad: false, stageFault: false, oldBad: false, writer: false,
      restarted: false, sourceGone: false, sourceBad: false, wrongResume: false, inventoryLie: false,
      published: false, rejected: false, lost: false, acknowledged: false }
  }
  // Inventory claims, including lies, are hints. They never become completions.
  action lie = all {
    s.phase == "copy", not(s.inventoryLie),
    s' = { ...s, hints: closure, inventoryLie: true }
  }
  action openRead = all {
    s.phase == "copy", not(s.readStarted),
    s' = { ...s, reading: true, readStarted: true,
      snapshot: if (s.nativeBad) s.live.objects.exclude(Set(1)) else s.live.objects }
  }
  action materialize = all {
    s.phase == "copy", s.reading, s.snapshot.contains(1), not(s.good.contains(1)),
    not(s.bad.contains(1)),
    // Complete checked bytes are installed durably before availability replies.
    s' = { ...s, good: s.good.union(Set(1)), copied: s.copied.union(Set(1)) }
  }
  action closeRead = all {
    s.phase == "copy", s.reading,
    s' = { ...s, reading: false }
  }
  action collect = all {
    not(s.gc), not(s.nativeBad),
    s' = { ...s, gc: true, live: { ...s.live,
      objects: if (s.published) s.live.objects else s.live.objects.exclude(Set(1)) } }
  }
  action damageNative = all {
    s.phase == "copy", not(s.nativeBad), not(s.reading), not(s.readStarted),
    s' = { ...s, nativeBad: true }
  }
  action inspect(p: int): bool = all {
    s.phase == "copy", not(s.reading), s.good.contains(p), not(s.known.contains(p)),
    s' = { ...s, known: s.known.union(Set(p)) }
  }
  action send(p: int): bool = all {
    s.phase == "copy", not(s.reading), not(s.good.contains(p)), not(s.bad.contains(p)),
    s' = { ...s, good: s.good.union(Set(p)), known: s.known.union(Set(p)),
      sends: s.sends.put(p, s.sends.get(p) + 1) }
  }
  action damageStage(remove: bool): bool = all {
    s.phase == "copy", not(s.stageFault), s.good.contains(1),
    s' = { ...s, stageFault: true, good: s.good.exclude(Set(1)),
      bad: if (remove) s.bad else s.bad.union(Set(1)) }
  }
  action damageOld = all {
    s.phase == "copy", not(s.oldBad),
    s' = { ...s, oldBad: true, live: { ...s.live, objects: s.live.objects.exclude(Set(100)) } }
  }
  action concurrentWriter = all {
    s.phase == "copy", not(s.writer),
    s' = { ...s, writer: true, live: if (s.mode == "push")
      { ...s.live, head: 4, objects: s.live.objects.union(Set(4)) }
      else { ...s.live, tracking: 4, objects: s.live.objects.union(Set(4)) } }
  }
  action restart = all {
    s.phase == "copy", not(s.reading), not(s.restarted),
    s' = { ...s, restarted: true, known: Set() }
  }
  action wrongResume = all {
    s.phase == "copy", s.restarted, not(s.wrongResume),
    s' = { ...s, wrongResume: true }
  }
  action sourceRemoved = all {
    not(s.sourceGone), s' = { ...s, sourceGone: true }
  }
  // The captured remote source can be damaged even when exact local/native
  // reuse already supplied every selected byte. Fetch still checks source
  // checksum/size availability before its local tracking transaction.
  action damageCapturedSource = all {
    s.mode == "fetch", s.phase == "copy", not(s.sourceBad),
    s' = { ...s, sourceBad: true }
  }
  action publish = {
    val tip = if (s.mode == "push") s.live.head else s.live.tracking
    val accept = s.good == closure and s.bad == Set() and tip == 10 and
      oldClosure.subseteq(s.live.objects) and not(s.oldBad) and not(s.nativeBad) and not(s.sourceBad)
    val updated = if (s.mode == "push")
      { ...s.live, head: 3, objects: s.live.objects.union(closure), receipt: true }
      else { ...s.live, tracking: 3, objects: s.live.objects.union(closure) }
    all {
      s.phase == "copy", not(s.reading),
      s' = { ...s, phase: "done", before: s.live,
        after: if (accept) updated else s.live, live: if (accept) updated else s.live,
        published: accept, rejected: not(accept) }
    }
  }
  action loseAck = all {
    s.phase == "done", s.published, not(s.lost),
    s' = { ...s, lost: true }
  }
  action retirePublished = all {
    s.phase == "done", s.published, s.live.objects.contains(3),
    s' = { ...s, live: { ...s.live, head: if (s.mode == "push") 4 else s.live.head,
      tracking: if (s.mode == "fetch") 4 else s.live.tracking, objects: Set(4) } }
  }
  action lookup = all {
    s.phase == "done", s.live.receipt, not(s.acknowledged),
    s' = { ...s, acknowledged: true }
  }
  action step = any {
    lie, openRead, materialize, closeRead, collect, damageNative,
    nondet p = closure.oneOf()
    inspect(p),
    nondet p = closure.oneOf()
    send(p),
    nondet remove = Set(false, true).oneOf()
    damageStage(remove),
    damageOld, concurrentWriter, restart, wrongResume, sourceRemoved, damageCapturedSource,
    publish, loseAck, retirePublished, lookup, s' = s,
  }
  invariant checkedCompletion = s.good.intersect(s.bad) == Set() and s.good.subseteq(closure)
  invariant durableBeforeAdvertisement = s.copied.subseteq(Set(1)) and
    (not(s.copied.contains(1)) or s.stageFault or s.good.contains(1))
  invariant completeBeforePublish = not(s.published) or
    (s.good == closure and s.bad == Set() and closure.subseteq(s.after.objects))
  invariant guardAndNoRepair = s.phase != "done" or s.published ==
    (s.good == closure and s.bad == Set() and not(s.oldBad) and not(s.nativeBad) and not(s.sourceBad) and oldClosure.subseteq(s.before.objects) and
      (if (s.mode == "push") s.before.head == 10 else s.before.tracking == 10))
  invariant sourceVerifiedDespiteReuse = not(s.published) or not(s.sourceBad)
  invariant rejectionAtomic = not(s.rejected) or s.after == s.before
  invariant isolatedNamespace = s.live.other == 7 and
    (if (s.mode == "push") s.live.tracking == 10 else s.live.head == 10)
  invariant sharedPayloadSkipped = not(s.copied.contains(1)) or s.stageFault or s.sends.get(1) == 0
  invariant oldCacheReused = oldClosure.forall(p => s.sends.get(p) == 0)
  invariant historicalReceipt = s.live.receipt == (s.mode == "push" and s.published) and
    (not(s.acknowledged) or s.published)
  observation coldNativeReuse = s.published and s.copied.contains(1) and s.sends.get(1) == 0
  observation copiedBeforeGC = s.published and s.copied.contains(1) and s.gc and s.sends.get(1) == 0
  observation unavailableNativeRetransmitted = s.published and s.gc and not(s.copied.contains(1)) and s.sends.get(1) > 0
  observation deletedStageReacquired = s.published and s.stageFault and s.bad == Set() and s.sends.get(1) > 0
  observation staleInventoryDoesNotPublish = s.rejected and s.inventoryLie and s.good != closure
  observation missingAfterProbeRejected = s.rejected and s.known == closure and not(s.good.contains(1))
  observation corruptStageRejected = s.rejected and s.bad.contains(1)
  observation corruptNativeRejected = s.rejected and s.nativeBad and not(s.copied.contains(1)) and s.good == closure
  observation oldDamageNotRepaired = s.rejected and s.oldBad and s.good == closure
  observation concurrentGuardRejected = s.rejected and s.writer and s.good == closure
  observation restartAfterSourceRemoval = s.published and s.restarted and s.sourceGone
  observation wrongResumeRefused = s.wrongResume and s.published
  observation fetchOnlyTracking = s.published and s.mode == "fetch" and s.after.head == 10
  observation missingSourceNotMaskedByLocalReuse = s.mode == "fetch" and s.rejected and s.sourceBad and s.good == closure
  observation receiptAfterCollection = s.acknowledged and s.lost and not(s.live.objects.contains(3))
}
