// Real native filesystem/SSH subprocess observations, separate from one-C-call
// core replay. Expected effects never derive from implementation status/results.
module tag_transport_workflow_rules {
  type Snapshot = { heads: List[str], tags: List[str], trackingHeads: List[str],
    trackingTags: List[str], receipts: List[str], reachable: int, objects: int, damage: int }
  type Attempt = { label: str, code: int, status: str, output: str, changed: bool,
    remote: Snapshot, local: Snapshot, sent: int, received: int, stateExists: bool,
    manifestRoots: int, savedKind: str, operations: List[str], stagingAllowed: bool,
    stagingPieces: int, stagingManifests: int, removedFiles: int }
  type Observation = { backend: str, attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val first = List("prepare", "push-paused", "staging-inspect", "staging-cleanup", "push-resume", "saved-kind-override-head", "saved-kind-override-tag", "same-tip-rejected", "head-tip", "tag-tip",
    "typed-list", "wrong-source", "fetch-paused", "fetch-resume", "stale-fetch", "native-dedup",
    "head-tag-only-tip", "head-only-list", "head-tag-only-fetch", "nonabsent-tag-guard", "wrong-root-manifest-rejected", "future-push",
    "concurrent-paused", "concurrent-stale", "corrupt-paused", "corrupt-source", "unsupported-backend")
  pure val ssh = List("old-capabilities", "lost-reply", "recover-lookup", "recover-resume")
  pure val last = List("wrong-saved-kind", "unknown-saved-kind", "mixed-saved-profile", "missing-saved-kind", "tag-only-retention")
  pure val paused = Set("push-paused", "fetch-paused", "concurrent-paused", "corrupt-paused")
  pure val conflicts = Set("same-tip-rejected", "wrong-source", "stale-fetch", "concurrent-stale")
  pure val writes = Set("push-resume", "fetch-resume", "native-dedup", "future-push", "lost-reply")
  pure def status(a: Attempt): str = if (paused.contains(a.label)) "paused"
    else if (conflicts.contains(a.label)) "invalid_state"
    else if (Set("corrupt-source", "wrong-root-manifest-rejected").contains(a.label)) "integrity_error"
    else if (Set("head-tag-only-tip", "head-tag-only-fetch").contains(a.label)) "not_found"
    else if (a.label == "unsupported-backend") "transport_error"
    else if (a.label == "old-capabilities") "unsupported_profile"
    else if (a.label == "lost-reply") "outcome_unknown"
    else if (Set("wrong-saved-kind", "unknown-saved-kind", "missing-saved-kind").contains(a.label)) "integrity_error"
    else if (a.label == "mixed-saved-profile") "unsupported_profile"
    else if (Set("nonabsent-tag-guard", "saved-kind-override-head", "saved-kind-override-tag").contains(a.label)) "invalid_argument" else ""
  pure def verdict(a: Attempt): str = {
    val expected = status(a)
    if (not(first.concat(ssh).concat(last).indices().exists(i => first.concat(ssh).concat(last)[i] == a.label))) "unknown_case"
    else if (a.code != (if (Set("nonabsent-tag-guard", "saved-kind-override-head", "saved-kind-override-tag").contains(a.label)) 2 else if (expected == "") 0 else 1) or a.status != expected) "wrong_outcome"
    else if (a.changed != writes.contains(a.label)) "wrong_atomic_effect"
    else if (expected != "" and a.output != "") "failure_success_output"
    else if (a.remote.damage != 0 or a.local.damage != 0) "damaged_native_store"
    else if (a.label != "tag-only-retention" and (a.remote.heads != List("main=base", "release=base") or
      a.local.heads != List("main=base", "release=base") or a.local.tags != List("release=base") or
      a.local.trackingHeads != List("upstream/release=base"))) "tag_alias_or_adoption"
    else if (Set("prepare", "push-paused").contains(a.label) and a.remote.tags != List()) "early_tag_publication"
    else if (a.label == "push-resume" and (a.remote.tags != List("release=merge") or a.remote.receipts != List("release:tag") or a.remote.objects != 15)) "wrong_tag_publication"
    else if (Set("prepare", "push-paused", "push-resume", "fetch-paused", "fetch-resume").contains(a.label) and
      (a.manifestRoots != 1 or a.savedKind != "tag")) "lost_kind_identity"
    else if (a.label == "staging-inspect" and (not(a.stagingAllowed) or a.stagingPieces != 6 or a.stagingManifests != 1)) "tag_staging_not_recognized"
    else if (a.label == "staging-cleanup" and a.removedFiles != 7) "tag_staging_not_cleaned"
    else if (a.label == "prepare" and (a.sent != 0 or a.received != 0)) "prepare_network_payload"
    else if (a.label == "push-paused" and a.sent != 1) "wrong_push_budget"
    else if (a.label == "fetch-paused" and (a.received != 1 or a.local.trackingTags != List())) "early_tracking_or_budget"
    else if (a.label == "fetch-resume" and (a.local.trackingTags != List("upstream/release=merge") or a.local.objects != 15)) "wrong_tracking_receive"
    else if (a.label == "native-dedup" and (a.sent != 0 or a.remote.tags != List("copy=merge", "release=merge"))) "native_reuse_failed"
    else if (a.label == "concurrent-stale" and (a.local.trackingTags != List("upstream/moving=side", "upstream/release=merge") or a.local.objects != 15)) "tracking_cas_clobbered"
    else if (a.label == "corrupt-source" and a.local.trackingTags != List("upstream/moving=side", "upstream/release=merge")) "source_corruption_published"
    else if (Set("saved-kind-override-head", "saved-kind-override-tag").contains(a.label) and a.operations != List()) "saved_override_sent_request"
    else if (Set("unsupported-backend", "nonabsent-tag-guard").contains(a.label) and a.stateExists) "unsupported_created_state"
    else if (a.label == "old-capabilities" and a.operations != List("capabilities")) "old_caps_sent_tag_request"
    else if (Set("recover-lookup", "recover-resume").contains(a.label) and
      (a.remote.receipts != List("copy:tag", "future:tag", "release:tag", "unknown:tag") or
       a.output != "merge" or a.sent != 0 or a.received != 0 or
       a.operations != List("capabilities", "lookup", "close"))) "duplicate_or_payload_recovery"
    else if (a.label == "head-only-list" and a.output != "head/main=base|head/release=base") "head_listing_selected_tags"
    else if (a.label == "head-tip" and a.output != "base") "head_selection_changed"
    else if (a.label == "tag-tip" and a.output != "merge") "wrong_tag_selection"
    else if (a.label == "typed-list" and a.output != "head/main=base|head/release=base|tag/release=merge") "typed_listing_collided"
    else if (a.label == "tag-only-retention" and (a.remote.heads != List() or a.local.heads != List() or
      a.local.tags != List() or a.local.trackingHeads != List() or a.remote.reachable != 20 or a.remote.objects != 20 or
      a.local.reachable != 15 or a.local.objects != 15)) "tag_only_closure_not_retained"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 2 and
    rows[0].backend == "filesystem" and rows[1].backend == "ssh" and
    rows[0].attempts.mapList(a => a.label) == first.concat(last) and
    rows[1].attempts.mapList(a => a.label) == first.concat(ssh).concat(last) and
    results.length() == 2 and results.indices().forall(i => results[i].length() == rows[i].attempts.length() and
      results[i].indices().forall(j => verdictAccepted(results[i][j])))
  pure val empty: Snapshot = { heads: List("main=base", "release=base"), tags: List(),
    trackingHeads: List(), trackingTags: List(), receipts: List(), reachable: 5, objects: 5, damage: 0 }
  pure val sample: Attempt = { label: "prepare", code: 0, status: "", output: "merge", changed: false,
    remote: empty, local: { ...empty, tags: List("release=base"), trackingHeads: List("upstream/release=base") },
    sent: 0, received: 0, stateExists: true, manifestRoots: 1, savedKind: "tag", operations: List(),
    stagingAllowed: false, stagingPieces: 0, stagingManifests: 0, removedFiles: 0 }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, changed: true }) == "wrong_atomic_effect",
    verdict({ ...sample, remote: { ...empty, heads: List("main=merge") } }) == "tag_alias_or_adoption",
    verdict({ ...sample, manifestRoots: 2 }) == "lost_kind_identity",
    verdict({ ...sample, savedKind: "head" }) == "lost_kind_identity",
    verdict({ ...sample, remote: { ...empty, tags: List("release=merge") } }) == "early_tag_publication",
    verdict({ ...sample, label: "same-tip-rejected", code: 0, status: "" }) == "wrong_outcome"
  }
}
