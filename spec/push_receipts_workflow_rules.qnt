// Application workflows are separate from one-call native replay. Token aliases
// are independently constructed exact bytes from saved INPUT intents, not output.
module push_receipts_workflow_rules {
  type Attempt = { label: str, backend: str, scenario: str, code: int, status: str, output: List[str], canonical: bool,
    changed: bool, bytesChanged: bool, stateChanged: bool, publishedChanged: bool,
    heads: List[str], tracking: List[str], remotes: List[str], extra: List[str],
    removed: List[str], added: List[str], modified: List[str], filesChanged: List[str],
    metadataBefore: int, metadataAfter: int, statePathsChanged: List[str],
    stateLifecycle: str, lifecycleValid: bool }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure val backends = List("filesystem", "ssh", "testrepo", "testnative", "testcas")
  pure val firstRow = List("created_at=epoch", "operation_id=first", "profile=dml-push-receipt-v1", "roots[0]=base",
    "stream_sha256=stream-base", "token=token-first", "updates[0].expected=null", "updates[0].kind=head",
    "updates[0].name=review", "updates[0].op=put", "updates[0].target=base", "updates_sha256=updates-first")
  pure val listRow = List("[0].created_at=epoch", "[0].operation_id=first", "[0].profile=dml-push-receipt-v1", "[0].roots[0]=base",
    "[0].stream_sha256=stream-base", "[0].token=token-first", "[0].updates[0].expected=null", "[0].updates[0].kind=head",
    "[0].updates[0].name=review", "[0].updates[0].op=put", "[0].updates[0].target=base", "[0].updates_sha256=updates-first")
  pure val neighborRow = List("created_at=epoch", "operation_id=neighbor", "profile=dml-push-receipt-v1", "roots[0]=base",
    "stream_sha256=stream-base", "token=token-neighbor", "updates[0].expected=base", "updates[0].kind=head",
    "updates[0].name=review", "updates[0].op=put", "updates[0].target=base", "updates_sha256=updates-neighbor")
  pure def labels(backend: str): List[str] = List("push")
    .concat(if (Set("testrepo", "testnative").contains(backend)) List("unsupported-list", "unsupported-inspect", "unsupported-prune") else List())
    .concat(List("list", "inspect"))
    .concat(if (Set("filesystem", "ssh", "testnative").contains(backend)) List("local-inspect") else List())
    .concat(List("stale", "unguarded", "bad-token", "push-neighbor"))
    .concat(if (backend == "testcas") List("concurrent") else List())
    .concat(if (Set("testrepo", "testcas").contains(backend)) List("unknown-before", "recover-before", "unknown") else List("prune"))
    .concat(List("absent", "repeat", "lookup", "retry", "neighbor"))
    .concat(if (backend == "testcas") List("push-capacity", "capacity-prune", "push-capacity-reclaimed", "push-history-unretained", "release", "push-after-prune", "gc-live-damage") else List())
  pure def status(label: str): str = if (Set("unsupported-list", "unsupported-inspect", "unsupported-prune").contains(label)) "unsupported_profile"
    else if (label == "stale") "invalid_state"
    else if (Set("unguarded", "bad-token").contains(label)) "invalid_argument"
    else if (Set("unknown", "unknown-before").contains(label)) "outcome_unknown"
    else if (label == "concurrent") "conflict"
    else if (label == "push-capacity") "invalid_bounds"
    else if (label == "gc-live-damage") "integrity_error"
    else if (Set("absent", "repeat", "lookup", "retry").contains(label)) "not_found"
    else ""
  pure def output(label: str): List[str] = if (status(label) != "") List()
    else if (label == "list") listRow
    else if (Set("inspect", "local-inspect", "recover-before").contains(label)) firstRow
    else if (label == "neighbor") neighborRow
    else if (label == "prune") List("operation_id=first")
    else if (label == "release") List("operation_id=historical")
    else if (label == "capacity-prune") List("operation_id=bulk0000")
    else if (Set("push-history-unretained", "push-after-prune").contains(label)) List("id=merge")
    else List("id=base")
  pure def accepted(attempt: Attempt): bool = {
    val backend = attempt.backend
    val label = attempt.scenario
    all {
      backends.foldl(false, (found, choice) => found or choice == backend),
      labels(backend).foldl(false, (found, choice) => found or choice == label),
      attempt.status == (if (backend == "testcas" and label == "retry") "invalid_state" else status(label)),
      attempt.code == (if (Set("unguarded", "bad-token").contains(label)) 2
        else if (status(label) == "") 0 else 1),
      attempt.output == output(label).mapList(textField =>
        if (backend != "testcas") textField
        else if (textField == "stream_sha256=stream-base") "stream_sha256=null"
        else if (textField == "[0].stream_sha256=stream-base") "[0].stream_sha256=null" else textField),
      attempt.canonical, attempt.lifecycleValid,
      // A failed explicit retry cannot undo a previously completed local
      // integration or rewrite its terminal evidence after receipt pruning.
      not(attempt.stateChanged),
      attempt.statePathsChanged == List(),
      attempt.stateLifecycle == (if (Set("lookup", "retry").contains(label)) "completed" else ""),
      if (Set("list", "inspect", "local-inspect", "stale", "unguarded", "bad-token", "absent", "repeat", "lookup", "retry", "neighbor", "push-after-prune", "gc-live-damage", "push-capacity", "unknown-before", "recover-before", "unsupported-list", "unsupported-inspect", "unsupported-prune").contains(label))
        not(attempt.changed) and not(attempt.bytesChanged) and not(attempt.publishedChanged) and
          attempt.removed == List() and attempt.added == List() and attempt.modified == List() and attempt.filesChanged == List() else true,
      if (label == "push-history-unretained") all {
        attempt.publishedChanged, attempt.added == List("receipts/candidate"),
        attempt.removed == List(), attempt.modified == List("heads/review", "packs"),
        attempt.filesChanged.length() == 1,
      } else true,
      if (label == "concurrent") all { attempt.publishedChanged, attempt.added == List("receipts/concurrent"),
        attempt.removed == List(), attempt.modified == List(), attempt.filesChanged == List() } else true,
      if (Set("prune", "release", "unknown", "capacity-prune").contains(label)) all {
        if (Set("filesystem", "ssh", "testnative").contains(backend)) attempt.changed
          else attempt.publishedChanged and attempt.metadataAfter < attempt.metadataBefore,
        attempt.removed == (if (label == "release") List("receipts/historical=token-historical")
          else if (label == "capacity-prune") List("receipts/bulk0000=token-bulk") else List("receipts/first=token-first")),
        attempt.added == List(), attempt.modified == List(), attempt.filesChanged == List(),
      } else true,
    }
  }
  pure val order = backends.foldl(List(), (out, backend) => labels(backend).foldl(out, (rows, label) => rows.append((backend, label))))
  pure def verdict(row: Attempt): str = if (accepted(row)) "pass" else "receipt_contract"
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append((row.backend, row.scenario))) == order
  pure val control: Attempt = { label: "control", backend: "filesystem", scenario: "absent", code: 1, status: "not_found", output: List(),
    canonical: true, changed: false, bytesChanged: false, stateChanged: false, publishedChanged: false,
    heads: List(), tracking: List(), remotes: List(), extra: List(),
    removed: List(), added: List(), modified: List(), filesChanged: List(), metadataBefore: 0, metadataAfter: 0,
    statePathsChanged: List(), stateLifecycle: "", lifecycleValid: true }
  pure val retryControl = { ...control, scenario: "retry", stateLifecycle: "completed" }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict(retryControl) == "pass",
    verdict({ ...retryControl, backend: "testcas", status: "invalid_state" }) == "pass",
    verdict({ ...retryControl, backend: "testcas", status: "not_found" }) != "pass",
    verdict({ ...control, backend: "testcas", scenario: "gc-live-damage", status: "integrity_error" }) == "pass",
    verdict({ ...control, backend: "testcas", scenario: "gc-live-damage", status: "not_found" }) != "pass",
    verdict({ ...retryControl, statePathsChanged: List("intent.json", "lifecycle.json") }) != "pass",
    verdict({ ...retryControl, stateLifecycle: "pre_mutation_failed" }) != "pass",
    verdict({ ...retryControl, lifecycleValid: false }) != "pass",
    verdict({ ...retryControl, scenario: "lookup", stateChanged: true,
      statePathsChanged: List("completed.json") }) != "pass",
    verdict({ ...control, scenario: "lookup", stateLifecycle: "completed" }) == "pass",
    verdict({ ...control, status: "", code: 0, output: List("id=base") }) != "pass",
    verdict({ ...control, scenario: "lookup", status: "", code: 0, output: List("id=base") }) != "pass",
    verdict({ ...control, scenario: "stale", status: "invalid_state", changed: true }) != "pass",
    verdict({ ...control, scenario: "prune", status: "", code: 0, output: List("operation_id=first") }) != "pass",
    verdict({ ...control, scenario: "inspect", status: "", code: 0, output: List("token=blind") }) != "pass",
    verdict({ ...control, scenario: "prune", status: "", code: 0, output: List("operation_id=first"), changed: true,
      removed: List("receipts/first=token-first"), modified: List("refs/heads/review") }) != "pass",
    verdict({ ...control, scenario: "prune", status: "", code: 0, output: List("operation_id=first"), changed: true,
      removed: List("receipts/first=token-first", "receipts/neighbor=token-neighbor") }) != "pass",
  }
}
