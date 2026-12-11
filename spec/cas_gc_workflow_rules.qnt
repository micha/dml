// Separate application workflow: real CLI + executable CAS + native closure.
// Verdicts depend on selected fixture identities/scenarios, never observed status.
module cas_gc_workflow_rules {
  type Object = { key: str, size: int }
  type Attempt = { label: str, phase: str, code: int, status: str, canonical: bool,
    output: bool, resultKeys: List[str], before: List[Object], after: List[str],
    removedKeys: List[str], changedKeys: List[str], addedKeys: List[str],
    metadataPreserved: bool, localPreserved: bool, operations: List[str],
    liveCount: int, liveBytes: int, unreachableCount: int, unreachableBytes: int,
    profile: str, token: str, etag: str, collectible: bool, foreignKeys: List[str],
    foreignCount: int, foreignTruncated: bool, heads: int, tags: int, receipts: int,
    removed: int, removedBytes: int }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("missing-metadata", "filesystem-self-target", "unsupported-repository",
    "inspect-initial", "stale-token", "missing-selection", "missing-quiescence", "missing-guard",
    "bad-token", "mixed-inspection", "local-remote-flags", "cache-rejected", "unsupported-old-adapter",
    "foreign-inspect", "foreign-refused", "damaged-live-piece", "missing-live-piece", "damaged-live-manifest",
    "digest-valid-wrong-stream", "digest-valid-wrong-root", "digest-valid-missing-dependency",
    "pagination-duplicate", "pagination-reversed", "pagination-empty-truncated", "pagination-repeated-cursor",
    "pagination-bad-size", "pagination-cross-page-duplicate", "escaping-inspect", "escaping-refused",
    "metadata-drift", "metadata-disappeared", "drift-during-scan", "disappear-during-scan",
    "receipt-pins-deleted-head", "head-change-stale-token", "receipt-prune-releases", "delete-denied",
    "drift-after-first-delete", "drift-reinspection", "partial-sweep", "partial-reinspection", "collect-remainder", "post-collection", "empty-noop",
    "historical-lookup", "updated-shared-history", "live-shared-pieces-survive-prune", "collect-old-manifest",
    "inspect-before-unknown", "ambiguous-sweep", "ambiguous-reinspection", "empty-after-unknown",
    "inspect-before-close-loss", "close-loss", "close-loss-reinspection")
  pure val inspections = Set("inspect-initial", "foreign-inspect", "escaping-inspect", "receipt-pins-deleted-head",
    "receipt-prune-releases", "drift-reinspection", "partial-reinspection", "post-collection", "updated-shared-history",
    "live-shared-pieces-survive-prune", "inspect-before-unknown", "ambiguous-reinspection",
    "inspect-before-close-loss", "close-loss-reinspection")
  pure val usage = Set("missing-selection", "missing-quiescence", "missing-guard", "bad-token",
    "mixed-inspection", "local-remote-flags", "cache-rejected")
  pure val collected = Set("collect-remainder", "empty-noop", "collect-old-manifest", "empty-after-unknown")
  pure val ambiguous = Set("ambiguous-sweep", "close-loss")
  pure val foreign = Set("notes.txt", "pieces/ABC")
  pure val base = Set("base:2", "base:3", "base:4", "base:5", "base:6", "base:manifest")
  pure val side = Set("side:2", "side:3", "side:4", "side:5", "side:6", "side:manifest")
  pure val merged = base.exclude(Set("base:manifest")).union(side.exclude(Set("side:manifest")))
    .union(Set("merge:2", "merge:3", "merge:4", "merge:5", "merge:6", "merge:manifest"))
  pure def protected(phase: str): Set[str] =
    if (Set("initial", "pinned").contains(phase)) base.union(side)
    else if (Set("released", "collected").contains(phase)) base
    else if (phase == "updated") merged.union(Set("base:manifest")) else merged
  pure def objectKeys(rows: List[Object]): Set[str] = rows.foldl(Set(), (out, row) => out.union(Set(row.key)))
  pure def bytes(rows: List[Object]): int = rows.foldl(0, (out, row) => out + row.size)
  pure def garbage(row: Attempt): List[Object] = row.before.foldl(List(), (out, entry) => if (not(protected(row.phase).contains(entry.key)) and not(foreign.contains(entry.key))) out.append(entry) else out)
  pure def status(label: str): str =
    if (usage.contains(label)) "usage"
    else if (Set("missing-metadata", "metadata-disappeared").contains(label)) "not_found"
    else if (label == "filesystem-self-target") "invalid_argument"
    else if (Set("unsupported-repository", "unsupported-old-adapter").contains(label)) "unsupported_profile"
    else if (Set("stale-token", "foreign-refused", "escaping-refused", "metadata-drift", "drift-during-scan", "disappear-during-scan", "head-change-stale-token", "drift-after-first-delete").contains(label)) "invalid_state"
    else if (Set("damaged-live-piece", "missing-live-piece", "damaged-live-manifest", "digest-valid-wrong-stream", "digest-valid-wrong-root", "digest-valid-missing-dependency").contains(label)) "integrity_error"
    else if (Set("pagination-duplicate", "pagination-reversed", "pagination-empty-truncated", "pagination-repeated-cursor", "pagination-bad-size").contains(label)) "transport_error"
    else if (label == "pagination-cross-page-duplicate") "protocol_error"
    else if (Set("delete-denied", "partial-sweep").contains(label)) "write_rejected"
    else if (ambiguous.contains(label)) "outcome_unknown" else "ok"
  pure val inspectionKeys = List("collectible", "foreign_count", "foreign_keys", "foreign_keys_truncated",
    "heads", "live", "metadata_etag", "profile", "receipts", "tags", "token", "unreachable")
  pure def hasOperation(row: Attempt, name: str): bool = row.operations.indices().exists(i => row.operations[i] == name)
  pure def inspection(row: Attempt): bool = {
    val live = row.before.foldl(List(), (out, entry) => if (protected(row.phase).contains(entry.key)) out.append(entry) else out)
    val garbageRows = garbage(row)
    all { row.resultKeys == inspectionKeys, row.profile == "dml-cas-gc-v1", row.etag != "",
      row.liveCount == live.length(), row.liveBytes == bytes(live),
      row.unreachableCount == garbageRows.length(), row.unreachableBytes == bytes(garbageRows),
      row.heads == (if (row.phase == "initial") 2 else 1), row.tags == 0,
      row.receipts == (if (Set("initial", "pinned", "updated").contains(row.phase)) 2 else 1),
      row.foreignCount == (if (row.label == "foreign-inspect") 2 else if (row.label == "escaping-inspect") 1 else 0),
      row.foreignKeys == (if (row.label == "foreign-inspect") List("notes.txt", "pieces/ABC") else if (row.label == "escaping-inspect") List("../foreign") else List()),
      not(row.foreignTruncated),
      row.collectible == not(Set("foreign-inspect", "escaping-inspect").contains(row.label)),
      (row.token != "") == row.collectible,
      not(hasOperation(row, "delete_object")),
      hasOperation(row, "list_page"),
    }
  }
  pure def removed(row: Attempt): Set[str] =
    if (collected.contains(row.label) or ambiguous.contains(row.label)) objectKeys(garbage(row))
    else if (Set("partial-sweep", "drift-after-first-delete").contains(row.label)) Set(garbage(row)[0].key) else Set()
  pure def verdict(row: Attempt): str = if (all {
    row.status == status(row.label), row.code == (if (usage.contains(row.label)) 2 else if (status(row.label) == "ok") 0 else 1),
    row.canonical, row.localPreserved, row.changedKeys == List(), row.addedKeys == List(),
    row.metadataPreserved == not(Set("drift-during-scan", "disappear-during-scan", "drift-after-first-delete").contains(row.label)),
    row.removedKeys.foldl(Set(), (out, key) => out.union(Set(key))) == removed(row),
    row.after.foldl(Set(), (out, key) => out.union(Set(key))) == objectKeys(row.before).exclude(removed(row)),
    row.output == (status(row.label) == "ok"),
    if (inspections.contains(row.label)) inspection(row) else true,
    if (collected.contains(row.label)) all {
      row.resultKeys == List("metadata_etag", "removed", "removed_bytes"), row.etag != "",
      row.removed == garbage(row).length(), row.removedBytes == bytes(garbage(row)),
    } else true,
    if (not(collected.contains(row.label)) and not(ambiguous.contains(row.label)) and not(Set("partial-sweep", "drift-after-first-delete", "delete-denied").contains(row.label)))
      not(hasOperation(row, "delete_object")) else true,
    if (row.label == "historical-lookup") row.resultKeys == List("id") and not(hasOperation(row, "list_page")) else true,
    if (ambiguous.contains(row.label) or Set("partial-sweep", "drift-after-first-delete").contains(row.label)) hasOperation(row, "delete_object") else true,
    if (usage.contains(row.label) or row.label == "filesystem-self-target") row.operations == List() else true,
  }) "pass" else "cas_gc_contract"
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append(row.label)) == labels
  pure val control: Attempt = { label: "empty-noop", phase: "collected", code: 0, status: "ok",
    canonical: true, output: true, resultKeys: List("metadata_etag", "removed", "removed_bytes"),
    before: List({key:"base:2",size:25}), after: List("base:2"), removedKeys: List(),
    changedKeys: List(), addedKeys: List(), metadataPreserved: true, localPreserved: true,
    operations: List("capabilities", "get_metadata", "list_page", "get", "get_metadata", "close"),
    liveCount: -1, liveBytes: -1, unreachableCount: -1, unreachableBytes: -1,
    profile: "", token: "", etag: "quoted-etag", collectible: false, foreignKeys: List(),
    foreignCount: -1, foreignTruncated: false, heads: -1, tags: -1, receipts: -1, removed: 0, removedBytes: 0 }
  pure val selfControl = { ...control, label: "filesystem-self-target", code: 1,
    status: "invalid_argument", output: false, resultKeys: List(), operations: List() }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict(selfControl) == "pass",
    verdict({ ...selfControl, status: "ok", code: 0, output: true }) != "pass",
    verdict({ ...selfControl, operations: List("get_metadata") }) != "pass",
    verdict({ ...selfControl, localPreserved: false }) != "pass",
    verdict({...control, removedKeys: List("base:2"), after: List()}) != "pass",
    verdict({...control, removed: 1}) != "pass",
    verdict({...control, removedBytes: 25}) != "pass",
    verdict({...control, metadataPreserved: false}) != "pass",
    verdict({...control, localPreserved: false}) != "pass",
    verdict({...control, addedKeys: List("foreign")}) != "pass",
    verdict({...control, label: "ambiguous-sweep", status: "outcome_unknown", code: 1}) != "pass",
  }
}
