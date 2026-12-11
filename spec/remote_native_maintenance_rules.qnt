// Independent M4 endpoint workflow contract. The native fixture has three
// disjoint five-record closures plus one successor commit. GC keeps side's
// five records after all other live refs/tracking pins are released. A v6 batch
// receipt remains metadata, not a native retention root. Two distinct batch
// roots share ten pieces and have one union plus two ordinary manifests.
module remote_native_maintenance_rules {
  type Attempt = { label: str, status: str, nativeSame: bool, refsSame: bool,
    receiptsSame: bool, stagingSame: bool, reads: int, writes: int, exact: bool,
    clean: bool, removed: int, pieces: int, manifests: int, removedFiles: int,
    unreachable: int }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val labels = List("second-parent", "advanced-head", "tag-only", "deleted-root", "force-away",
    "tracking-not-authority", "one-batch-root-unreachable", "all-batch-roots", "batch-helper-recovery",
    "bad-stream", "bad-manifest", "missing-recovery-capability", "helper-recovery", "helper-complete",
    "helper-missing-piece", "corrupt-not-repaired", "same-snapshot-race", "gc-inspect", "gc-live", "gc-after",
    "batch-staging-inspect", "batch-cleanup-not-quiescent", "batch-cleanup-stale", "batch-staging-cleanup",
    "batch-partial-cleanup", "batch-old-token-retry", "batch-reinspected-cleanup",
    "receipt-gc-inspect", "receipt-gc", "receipt-after", "damage-inspect", "damage-collection",
    "open-handle-rejected", "borrowed-inspection", "borrowed-collection")
  pure val absent = Set("deleted-root", "force-away", "tracking-not-authority", "one-batch-root-unreachable")
  pure val stale = Set("bad-stream", "bad-manifest", "batch-cleanup-stale", "batch-old-token-retry", "open-handle-rejected")
  pure val corrupt = Set("corrupt-not-repaired", "damage-collection")
  pure val sourceReads = Set("second-parent", "advanced-head", "tag-only", "deleted-root", "force-away",
    "tracking-not-authority", "one-batch-root-unreachable", "all-batch-roots", "batch-helper-recovery",
    "bad-stream", "bad-manifest", "helper-recovery", "helper-missing-piece", "same-snapshot-race",
    "gc-inspect", "gc-after", "receipt-gc-inspect", "receipt-after", "damage-inspect")
  pure val sourceWrites = Set("gc-live", "receipt-gc", "damage-collection")
  pure val stageWrites = Set("second-parent", "advanced-head", "tag-only", "all-batch-roots", "batch-helper-recovery",
    "bad-stream", "bad-manifest", "helper-recovery", "helper-missing-piece", "same-snapshot-race",
    "batch-staging-cleanup", "batch-partial-cleanup", "batch-reinspected-cleanup")
  pure val nativeWrites = Set("same-snapshot-race", "gc-live", "receipt-gc")
  pure val cleanInspections = Set("gc-inspect", "gc-after", "receipt-gc-inspect", "receipt-after", "borrowed-inspection")
  pure def expectedStatus(a: Attempt): str = if (absent.contains(a.label)) "not_found"
    else if (stale.contains(a.label)) "invalid_state"
    else if (corrupt.contains(a.label)) "integrity_error"
    else if (a.label == "missing-recovery-capability") "unsupported_profile"
    else if (a.label == "batch-cleanup-not-quiescent") "invalid_argument"
    else if (a.label == "batch-partial-cleanup") "storage_error" else ""
  pure def verdict(a: Attempt): str = {
    if (not(labels.indices().exists(i => labels[i] == a.label))) "unknown_case"
    else if (a.status != expectedStatus(a)) "wrong_status"
    else if (not(a.exact)) "changed_saved_selection"
    else if (a.nativeSame == nativeWrites.contains(a.label)) "wrong_native_effect"
    else if (a.refsSame == (a.label == "same-snapshot-race") or not(a.receiptsSame)) "refs_or_receipts_changed"
    else if (a.stagingSame == stageWrites.contains(a.label)) "wrong_staging_effect"
    else if (a.reads != (if (sourceReads.contains(a.label)) 1 else 0) or
      a.writes != (if (sourceWrites.contains(a.label)) 1 else 0)) "wrong_source_transaction_scope"
    else if (a.clean != cleanInspections.contains(a.label)) "wrong_integrity_status"
    else if (a.removed != (if (a.label == "gc-live") 11 else if (a.label == "receipt-gc") 10
      else if (a.label == "borrowed-collection") 0 else -1)) "wrong_gc_removal"
    else if (a.label == "gc-inspect" and a.unreachable != 6) "wrong_live_reachability"
    else if (Set("gc-after", "receipt-after", "borrowed-inspection").contains(a.label) and a.unreachable != 0) "gc_left_objects"
    else if (a.label == "receipt-gc-inspect" and a.unreachable != 10) "receipt_incorrectly_pins_objects"
    else if (a.label == "batch-staging-inspect" and (a.pieces != 10 or a.manifests != 3)) "wrong_batch_inventory"
    else if (a.removedFiles != (if (a.label == "batch-staging-cleanup") 13
      else if (a.label == "batch-reinspected-cleanup") 12 else -1)) "wrong_cleanup_count"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(value: str): bool = value == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 1 and
    rows[0].attempts.mapList(a => a.label) == labels and results.length() == 1 and
    results[0].length() == labels.length() and results[0].indices().forall(i => verdictAccepted(results[0][i]))
  pure val sample: Attempt = { label: "helper-complete", status: "", nativeSame: true, refsSame: true,
    receiptsSame: true, stagingSame: true, reads: 0, writes: 0, exact: true, clean: false,
    removed: -1, pieces: -1, manifests: -1, removedFiles: -1, unreachable: -1 }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, exact: false }) == "changed_saved_selection",
    verdict({ ...sample, nativeSame: false }) == "wrong_native_effect",
    verdict({ ...sample, receiptsSame: false }) == "refs_or_receipts_changed",
    verdict({ ...sample, stagingSame: false }) == "wrong_staging_effect",
    verdict({ ...sample, reads: 2 }) == "wrong_source_transaction_scope",
    verdict({ ...sample, label: "force-away" }) == "wrong_status",
    verdict({ ...sample, label: "one-batch-root-unreachable" }) == "wrong_status",
    verdict({ ...sample, label: "borrowed-collection", removed: 1 }) == "wrong_gc_removal",
    verdict({ ...sample, label: "batch-old-token-retry" }) == "wrong_status"
  }
}
