// M1 MODEL FIRST. Four endpoints: native filesystem, restricted SSH, executable
// repository adapter, CAS. Two tags, a same-name head, one retained receipt,
// three immutable closures and fixed local refs/tracking/staging. One deletion
// and one competing metadata update (including replacement of selected tag).
// IDs 1/2/3 abstract exact 16-byte IDs; 0 means absent, never a valid guard.
// Native transactions and strong original-ETag CAS writes are atomic. SSH/repo
// require explicit tag_delete capability. No automatic retry after any send,
// no delete receipts/tombstones, no immutable deletion. ID guards are not ABA
// generation guards. This finite safety model makes no liveness claim.
module remote_tag_delete_design {
  type Metadata = { heads: str -> int, tags: str -> int, receipts: str -> int,
    revision: int }
  type State = { mode: str, meta: Metadata, captured: Metadata, before: Metadata,
    phase: str, expected: int, supported: bool, attempts: int, result: str,
    committed: bool, competitor: bool, interrupted: bool, op: str,
    localHeads: Set[int], localTags: Set[int], tracking: Set[int],
    objects: Set[int], staging: Set[int] }
  pure val initial: Metadata = { heads: Map("release" -> 3),
    tags: Map("release" -> 1, "other" -> 3),
    receipts: Map("historical" -> 1), revision: 0 }
  var s: State
  pure def wire(mode: str): bool = Set("ssh", "repo").contains(mode)
  action init = all {
    nondet mode = Set("native", "ssh", "repo", "cas").oneOf()
    nondet present = Set(false, true).oneOf()
    val metadata = { ...initial, tags: initial.tags.set("release", if (present) 1 else 0) }
    s' = { mode: mode, meta: metadata, captured: metadata, before: metadata,
      phase: "start", expected: 1, supported: true, attempts: 0, result: "none",
      committed: false, competitor: false, interrupted: false, op: "init",
      localHeads: Set(3), localTags: Set(1), tracking: Set(1),
      objects: Set(1, 2, 3), staging: Set(1, 2, 3) }
  }
  action capture(expected: int, supported: bool): bool = {
    val unsupported = wire(s.mode) and not(supported)
    val root = s.meta.tags.get("release")
    val rejection = if (expected == 0) "invalid_argument"
      else if (unsupported) "unsupported_profile"
      else if (s.mode != "cas") "none"
      else if (root == 0) "not_found"
      else if (root != expected) "invalid_state" else "none"
    all { s.phase == "start",
      s' = { ...s, captured: s.meta, before: s.meta, expected: expected,
        supported: supported, phase: if (rejection == "none") "ready"
          else if (s.mode == "cas" and Set("not_found", "invalid_state").contains(rejection)) "closing"
          else "done",
        result: rejection, op: "capture" } }
  }
  action send = all {
    s.phase == "ready", s.attempts == 0,
    s' = { ...s, phase: "pending", attempts: 1, before: s.meta, op: "send" }
  }
  action delete = {
    val root = s.meta.tags.get("release")
    val success = root != 0 and root == s.expected and
      (s.mode != "cas" or s.meta.revision == s.captured.revision)
    all { s.phase == "pending",
      s' = { ...s, phase: "closing", committed: success, before: s.meta, op: "delete",
        meta: if (success) { ...s.meta, tags: s.meta.tags.set("release", 0),
          revision: s.meta.revision + 1 } else s.meta,
        result: if (success) "ok" else if (root == 0) "not_found"
          else if (root != s.expected) "invalid_state" else "conflict" } }
  }
  action close = all {
    s.phase == "closing",
    s' = { ...s, phase: "done", before: s.meta, op: "close" }
  }
  action interrupt = all {
    s.phase != "done",
    s' = { ...s, phase: "done", interrupted: true, before: s.meta, op: "interrupt",
      result: if (s.attempts == 1) "outcome_unknown" else "transport_error" }
  }
  action concurrent(selected: bool): bool = all {
    not(s.competitor),
    s' = { ...s, competitor: true, before: s.meta, op: "concurrent",
      meta: { ...s.meta, tags: if (selected) s.meta.tags.set("release", 2) else s.meta.tags,
        receipts: if (selected) s.meta.receipts else s.meta.receipts.set("historical", 2),
        revision: s.meta.revision + 1 } }
  }
  action step = any {
    nondet expected = Set(0, 1, 2).oneOf()
    nondet supported = Set(false, true).oneOf()
    capture(expected, supported), send, delete, close, interrupt,
    nondet selected = Set(false, true).oneOf()
    concurrent(selected), s' = s,
  }
  val exactGuard = s.op != "delete" or not(s.committed) or all {
    s.expected != 0, s.before.tags.get("release") == s.expected,
    s.meta.tags.get("release") == 0,
  }
  val isolatedDelete = s.op != "delete" or all {
    s.meta.heads == s.before.heads,
    s.meta.tags.get("other") == s.before.tags.get("other"),
    s.meta.receipts == s.before.receipts,
    s.committed or s.meta == s.before,
  }
  val originalETag = s.op != "delete" or not(s.committed) or s.mode != "cas" or
    s.before.revision == s.captured.revision
  val noRetry = s.attempts <= 1
  val explicitCapability = not(wire(s.mode)) or s.supported or s.attempts == 0
  val validExpected = s.expected != 0 or s.attempts == 0
  val immutablePreserved = s.objects == Set(1, 2, 3) and s.staging == Set(1, 2, 3)
  val localIsolation = s.localHeads == Set(3) and s.localTags == Set(1) and s.tracking == Set(1)
  val unknownAfterSend = not(s.interrupted) or s.attempts == 0 or s.result == "outcome_unknown"
  val safety = exactGuard and isolatedDelete and originalETag and noRetry and
    explicitCapability and validExpected and immutablePreserved and localIsolation and unknownAfterSend
  val deleted = s.committed and s.phase == "done" and s.result == "ok"
  val absentRejected = s.result == "not_found"
  val staleRejected = s.result == "invalid_state"
  val missingGuardRejected = s.result == "invalid_argument" and s.attempts == 0
  val capabilityRejected = s.result == "unsupported_profile" and s.attempts == 0
  val unrelatedCASConflict = s.result == "conflict"
  val unknownCommitted = s.committed and s.result == "outcome_unknown"
  val unknownUncommitted = not(s.committed) and s.result == "outcome_unknown"

  // Every bad action must give a TLC counterexample to safety.
  action badMissingGuard = s' = { ...s, expected: 0, attempts: 1 }
  action badBlindDelete = s' = { ...s, op: "delete", expected: 2, committed: true,
    before: initial, meta: { ...initial, tags: initial.tags.set("release", 0) } }
  action badRetryUnknown = s' = { ...s, result: "outcome_unknown", attempts: 2 }
  action badOverwrite = s' = { ...s, op: "delete", before: initial,
    meta: { ...initial, receipts: initial.receipts.set("historical", 0) } }
  action badCrossKind = s' = { ...s, op: "delete", before: initial,
    meta: { ...initial, heads: initial.heads.set("release", 0) } }
  action badCapabilityBypass = s' = { ...s, mode: "ssh", supported: false, attempts: 1 }
  action badLostETag = s' = { ...s, mode: "cas", op: "delete", committed: true,
    expected: 1, before: initial, captured: { ...initial, revision: 1 },
    meta: { ...initial, tags: initial.tags.set("release", 0) } }
  action badKnownFailure = s' = { ...s, interrupted: true, attempts: 1, result: "transport_error" }
  action badTrackingDelete = s' = { ...s, tracking: Set() }
  action badImmutableDelete = s' = { ...s, objects: Set(2, 3) }
}
