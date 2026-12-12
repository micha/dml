// M5 PREIMPLEMENTATION DESIGN. Finite: two saved operations (single-ref or
// DMLM v1 multi-root), five classifications, two token generations, one foreign entry,
// one cleanup attempt, read-only or writable repository, and ten mutation kinds.
// Tokens abstract path-bound full no-follow scans of identity and exact bytes.
// SHA256 collision resistance, stable/quiescent caller paths during deletion,
// native read-only open, and atomic native transactions are assumptions.
// Unknown directories/links are opaque; cleanup never retries a remote write.
// Partial OS deletion changes the token and requires fresh inspection. No
// liveness, hostile concurrent path replacement, codec or unbounded proof.
module state_cleanup_and_maintenance_design {
  type State = { checked: bool, actual: str, wanted: str,
    files: Set[int], wantedFiles: Set[int], outside: int,
    writes: int, wantedWrites: int, retries: int }
  var s: State
  pure val classes = Set("completed", "pre_mutation_failed", "paused",
    "outcome_unknown", "corrupt_or_foreign")
  pure val safe = Set("completed", "pre_mutation_failed")
  action init = s' = { checked: false, actual: "none", wanted: "none",
    files: Set(1, 2), wantedFiles: Set(1, 2), outside: 1,
    writes: 0, wantedWrites: 0, retries: 0 }
  action inspect(misclassify: bool, mutate: bool, retry: bool): bool = {
    nondet classification = classes.oneOf()
    nondet batch = Set(false, true).oneOf()
    // Wire shape never changes safety classification, including batch unknown.
    all { not(s.checked), s' = { ...s, checked: true,
      wanted: classification,
      actual: if (misclassify and batch and classification == "outcome_unknown")
        "pre_mutation_failed" else classification,
      files: if (mutate) Set(1) else s.files,
      retries: if (retry and classification == "outcome_unknown") 1 else 0 } }
  }
  action cleanup(skipToken: bool, skipAck: bool, skipForeign: bool,
      touchOutside: bool, retryPartial: bool): bool = {
    nondet first = classes.oneOf()
    nondet second = classes.oneOf()
    nondet exact = Set(false, true).oneOf()
    nondet acknowledged = Set(false, true).oneOf()
    nondet partial = Set(false, true).oneOf()
    val foreign = first == "corrupt_or_foreign" or second == "corrupt_or_foreign"
    val unresolved = not(safe.contains(first)) or not(safe.contains(second))
    val permitted = exact and not(foreign) and (not(unresolved) or acknowledged)
    val actualPermitted = (exact or skipToken) and (not(foreign) or skipForeign) and
      (not(unresolved) or acknowledged or skipAck)
    val kept = if (not(permitted)) Set(1, 2) else if (partial) Set(2) else Set()
    all { not(s.checked), s' = { ...s, checked: true,
      wanted: if (not(permitted)) "invalid_state" else if (partial) "reinspect" else "ok",
      actual: if (not(actualPermitted)) "invalid_state" else
        if (partial and not(retryPartial)) "reinspect" else "ok",
      wantedFiles: kept,
      files: if (not(actualPermitted)) Set(1, 2) else
        if (partial and not(retryPartial)) Set(2) else Set(),
      outside: if (touchOutside and actualPermitted) 0 else 1 } }
  }
  action repository(skipReadonly: bool, createReadonly: bool): bool = {
    nondet readonly = Set(false, true).oneOf()
    nondet kind = Set("dag", "merge", "head", "tag", "remote_definition",
      "tracking", "gc", "receipt_prune", "sync_push", "sync_fetch").oneOf()
    nondet create = Set(false, true).oneOf()
    val rejected = readonly
    val bypass = skipReadonly or (create and createReadonly)
    all { not(s.checked), s' = { ...s, checked: true,
      wanted: if (rejected) "invalid_state" else "ok",
      actual: if (rejected and not(bypass)) "invalid_state" else "ok",
      wantedWrites: if (rejected) 0 else 1,
      writes: if (rejected and not(bypass)) 0 else 1 } }
  }
  action step = any { inspect(false, false, false),
    cleanup(false, false, false, false, false), repository(false, false), s' = s }
  val safety = s.actual == s.wanted and s.files == s.wantedFiles and
    s.outside == 1 and s.writes == s.wantedWrites and s.retries == 0
  action badBatchClassification = inspect(true, false, false)
  action badInspectMutation = inspect(false, true, false)
  action badRetryUnknown = inspect(false, false, true)
  action badMissingExactToken = cleanup(true, false, false, false, false)
  action badUnresolvedWithoutAck = cleanup(false, true, false, false, false)
  action badForeignCleanup = cleanup(false, false, true, false, false)
  action badFollowLink = cleanup(false, false, false, true, false)
  action badRetryPartial = cleanup(false, false, false, false, true)
  action badReadonlyMutation = repository(true, false)
  action badReadonlyCreate = repository(false, true)
}
