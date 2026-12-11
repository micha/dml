// Public subprocess observations. Fixture merge has three disjoint five-record
// closures (15 pieces), one manifest, and declared known temps: 14 files/7 dirs/
// 87 bytes. Exact file inventories, not count-only effects, decide deletion.
module staging_workflow_rules {
  type Attempt = { label: str, code: int, status: str, stdoutBytes: int, keys: List[str],
    canonical: bool, nativeSame: bool, sidecarSame: bool, outsideSame: bool, stateSame: bool, changedRefs: List[str], refValues: List[str],
    lockSame: bool, markerSame: bool, removed: List[str], added: List[str], modified: List[str], remaining: List[str],
    present: bool, allowed: bool, issues: int, token: bool, nullToken: bool,
    pieceCount: int, pieceBytes: int, manifestCount: int, manifestBytes: int,
    temporaryFiles: int, temporaryDirectories: int, temporaryBytes: int,
    removedFiles: int, removedDirectories: int, removedBytes: int,
    profile: str, pathOutput: str, pieceKeys: List[str], manifestKeys: List[str], temporaryKeys: List[str],
    countTypes: List[str], issueKeys: List[List[str]], issuePaths: List[str], issueReasons: List[str], temporaryPaths: List[str],
    expectedPieceBytes: int, expectedManifestBytes: int, expectedFiles: List[str], outputId: bool }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val unsafeInspections = List("unknown-inspect", "nested-unknown-inspect", "malformed-name-inspect", "corrupt-piece-inspect", "corrupt-manifest-inspect", "hardlink-inspect", "link-inspect", "root-link-inspect")
  pure val unsafeCleanups = List("unknown-cleanup", "nested-unknown-cleanup", "malformed-name-cleanup", "corrupt-piece-cleanup", "corrupt-manifest-cleanup", "hardlink-cleanup", "link-cleanup", "root-link-cleanup")
  pure val first = List("prepare", "inspect", "inspect-text", "missing-guard", "missing-quiescence", "bad-token",
    "wrong-token", "changed-token", "reinspect", "cleanup", "empty-inspect", "empty-cleanup",
    "unexpected-state", "undefined-remote", "unexpected-runtime")
  pure val last = List("missing-repository", "no-native-inspect", "no-native-cleanup",
    "delete-fault-inspect", "delete-fault", "delete-fault-reinspect", "delete-fault-retry",
    "interrupt-inspect", "interrupt", "interrupt-reinspect", "interrupt-retry",
    "paused-push", "paused-inspect", "paused-cleanup", "resumed-push",
    "paused-fetch", "fetch-source-inspect", "fetch-source-cleanup", "resumed-fetch",
    "receipt-source-inspect", "receipt-source-cleanup", "historical-lookup",
    "ssh-prepare", "paused-ssh-push", "ssh-push-inspect", "ssh-push-cleanup", "resumed-ssh-push",
    "paused-ssh-fetch", "ssh-fetch-inspect", "ssh-fetch-cleanup", "resumed-ssh-fetch-recovered", "fresh-ssh-fetch")
  pure val labels = first.concat(range(0, unsafeInspections.length()).foldl(List(),
    (out, i) => out.concat(List(unsafeInspections[i], unsafeCleanups[i])))).concat(last)
  pure val usage = Set("missing-guard", "missing-quiescence", "bad-token", "unexpected-state", "unexpected-runtime")
  pure val stale = Set("wrong-token", "changed-token")
  pure val paused = Set("paused-push", "paused-fetch", "paused-ssh-push", "paused-ssh-fetch")
  pure val nativeWrites = Set("resumed-push", "resumed-fetch", "resumed-ssh-push", "resumed-ssh-fetch-recovered")
  pure val faults = Set("delete-fault", "interrupt")
  pure val deletes = Set("cleanup", "paused-cleanup", "fetch-source-cleanup", "receipt-source-cleanup",
    "empty-cleanup", "no-native-cleanup", "delete-fault-retry", "interrupt-retry", "ssh-push-cleanup", "ssh-fetch-cleanup")
  pure val sync = Set("prepare", "paused-push", "resumed-push", "paused-fetch", "resumed-fetch", "historical-lookup",
    "ssh-prepare", "paused-ssh-push", "resumed-ssh-push", "paused-ssh-fetch", "resumed-ssh-fetch-recovered", "fresh-ssh-fetch", "undefined-remote")
  pure val inspectKeys = List("cleanup_allowed", "issues", "manifests", "path", "pieces", "present", "profile", "temporary", "token")
  pure def unsafeInspect(a: Attempt): bool = unsafeInspections.indices().exists(i => a.label == unsafeInspections[i])
  pure def unsafeCleanup(a: Attempt): bool = unsafeCleanups.indices().exists(i => a.label == unsafeCleanups[i])
  pure def inspecting(a: Attempt): bool = Set("inspect", "reinspect", "empty-inspect", "paused-inspect", "fetch-source-inspect", "receipt-source-inspect",
    "no-native-inspect", "delete-fault-inspect", "delete-fault-reinspect", "interrupt-inspect", "interrupt-reinspect", "ssh-push-inspect", "ssh-fetch-inspect").contains(a.label) or unsafeInspect(a)
  pure def status(a: Attempt): str = if (usage.contains(a.label)) "invalid_argument"
    else if (stale.contains(a.label) or unsafeCleanup(a)) "invalid_state"
    else if (paused.contains(a.label)) "paused"
    else if (Set("missing-repository", "undefined-remote").contains(a.label)) "not_found"
    else if (a.label == "delete-fault") "storage_error"
    else if (a.label == "interrupt") "interrupted" else ""
  pure val temporaryPaths = List(".capture-abcdefgh", ".inventory-abcdefgh", ".manifest-abcdefgh",
    ".publish-abcdefgh", ".receive-abcdefgh", "manifests/.incoming-abcdefgh", "pieces/.incoming-abcdefgh")
  pure val issuePaths = Map("unknown-inspect" -> "keep", "nested-unknown-inspect" -> ".receive-abcdefgh/keep",
    "malformed-name-inspect" -> "pieces/not-a-digest", "corrupt-piece-inspect" -> "PIECE",
    "corrupt-manifest-inspect" -> "MANIFEST", "hardlink-inspect" -> "PIECE",
    "link-inspect" -> ".receive-abcdefgh", "root-link-inspect" -> ".")
  pure def issueReason(a: Attempt): bool = if (Set("link-inspect", "root-link-inspect").contains(a.label))
      a.issueReasons == List("symlink") or a.issueReasons == List("reparse")
    else a.issueReasons == List(if (a.label == "hardlink-inspect") "hardlink"
      else if (Set("corrupt-piece-inspect", "corrupt-manifest-inspect").contains(a.label)) "malformed" else "unexpected")
  pure val changedRefs = Map("resumed-push" -> List("remote:refs/heads/review"),
    "resumed-fetch" -> List("local:refs/remotes/upstream/heads/review"),
    "resumed-ssh-push" -> List("ssh-remote:refs/heads/review"),
    "resumed-ssh-fetch-recovered" -> List("ssh-local:refs/remotes/sshupstream/heads/review"))
  pure def verdict(a: Attempt): str = {
    val expected = status(a)
    if (not(labels.indices().exists(i => labels[i] == a.label))) "unknown_case"
    else if (a.status != expected or a.code != (if (usage.contains(a.label)) 2 else if (expected != "") 1 else 0)) "wrong_outcome"
    else if (not(a.canonical)) "noncanonical_json"
    else if (not(a.outsideSame)) "outside_changed"
    else if (a.nativeSame == nativeWrites.contains(a.label)) "wrong_native_effect"
    else if (a.changedRefs != (if (nativeWrites.contains(a.label)) changedRefs.get(a.label) else List()) or
      a.refValues != (if (nativeWrites.contains(a.label)) List("ROOT") else List())) "wrong_ref_publication"
    else if (not(sync.contains(a.label)) and (not(a.stateSame) or not(a.lockSame) or not(a.markerSame))) "admin_opened_native_or_changed_state"
    else if (not(sync.contains(a.label)) and not(deletes.contains(a.label)) and not(faults.contains(a.label)) and not(a.sidecarSame)) "readonly_or_rejection_changed_staging"
    else if (expected != "" and a.stdoutBytes != 0) "failure_success_output"
    else if (faults.contains(a.label) and (a.removed.length() != 1 or a.added != List() or a.modified != List() or a.remaining.length() != 15)) "unsafe_partial_failure"
    else if (inspecting(a) and (a.keys != inspectKeys or a.profile != "dml-external-staging-admin-v1" or a.pathOutput != "SIDECAR" or
      a.pieceKeys != List("bytes", "count") or a.manifestKeys != List("bytes", "count") or
      a.temporaryKeys != List("bytes", "directories", "files", "paths") or
      a.countTypes != List("int", "int", "int", "int", "int", "int", "int"))) "wrong_inspect_shape"
    else if (unsafeInspect(a) and (a.issueKeys != List(List("path", "reason")) or a.issuePaths != List(issuePaths.get(a.label)) or not(issueReason(a)))) "wrong_issue_report"
    else if (unsafeInspect(a) and (a.issues <= 0 or a.allowed or not(a.nullToken))) "unsafe_cleanup_authorized"
    else if (inspecting(a) and not(unsafeInspect(a)) and (a.issues != 0 or not(a.allowed) or not(a.token))) "clean_inspection_rejected"
    else if (Set("inspect", "reinspect").contains(a.label) and (not(a.present) or a.pieceCount != 15 or a.manifestCount != 1 or
      a.pieceBytes != a.expectedPieceBytes or a.manifestBytes != a.expectedManifestBytes or
      a.temporaryFiles != 14 or a.temporaryDirectories != 7 or a.temporaryBytes != 87 or a.temporaryPaths != temporaryPaths)) "wrong_inventory_totals"
    else if (a.label == "empty-inspect" and (a.pieceCount != 0 or a.pieceBytes != 0 or a.manifestCount != 0 or
      a.manifestBytes != 0 or a.temporaryFiles != 0 or a.temporaryDirectories != 0 or a.temporaryBytes != 0)) "cleanup_not_empty"
    else if (deletes.contains(a.label) and (a.keys != List("path", "removed_bytes", "removed_directories", "removed_files") or
      a.remaining != List() or a.added != List() or a.modified != List())) "cleanup_wrong_effect"
    else if (a.label == "cleanup" and (a.removed != a.expectedFiles or a.removedFiles != 30 or a.removedDirectories != 7 or
      a.removedBytes != a.expectedPieceBytes + a.expectedManifestBytes + 87)) "cleanup_not_exact"
    else if (Set("prepare", "resumed-push", "resumed-fetch", "historical-lookup", "ssh-prepare", "resumed-ssh-push", "resumed-ssh-fetch-recovered", "fresh-ssh-fetch").contains(a.label) and
      (a.keys != List("id") or not(a.outputId))) "wrong_selected_root"
    else if (a.label == "historical-lookup" and (not(a.stateSame) or not(a.sidecarSame))) "lookup_used_payload"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 1 and
    rows[0].attempts.mapList(a => a.label) == labels and results.length() == 1 and results[0].length() == labels.length() and
    results[0].indices().forall(i => verdictAccepted(results[0][i]))
  pure val sample: Attempt = { label: "empty-inspect", code: 0, status: "", stdoutBytes: 1, keys: inspectKeys,
    canonical: true, nativeSame: true, sidecarSame: true, outsideSame: true, stateSame: true, changedRefs: List(), refValues: List(),
    lockSame: true, markerSame: true, removed: List(), added: List(), modified: List(), remaining: List(),
    present: true, allowed: true, issues: 0, token: true, nullToken: false,
    pieceCount: 0, pieceBytes: 0, manifestCount: 0, manifestBytes: 0,
    temporaryFiles: 0, temporaryDirectories: 0, temporaryBytes: 0, removedFiles: 0, removedDirectories: 0,
    removedBytes: 0, profile: "dml-external-staging-admin-v1", pathOutput: "SIDECAR", pieceKeys: List("bytes", "count"), manifestKeys: List("bytes", "count"),
    temporaryKeys: List("bytes", "directories", "files", "paths"), countTypes: List("int", "int", "int", "int", "int", "int", "int"),
    issueKeys: List(), issuePaths: List(), issueReasons: List(), temporaryPaths: List(),
    expectedPieceBytes: 10, expectedManifestBytes: 20, expectedFiles: List(), outputId: false }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, nativeSame: false }) == "wrong_native_effect",
    verdict({ ...sample, lockSame: false }) == "admin_opened_native_or_changed_state",
    verdict({ ...sample, outsideSame: false }) == "outside_changed",
    verdict({ ...sample, sidecarSame: false }) == "readonly_or_rejection_changed_staging",
    verdict({ ...sample, label: "unknown-inspect", issues: 1, issueKeys: List(List("path", "reason")),
      issuePaths: List("keep"), issueReasons: List("unexpected") }) == "unsafe_cleanup_authorized",
    verdict({ ...sample, label: "changed-token", code: 1, status: "invalid_state" }) == "failure_success_output",
    verdict({ ...sample, label: "cleanup", keys: List("path", "removed_bytes", "removed_directories", "removed_files") }) == "cleanup_not_exact",
    verdict({ ...sample, label: "historical-lookup", keys: List("id"), outputId: true, stateSame: false }) == "lookup_used_payload"
  }
}
