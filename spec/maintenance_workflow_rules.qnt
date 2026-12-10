// Hardware-independent public maintenance observations. Page sizes/counters are
// observed, not golden output; key families and fixture row counts are declared
// independently. Hashes compare full raw inventories/files, not selected heads.
module maintenance_workflow_rules {
  type Attempt = { label: str, code: int, status: str, resultType: str, errorClass: str,
    errorTypes: List[str], stdoutBytes: int, keys: List[str], types: List[str], numbers: List[int], pathOutput: str,
    canonical: bool, sourceBefore: str, sourceAfter: str, bytesBefore: str, bytesAfter: str,
    sidecarBefore: str, sidecarAfter: str, destinationBefore: str, destinationAfter: str,
    cloneInventory: str, destinationFiles: List[str], sourceSize: int, cloneSize: int }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val statKeys = List("branch_pages", "commits", "dags", "datums", "depth", "entries", "heads", "index",
    "last_page_number", "last_txn_id", "leaf_pages", "map_size", "max_readers", "named_remotes",
    "nodes", "num_readers", "overflow_pages", "page_size", "push_receipts", "schema",
    "snapshot_txn_id", "tags", "tracking", "trees", "unknown_malformed")
  pure val families = Set("schema", "datums", "nodes", "dags", "trees", "commits", "heads",
    "tags", "index", "tracking", "named_remotes", "push_receipts", "unknown_malformed")
  pure val labels = List("check-source", "stats-json", "stats-text", "stats-small-map", "compact-new", "compact-empty",
    "stats-clone", "check-clone", "compact-occupied", "compact-file", "compact-self", "compact-source-alias", "compact-sidecar", "compact-sidecar-child",
    "compact-usage", "stats-usage", "missing-stats", "missing-compact", "stats-damaged", "compact-damaged",
    "binding-open-path", "binding-stats", "binding-busy-read", "binding-after-busy", "binding-foreign-repo",
    "binding-foreign-txn", "binding-closed-txn", "binding-readonly-write", "binding-wrong-txn",
    "binding-wrong-path", "binding-nul-path", "binding-closed-repo", "binding-retained-stats",
    "binding-wrong-repo", "binding-wrong-open", "binding-nul-open", "binding-open-bytes",
    "binding-uncommitted-stats", "binding-busy-write", "binding-compact", "gc", "stats-collected",
    "compact-collected", "drop-head", "drop-tracking", "gc-released", "stats-released", "compact-released",
    "check-source-released", "check-clone-released")
  pure val statistics = Set("stats-json", "stats-text", "stats-small-map", "stats-clone", "stats-damaged",
    "binding-stats", "binding-after-busy", "binding-retained-stats", "binding-uncommitted-stats", "stats-collected", "stats-released")
  pure val copies = Set("compact-new", "compact-empty", "binding-compact", "compact-collected", "compact-released")
  pure val checks = Set("check-source", "check-clone", "check-source-released", "check-clone-released")
  pure val mutations = Set("gc", "drop-head", "drop-tracking", "gc-released")
  pure val invalidState = Set("compact-occupied", "compact-file", "binding-busy-read", "binding-busy-write", "binding-readonly-write")
  pure val invalidArgument = Set("compact-self", "compact-source-alias", "compact-sidecar", "compact-sidecar-child",
    "binding-closed-txn", "binding-closed-repo")
  pure val usage = Set("compact-usage", "stats-usage")
  pure val typeErrors = Set("binding-wrong-txn", "binding-wrong-repo", "binding-wrong-path", "binding-wrong-open")
  pure val valueErrors = Set("binding-nul-path", "binding-nul-open")
  pure val threadErrors = Set("binding-foreign-repo", "binding-foreign-txn")
  pure def numbers(a: Attempt): str -> int = range(0, a.keys.length()).foldl(Map(),
    (out, i) => out.put(a.keys[i], a.numbers[i]))
  pure def status(a: Attempt): str =
    if (invalidState.contains(a.label)) "invalid_state"
    else if (invalidArgument.contains(a.label) or usage.contains(a.label)) "invalid_argument"
    else if (Set("missing-stats", "missing-compact").contains(a.label)) "not_found"
    else if (a.label == "compact-damaged") "integrity_error"
    else if (typeErrors.contains(a.label)) "TypeError"
    else if (valueErrors.contains(a.label)) "ValueError"
    else if (threadErrors.contains(a.label)) "RuntimeError"
    else ""
  pure def statsVerdict(a: Attempt): str = {
    if (a.resultType != "dict" or a.keys != statKeys or a.types != statKeys.mapList(_ => "int") or
        a.numbers.length() != statKeys.length()) "wrong_stats_shape"
    else {
      val s = numbers(a)
      val damaged = a.label == "stats-damaged"
      val collected = a.label == "stats-collected"
      val released = a.label == "stats-released"
      val uncommitted = a.label == "binding-uncommitted-stats"
      val datums = if (damaged or released) 0 else if (collected) 1 else if (uncommitted) 3 else 2
      val objectCount = if (damaged or released) 0 else 1
      if (not(a.numbers.indices().forall(i => a.numbers[i] >= 0)) or s.get("page_size") <= 0 or
          s.get("map_size") < s.get("page_size") or s.get("max_readers") <= 0 or
          s.get("num_readers") > s.get("max_readers") or s.get("depth") <= 0 or
          s.get("leaf_pages") <= 0 or
          (not(uncommitted) and s.get("snapshot_txn_id") > s.get("last_txn_id"))) "wrong_physical_stats"
      else if (s.get("entries") != families.fold(0, (out, family) => out + s.get(family))) "wrong_stats_total"
      else if (s.get("schema") != 1 or s.get("datums") != datums or s.get("nodes") != objectCount or
          s.get("dags") != objectCount or s.get("trees") != objectCount or s.get("commits") != objectCount or
          s.get("heads") != objectCount or s.get("tags") != 0 or s.get("index") != 0 or s.get("tracking") != (if (released) 0 else 1) or s.get("named_remotes") != 1 or
          s.get("push_receipts") != (if (damaged) 0 else 1) or s.get("unknown_malformed") != (if (damaged) 1 else 0)) "wrong_key_counts"
      else if (not(damaged) and not(released) and s.get("overflow_pages") <= 0) "missing_large_payload"
      else if (released and s.get("overflow_pages") != 0) "collected_payload_retained"
      else if (a.label == "stats-small-map" and s.get("map_size") != 67108864) "readonly_capacity_changed"
      else "ok"
    }
  }
  pure def checkVerdict(a: Attempt): str = {
    val released = Set("check-source-released", "check-clone-released").contains(a.label)
    val checkKeys = List("broken_reachable_edges", "broken_refs", "broken_unreachable_edges", "broken_unreachable_objects",
      "intact_unreachable_objects", "invalid_entries", "invalid_objects", "reachable_objects", "refs")
    if (a.resultType != "dict" or a.keys != checkKeys or a.types != checkKeys.mapList(_ => "int") or
      a.numbers != (if (released) List(0, 0, 0, 0, 0, 0, 0, 0, 0) else List(0, 0, 0, 0, 1, 0, 0, 5, 2))) "wrong_integrity_report"
    else "ok"
  }
  pure def verdict(a: Attempt): str = {
    val expectedStatus = status(a)
    val failed = expectedStatus != ""
    val binding = not(Set("stats-json", "stats-text", "stats-small-map", "compact-new", "compact-empty",
      "stats-clone", "compact-occupied", "compact-file", "compact-self", "compact-source-alias", "compact-sidecar", "compact-sidecar-child",
      "compact-usage", "stats-usage", "missing-stats", "missing-compact", "stats-damaged", "compact-damaged",
      "gc", "stats-collected", "compact-collected", "drop-head", "drop-tracking", "gc-released", "stats-released", "compact-released").contains(a.label))
    val expectedError = if (not(binding) or not(failed)) "" else
      if (typeErrors.contains(a.label) or valueErrors.contains(a.label) or threadErrors.contains(a.label)) expectedStatus else "Error"
    val expectedErrorTypes = if (expectedError == "") List() else
      if (expectedError == "Error") List("str", "int", "str") else List("str")
    if (not(labels.indices().exists(i => labels[i] == a.label))) "unknown_case"
    else if (a.status != expectedStatus or a.code != (if (usage.contains(a.label)) 2 else if (failed) 1 else 0)) "wrong_outcome"
    else if (a.errorClass != expectedError or a.errorTypes != expectedErrorTypes) "wrong_exception_boundary"
    else if (not(a.canonical)) "noncanonical_json"
    else if (a.sidecarBefore != a.sidecarAfter) "external_sidecar_changed"
    else if (mutations.contains(a.label) and (a.sourceBefore == a.sourceAfter or a.bytesBefore == a.bytesAfter)) "mutation_not_committed"
    else if (not(mutations.contains(a.label)) and (a.sourceBefore != a.sourceAfter or a.bytesBefore != a.bytesAfter)) "source_changed"
    else if (failed and (a.stdoutBytes != 0 or a.keys != List() or a.resultType != "NoneType" or
      a.destinationBefore != a.destinationAfter)) "failure_published_or_overwrote"
    else if (statistics.contains(a.label)) statsVerdict(a)
    else if (checks.contains(a.label)) checkVerdict(a)
    else if (copies.contains(a.label)) {
      if (a.cloneInventory != a.sourceBefore or a.cloneSize <= 0 or a.destinationFiles != List("data.mdb")) "wrong_compact_copy"
      else if (Set("compact-collected", "compact-released").contains(a.label) and a.cloneSize >= a.sourceSize) "no_physical_reclamation"
      else if (binding and a.resultType != "NoneType") "wrong_compact_result"
      else if (not(binding) and (a.keys != List("path") or a.types != List("str") or a.pathOutput != "DEST")) "wrong_compact_output"
      else "ok"
    }
    else if (Set("gc", "gc-released").contains(a.label) and (a.keys != List("removed") or
      a.types != List("int") or a.numbers != List(if (a.label == "gc") 1 else 5))) "wrong_gc_count"
    else if (a.label == "drop-head" and (a.keys != List("id", "name") or a.types != List("str", "str"))) "wrong_ref_delete_output"
    else if (a.label == "drop-tracking" and (a.keys != List("id", "name", "remote") or a.types != List("str", "str", "str"))) "wrong_ref_delete_output"
    else if (Set("binding-open-path", "binding-open-bytes").contains(a.label) and a.resultType != "PyCapsule") "wrong_open_handle"
    else "ok"
  }
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.foldl(List(), (out, a) => out.append(verdict(a)))
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool =
    rows.length() == 1 and rows[0].attempts.mapList(a => a.label) == labels and
      results.length() == 1 and results[0].length() == labels.length() and results[0].indices().forall(i => verdictAccepted(results[0][i]))

  pure val sample: Attempt = { label: "stats-json", code: 0, status: "", resultType: "dict", errorClass: "",
    errorTypes: List(), stdoutBytes: 0, keys: statKeys, types: statKeys.mapList(_ => "int"),
    numbers: List(0, 1, 1, 2, 1, 11, 1, 0, 1000, 3, 1, 67108864, 126, 1, 1, 1, 515, 4096, 1, 1, 3, 0, 1, 1, 0),
    pathOutput: "", canonical: true, sourceBefore: "raw", sourceAfter: "raw", bytesBefore: "bytes", bytesAfter: "bytes",
    sidecarBefore: "external", sidecarAfter: "external", destinationBefore: "", destinationAfter: "",
    cloneInventory: "", destinationFiles: List(), sourceSize: 3000000, cloneSize: 0 }
  pure val copied = { ...sample, label: "compact-new", keys: List("path"), types: List("str"), numbers: List(-1),
    pathOutput: "DEST", cloneInventory: "raw", destinationFiles: List("data.mdb"), cloneSize: 2100000 }
  pure val rejected = { ...sample, label: "compact-occupied", code: 1, status: "invalid_state", resultType: "NoneType",
    keys: List(), types: List(), numbers: List() }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, keys: List("entries") }) == "wrong_stats_shape",
    verdict({ ...sample, types: statKeys.mapList(_ => "bool") }) == "wrong_stats_shape",
    verdict({ ...sample, sourceAfter: "changed" }) == "source_changed",
    verdict({ ...sample, sidecarAfter: "changed" }) == "external_sidecar_changed",
    verdict({ ...sample, numbers: sample.numbers.replaceAt(3, 1).replaceAt(5, 10) }) == "wrong_key_counts",
    verdict({ ...sample, numbers: sample.numbers.replaceAt(20, 4) }) == "wrong_physical_stats",
    verdict(copied) == "ok",
    verdict({ ...copied, cloneInventory: "lost-metadata" }) == "wrong_compact_copy",
    verdict({ ...copied, destinationFiles: List("data.mdb", "unrelated") }) == "wrong_compact_copy",
    verdict({ ...copied, label: "compact-collected", cloneSize: 3000000 }) == "no_physical_reclamation",
    verdict(rejected) == "ok",
    verdict({ ...rejected, destinationAfter: "partial" }) == "failure_published_or_overwrote",
    verdict({ ...rejected, stdoutBytes: 5 }) == "failure_published_or_overwrote"
  }
}
