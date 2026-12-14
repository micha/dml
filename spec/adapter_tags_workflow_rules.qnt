// M4 executable adapter observations, independent expected behavior and closed
// coverage. Separate from core one-call replay. Faults are fixture-only.
module adapter_tags_workflow_rules {
  type Remote = { heads: List[str], tags: List[str], receipts: List[str] }
  type Snapshot = { heads: List[str], tags: List[str], trackingHeads: List[str],
    trackingTags: List[str], receipts: List[str], reachable: int, objects: int, damage: int }
  type Attempt = { label: str, backend: str, code: int, status: str, output: str, operations: List[str],
    stateExists: bool, cacheExists: bool, savedKind: str, selectedRoots: int,
    remoteChanged: bool, localChanged: bool, remote: Remote, local: Snapshot, piecePuts: int }
  type Observation = { backend: str, attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val common = List("tag-prepare", "tag-paused", "tag-resume-no-source", "same-tip-rejected-prepare",
    "same-tip-rejected", "head-tip", "tag-tip", "typed-list", "fetch-paused", "fetch-resume", "stale-fetch",
    "dedup-prepare", "dedup-push", "concurrent-prepare", "concurrent-push", "concurrent-fetch-paused", "concurrent-fetch-stale",
    "wrong-root-artifact-rejected", "collision-prepare", "kind-collision",
    "nonabsent-before-launch", "bad-name-before-launch", "bad-source-before-launch",
    "bad-operation-before-launch", "bad-kind-before-launch")
  pure val ending = List("corrupt-selected-source", "unknown-prepare", "lost-reply", "historical-lookup",
    "historical-resume", "tracking-tag-only-retention")
  pure def labels(backend: str): List[str] = List("head-prepare-negotiated")
    .concat(if (backend == "testcas") List("head-push") else List())
    .concat(common).concat(if (backend == "testnative") List("old-capabilities", "old-capabilities-fetch", "malformed-capabilities", "failed-close")
      else List("failed-close", "old-layout-prepare", "old-layout")).concat(ending)
  pure def status(label: str): str =
    if (Set("tag-paused", "fetch-paused", "concurrent-fetch-paused").contains(label)) "paused"
    else if (Set("same-tip-rejected", "stale-fetch", "kind-collision", "concurrent-fetch-stale").contains(label)) "invalid_state"
    else if (Set("wrong-root-artifact-rejected", "corrupt-selected-source").contains(label)) "integrity_error"
    else if (Set("nonabsent-before-launch", "bad-name-before-launch", "bad-source-before-launch", "bad-operation-before-launch", "bad-kind-before-launch").contains(label)) "invalid_argument"
    else if (Set("old-capabilities", "old-capabilities-fetch", "malformed-capabilities", "old-layout").contains(label)) "unsupported_profile"
    else if (label == "failed-close") "transport_error"
    else if (label == "lost-reply") "outcome_unknown" else ""
  pure def verdict(a: Attempt): str = {
    val expected = status(a.label)
    val usage = Set("nonabsent-before-launch", "bad-name-before-launch", "bad-source-before-launch", "bad-operation-before-launch", "bad-kind-before-launch").contains(a.label)
    val noState = usage or Set("old-capabilities", "old-capabilities-fetch", "malformed-capabilities", "failed-close").contains(a.label)
    if (a.status != expected or a.code != (if (usage) 2 else if (expected == "") 0 else 1)) "wrong_outcome"
    else if (expected != "" and a.output != "") "failure_success_output"
    else if (a.remoteChanged != Set("head-push", "tag-resume-no-source", "dedup-push", "concurrent-push", "lost-reply").contains(a.label)) "wrong_remote_atomic_effect"
    else if (a.localChanged != (a.label == "fetch-resume")) "wrong_local_atomic_effect"
    else if (a.local.damage != 0) "damaged_local_store"
    else if (a.cacheExists) "negotiation_created_cache"
    else if (noState and a.stateExists) "unsupported_or_invalid_created_state"
    else if (usage and a.operations != List()) "invalid_launched_adapter"
    else if (Set("head-prepare-negotiated", "tag-prepare", "old-layout-prepare", "old-capabilities", "old-capabilities-fetch", "malformed-capabilities", "failed-close").contains(a.label) and
      a.operations.indices().exists(i => not(Set("capabilities", "close").contains(a.operations[i])))) "prepare_not_readonly"
    else if (a.operations.indices().exists(i => Set("list_page", "delete_object").contains(a.operations[i]))) "routine_sync_used_gc_io"
    else if (a.label == "tag-prepare" and (not(a.stateExists) or a.savedKind != "tag" or a.selectedRoots != 1)) "lost_kind_identity"
    else if (a.label == "head-prepare-negotiated" and (a.savedKind != "head" or a.selectedRoots != 1)) "head_artifact_retyped"
    else if (a.label == "tag-paused" and (a.piecePuts != (if (a.backend == "testcas") 0 else 1) or a.remote.tags != List())) "early_tag_or_wrong_budget"
    else if (a.label == "tag-resume-no-source" and a.remote.tags != List("release=merge")) "wrong_tag_publication"
    else if (a.label == "head-tip" and a.output != "base") "head_tag_alias"
    else if (a.label == "tag-tip" and a.output != "merge") "wrong_tag_tip"
    else if (a.label == "typed-list" and a.output != "head/release=base|tag/release=merge") "typed_listing_alias"
    else if (a.label == "fetch-paused" and a.local.trackingTags != List()) "early_tracking_publication"
    else if (a.label == "fetch-resume" and (a.local.trackingTags != List("upstream/release=merge") or a.local.objects != 15)) "wrong_tracking_receive"
    else if (a.label == "concurrent-fetch-paused" and (a.local.trackingTags != List("upstream/release=merge") or a.local.objects != 15)) "early_concurrent_tracking"
    else if (a.label == "concurrent-fetch-stale" and (a.local.trackingTags != List("upstream/moving=side", "upstream/release=merge") or a.local.objects != 15)) "tracking_cas_clobbered"
    else if (a.label != "tracking-tag-only-retention" and (a.local.heads != List("release=base") or
      a.local.tags != List("release=base") or a.local.trackingHeads != List("upstream/release=base"))) "tag_fetch_adopted_or_aliased"
    else if (a.label == "dedup-push" and (a.piecePuts != 0 or a.remote.tags != List("copy=merge", "release=merge"))) "dedup_or_tag_namespace_failed"
    else if (Set("historical-lookup", "historical-resume").contains(a.label) and
      (a.output != "merge" or a.operations.indices().exists(i => not(Set("capabilities", "get_metadata", "lookup", "close").contains(a.operations[i]))))) "historical_recovery_not_exact_metadata_only"
    else if (a.label == "tracking-tag-only-retention" and (a.local.heads != List() or a.local.tags != List() or
      a.local.trackingHeads != List() or a.local.trackingTags != List("upstream/moving=side", "upstream/release=merge") or a.local.objects != 15 or a.local.reachable != 15)) "tag_only_closure_not_retained"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 2 and
    rows[0].backend == "testnative" and rows[1].backend == "testcas" and results.length() == 2 and
    rows.indices().forall(i => rows[i].attempts.mapList(a => a.label) == labels(rows[i].backend) and
      results[i].length() == rows[i].attempts.length() and results[i].indices().forall(j => verdictAccepted(results[i][j])))
  pure val empty: Snapshot = { heads: List("release=base"), tags: List("release=base"),
    trackingHeads: List("upstream/release=base"), trackingTags: List(), receipts: List(), reachable: 5, objects: 5, damage: 0 }
  pure val sample: Attempt = { label: "tag-prepare", backend: "testnative", code: 0, status: "", output: "merge",
    operations: List("capabilities", "close"), stateExists: true, cacheExists: false,
    savedKind: "tag", selectedRoots: 1, remoteChanged: false, localChanged: false,
    remote: { heads: List("release=base"), tags: List(), receipts: List() }, local: empty, piecePuts: 0 }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, remoteChanged: true }) == "wrong_remote_atomic_effect",
    verdict({ ...sample, operations: List("capabilities", "put", "close") }) == "prepare_not_readonly",
    verdict({ ...sample, savedKind: "head" }) == "lost_kind_identity",
    verdict({ ...sample, selectedRoots: 2 }) == "lost_kind_identity",
    verdict({ ...sample, label: "same-tip-rejected", code: 0 }) == "wrong_outcome",
    verdict({ ...sample, localChanged: true }) == "wrong_local_atomic_effect",
    verdict({ ...sample, local: { ...empty, tags: List() } }) == "tag_fetch_adopted_or_aliased"
  }
}
