// M5 workflow oracle: live Python observations, not implementation assertions.
module state_cleanup_workflow_rules {
  type Attempt = { label: str, status: str, classification: str, gone: bool,
    nativeSame: bool, foreignSame: bool, endpointCalls: int }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val labels = List("single-prepared", "single-no-ack", "single-discard",
    "batch-prepared", "batch-no-ack", "batch-discard", "single-completed", "single-cleanup",
    "batch-completed", "batch-cleanup", "pre-mutation-failed", "failed-cleanup",
    "unknown-inspect", "unknown-no-ack", "unknown-discard", "stale-token", "fresh-token",
    "foreign-inspect", "foreign-cleanup", "corrupt-inspect", "readonly-dag", "readonly-merge",
    "readonly-gc", "readonly-push", "readonly-fetch", "readonly-receipt")
  pure val rejected = Set("single-no-ack", "batch-no-ack", "unknown-no-ack", "stale-token",
    "foreign-cleanup", "readonly-dag", "readonly-merge", "readonly-gc", "readonly-push",
    "readonly-fetch", "readonly-receipt")
  pure val removed = Set("single-discard", "batch-discard", "single-cleanup", "batch-cleanup",
    "failed-cleanup", "unknown-discard", "fresh-token")
  pure def expectedClass(label: str): str =
    if (Set("single-completed", "single-cleanup", "batch-completed", "batch-cleanup").contains(label)) "completed"
    else if (Set("pre-mutation-failed", "failed-cleanup").contains(label)) "pre_mutation_failed"
    else if (Set("unknown-inspect", "unknown-no-ack", "unknown-discard").contains(label)) "outcome_unknown"
    else if (Set("foreign-inspect", "foreign-cleanup", "corrupt-inspect").contains(label)) "corrupt_or_foreign"
    else if (Set("readonly-dag", "readonly-merge", "readonly-gc", "readonly-push", "readonly-fetch", "readonly-receipt").contains(label)) "" else "paused"
  pure def verdict(a: Attempt): str =
    if (not(labels.indices().exists(i => labels[i] == a.label))) "unknown_case"
    else if (a.status != (if (rejected.contains(a.label)) "invalid_state" else "")) "wrong_status"
    else if (a.classification != expectedClass(a.label)) "wrong_classification"
    else if (a.gone != removed.contains(a.label)) "wrong_removal"
    else if (not(a.nativeSame) or not(a.foreignSame)) "changed_unowned_data"
    else if (a.endpointCalls != 0) "unexpected_remote_execution" else "ok"
  pure def historyVerdicts(row: Observation): List[str] = row.attempts.mapList(verdict)
  pure def verdictAccepted(value: str): bool = value == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool = rows.length() == 1 and
    rows[0].attempts.mapList(a => a.label) == labels and results.length() == 1 and
    results[0].length() == labels.length() and results[0].indices().forall(i => verdictAccepted(results[0][i]))
  pure val sample: Attempt = { label: "single-prepared", status: "", classification: "paused",
    gone: false, nativeSame: true, foreignSame: true, endpointCalls: 0 }
  pure val controlsPass = and {
    verdict(sample) == "ok",
    verdict({ ...sample, classification: "completed" }) == "wrong_classification",
    verdict({ ...sample, label: "unknown-no-ack", classification: "outcome_unknown" }) == "wrong_status",
    verdict({ ...sample, gone: true }) == "wrong_removal",
    verdict({ ...sample, nativeSame: false }) == "changed_unowned_data",
    verdict({ ...sample, foreignSame: false }) == "changed_unowned_data",
    verdict({ ...sample, endpointCalls: 1 }) == "unexpected_remote_execution"
  }
}
