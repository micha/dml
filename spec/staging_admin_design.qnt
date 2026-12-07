// Slice C design checkpoint, BEFORE implementation. Bounds: one repository,
// two verified pieces, one manifest, one known temporary tree, one unsafe-entry
// classification (unknown/malformed/foreign/symlink/reparse/hardlink), two path
// identities, one cleanup attempt, one saved push/fetch, optional historical
// receipt, intact/missing/damaged native source and local/SSH recovery capability.
// Tokens abstract the
// exact path-bound full scan, including file identity and contents. LMDB atomic
// validated publication and complete closure verification are assumed.
// A cleanup caller MUST quiesce every staging user; writers may change staging
// between inspection and cleanup, not after accepted preflight. Hostile path
// replacement during deletion, identical-byte ABA, process/power-loss durability
// and liveness are not claimed. OS deletion failure can leave an inspected subset.
module staging_admin_design {
  type Staging = { pieces: Set[int], manifest: bool, temporary: bool, issue: int, identity: int }
  type Native = { head: int, tracking: int, receipt: bool, objects: Set[int] }
  type State = { files: Staging, native: Native, saved: Set[int], outside: int,
    captured: Staging, phase: str, quiescent: bool, guard: bool,
    op: str, status: str, before: Staging, nativeBefore: Native,
    savedBefore: Set[int], outsideBefore: int, selected: str, source: int, localRecovery: bool }
  pure val closure = Set(1, 2)
  pure val complete: Staging = { pieces: closure, manifest: true, temporary: true, issue: 0, identity: 0 }
  pure val initialNative: Native = { head: 0, tracking: 0, receipt: false, objects: Set() }
  var s: State
  action init = {
    nondet issue = Set(0, 1, 2, 3, 4, 5).oneOf()
    nondet selected = Set("push", "fetch").oneOf()
    nondet source = Set(0, 1, 2).oneOf()
    nondet priorReceipt = Set(false, true).oneOf()
    nondet localRecovery = Set(false, true).oneOf()
    val files = { ...complete, issue: issue }
    val native = { ...initialNative, receipt: priorReceipt }
    all { s' = { files: files, native: native, saved: Set(1), outside: 1,
      captured: complete, phase: "idle", quiescent: false, guard: false,
      op: "init", status: "ok", before: files, nativeBefore: native,
      savedBefore: Set(1), outsideBefore: 1, selected: selected, source: source, localRecovery: localRecovery } }
  }
  action record(op: str, status: str, files: Staging, native: Native,
      saved: Set[int], phase: str, captured: Staging, quiescent: bool, guard: bool): bool =
    s' = { ...s, op: op, status: status, files: files, native: native,
      saved: saved, phase: phase, captured: captured, quiescent: quiescent, guard: guard,
      before: s.files, nativeBefore: s.native, savedBefore: s.saved, outsideBefore: s.outside }
  action inspect = all { Set("idle", "inspected").contains(s.phase),
    record("inspect", "ok", s.files, s.native, s.saved, "inspected", s.files, false, false) }
  action writer = all { Set("idle", "inspected").contains(s.phase),
    record("writer", "ok", { ...s.files, identity: 1 - s.files.identity }, s.native,
      s.saved, s.phase, s.captured, false, false) }
  action cleanup(quiescent: bool, exactToken: bool): bool = {
    val valid = quiescent and exactToken and s.files == s.captured and s.files.issue == 0
    all { s.phase == "inspected",
      record("preflight", if (valid) "ok" else "invalid_state", s.files, s.native,
        s.saved, if (valid) "deleting" else "rejected", s.captured, quiescent, exactToken) }
  }
  action unlinkPiece(piece: int): bool = all { s.phase == "deleting", s.files.pieces.contains(piece),
    record("unlink", "ok", { ...s.files, pieces: s.files.pieces.exclude(Set(piece)) },
      s.native, s.saved, s.phase, s.captured, s.quiescent, s.guard) }
  action unlinkManifest = all { s.phase == "deleting", s.files.manifest,
    record("unlink", "ok", { ...s.files, manifest: false }, s.native, s.saved,
      s.phase, s.captured, s.quiescent, s.guard) }
  action unlinkTemporary = all { s.phase == "deleting", s.files.temporary,
    record("unlink", "ok", { ...s.files, temporary: false }, s.native, s.saved,
      s.phase, s.captured, s.quiescent, s.guard) }
  action completeCleanup = all { s.phase == "deleting", s.files.pieces == Set(),
    not(s.files.manifest), not(s.files.temporary),
    record("cleanup", "ok", s.files, s.native, s.saved, "done", s.captured, s.quiescent, s.guard) }
  action fault = all { s.phase == "deleting",
    record("fault", "storage_error", s.files, s.native, s.saved, "failed", s.captured, s.quiescent, s.guard) }
  // A paused push retains its own immutable capture, outside the administered
  // repository sidecar. Resume uploads the manifest, inventories native records,
  // and retransmits missing verified pieces before any native publication.
  action restagePush = all { s.selected == "push", Set("done", "failed").contains(s.phase),
    record("restage", "ok", { ...s.files, pieces: closure, manifest: true }, s.native,
      s.saved, "resumed", s.captured, s.quiescent, s.guard) }
  action publishPush = {
    val valid = s.files.manifest and s.files.pieces == closure and s.files.issue == 0
    all { s.selected == "push", Set("done", "failed", "resumed").contains(s.phase),
      record("publish", if (valid) "ok" else "integrity_error", s.files,
        if (valid) { ...s.native, head: 2, receipt: true, objects: closure } else s.native,
        s.saved, "finished", s.captured, s.quiescent, s.guard) }
  }
  // Built-in native sources may recover the EXACT saved immutable selection,
  // not the current head. Source 0 is intact; 1 missing/GCed; 2 damaged. Recovery
  // never repairs native objects or overwrites corrupt completed external bytes.
  action recoverFetch(interrupted: bool): bool = {
    val valid = s.source == 0 and s.files.issue == 0
    val files = if (not(valid)) s.files else { ...s.files,
      manifest: not(interrupted), pieces: if (interrupted) Set(1) else closure }
    all { s.selected == "fetch", s.localRecovery, Set("done", "failed").contains(s.phase),
      record("recover", if (not(valid)) "integrity_error" else if (interrupted) "storage_error" else "ok",
        files, s.native, s.saved, "recovered", s.captured, s.quiescent, s.guard) }
  }
  // Fetch rechecks EVERY selected source piece, including saved/native reuse.
  // Interrupted/missing/damaged recapture never permits partial publication.
  action resumeFetch = {
    val valid = s.files.manifest and s.files.pieces == closure and s.files.issue == 0
    all { s.selected == "fetch", Set("done", "failed", "recovered").contains(s.phase),
      record("fetch", if (valid) "ok" else "integrity_error", s.files,
        if (valid) { ...s.native, tracking: 2, objects: closure } else s.native,
        if (valid) closure else s.saved, "finished", s.captured, s.quiescent, s.guard) }
  }
  action lookup = record("lookup", if (s.native.receipt) "ok" else "not_found",
    s.files, s.native, s.saved, s.phase, s.captured, s.quiescent, s.guard)
  action step = any {
    inspect, writer,
    nondet quiet = Set(false, true).oneOf()
    nondet token = Set(false, true).oneOf()
    cleanup(quiet, token),
    nondet interrupted = Set(false, true).oneOf()
    recoverFetch(interrupted),
    nondet piece = closure.oneOf()
    unlinkPiece(piece),
    unlinkManifest, unlinkTemporary, completeCleanup, fault, restagePush, publishPush, resumeFetch, lookup,
    s' = s,
  }
  val inspectionReadOnly = s.op != "inspect" or
    (s.files == s.before and s.native == s.nativeBefore and s.saved == s.savedBefore)
  val administrationNeverMutatesNative = not(Set("inspect", "preflight", "unlink", "cleanup", "fault").contains(s.op)) or
    (s.native == s.nativeBefore and s.saved == s.savedBefore)
  val exactGuard = s.phase != "deleting" or (s.quiescent and s.guard and s.captured.issue == 0)
  val preflightBeforeDeletion = s.op != "preflight" or s.files == s.before and
    (s.status != "ok" or s.before == s.captured and s.guard and s.quiescent and s.before.issue == 0)
  val unsafeAndForeignPreserved = s.files.issue == s.before.issue and s.outside == s.outsideBefore
  val unlinkOnlyOwned = s.op != "unlink" or all {
    s.before.issue == 0, s.files.identity == s.before.identity,
    s.files.pieces.subseteq(s.before.pieces),
    not(s.files.manifest) or s.before.manifest,
    not(s.files.temporary) or s.before.temporary,
  }
  val successOnlyWhenEmpty = s.op != "cleanup" or s.status != "ok" or
    (s.files.pieces == Set() and not(s.files.manifest) and not(s.files.temporary))
  val closureBeforePublication = not(Set("publish", "fetch").contains(s.op)) or
    (if (s.status == "ok") s.before.manifest and s.before.pieces == closure and s.before.issue == 0
     else s.native == s.nativeBefore and s.saved == s.savedBefore)
  val exactNativeRecovery = s.op != "recover" or s.localRecovery and s.native == s.nativeBefore and s.saved == s.savedBefore and
    (if (s.status == "ok") s.source == 0 and s.files.pieces == closure and s.files.manifest and s.files.issue == 0
     else if (s.source != 0 or s.before.issue != 0) s.files == s.before else not(s.files.manifest))
  val lookupIndependent = s.op != "lookup" or s.files == s.before and s.native == s.nativeBefore and
    s.saved == s.savedBefore and s.status == (if (s.native.receipt) "ok" else "not_found")
  invariant safety = inspectionReadOnly and administrationNeverMutatesNative and exactGuard and
    preflightBeforeDeletion and unsafeAndForeignPreserved and unlinkOnlyOwned and
    successOnlyWhenEmpty and closureBeforePublication and exactNativeRecovery and lookupIndependent
  observation cleanInspected = s.op == "inspect" and s.files.issue == 0
  observation unsafeCleanupRejected = s.op == "preflight" and s.before.issue != 0 and s.phase == "rejected"
  observation changedSnapshotRejected = s.op == "preflight" and s.before != s.captured and s.phase == "rejected"
  observation missingQuiescenceRejected = s.op == "preflight" and not(s.quiescent) and s.phase == "rejected"
  observation partialFailure = s.phase == "failed" and s.files.pieces.size() == 1
  observation pushResumesAfterCleanup = s.op == "publish" and s.status == "ok" and s.native.receipt
  observation fetchRejectsCleanedSource = s.op == "fetch" and s.status == "integrity_error" and s.before.pieces == Set()
  observation fetchResumesAfterCleanup = s.op == "fetch" and s.status == "ok" and s.native.tracking == 2
  observation sshFetchSafelyRejects = s.op == "fetch" and not(s.localRecovery) and
    s.status == "integrity_error" and s.before.pieces == Set() and s.native.tracking == 0
  observation missingNativeRecoveryRejected = s.op == "recover" and s.source == 1 and s.status == "integrity_error"
  observation damagedNativeRecoveryRejected = s.op == "recover" and s.source == 2 and s.status == "integrity_error"
  observation interruptedRecoveryRejectsFetch = s.op == "fetch" and s.status == "integrity_error" and
    s.before.pieces == Set(1) and not(s.before.manifest)
  observation absentLookupWithoutPayload = s.op == "lookup" and s.status == "not_found" and s.files.pieces == Set()
  observation receiptLookupWithoutPayload = s.op == "lookup" and s.status == "ok" and
    s.files.pieces == Set() and s.native.objects == Set()

  // Each alternate step is independently expected to violate safety.
  action badInspectWrite = record("inspect", "ok", { ...s.files, temporary: false },
    s.native, s.saved, "inspected", s.files, false, false)
  action badBlindCleanup = record("preflight", "ok", s.files, s.native, s.saved,
    "deleting", s.files, true, false)
  action badStaleCleanup = record("preflight", "ok", s.files, s.native, s.saved,
    "deleting", { ...s.files, identity: 1 - s.files.identity }, true, true)
  action badRecursiveUnknown = record("unlink", "ok", { ...s.files, issue: 0 },
    s.native, s.saved, "done", s.files, true, true)
  action badFollowLink = s' = { ...s, op: "unlink", before: s.files,
    nativeBefore: s.native, savedBefore: s.saved, outsideBefore: s.outside, outside: 0 }
  action badNativeWrite = record("cleanup", "ok", { ...s.files, pieces: Set(), manifest: false, temporary: false },
    { ...s.native, objects: closure }, s.saved, "done", s.files, true, true)
  action badFailureSuccess = record("cleanup", "ok", s.files, s.native, s.saved,
    "done", s.files, true, true)
  action badPartialPublish = if (s.files.pieces == closure)
    record("writer", "ok", { ...s.files, pieces: Set(1) }, s.native,
      s.saved, s.phase, s.captured, false, false)
    else record("publish", "ok", s.files, { ...s.native, head: 2, receipt: true, objects: closure },
      s.saved, "finished", s.captured, false, false)
  action badNativeRecovery = record("recover", "ok", { ...s.files, pieces: closure, manifest: true },
    s.native, s.saved, "recovered", s.files, true, true)
  // A current source tip may be a different COMPLETE closure. Completeness
  // alone does not authorize replacing the immutable saved selection.
  action badMovingTipRecovery = record("recover", "ok", { ...s.files, pieces: Set(3, 4), manifest: true },
    s.native, s.saved, "recovered", s.files, true, true)
  action badLookupRecovery = record("lookup", "not_found", { ...s.files, temporary: false },
    s.native, s.saved, s.phase, s.files, false, false)
}
