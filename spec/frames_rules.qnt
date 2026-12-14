module frames_rules {
  import frames_histories.* from "frames_histories"
  type Attempt = {status: str, objects: int, tracking: int, remotes: int, refs: int, receipts: int}
  type Observation = {attempts: List[Attempt]}
  type Model = {mode: str, poisoned: bool, objects: int, tracking: int, remotes: int,
    pendingObjects: int, pendingTracking: int, pendingRemotes: int}
  pure val initial: Model = {mode: "none", poisoned: false, objects: 0, tracking: 0, remotes: 0,
    pendingObjects: 0, pendingTracking: 0, pendingRemotes: 0}
  pure def importStatus(m: Model, file: str): str =
    if (m.mode != "write" or m.poisoned) "invalid_state"
    else if (Set("null", "empty-path").contains(file)) "invalid_argument"
    else if (file == "missing") "storage_error"
    else if (Set("trailing", "bad-length").contains(file)) "invalid_bounds"
    else if (Set("bad-magic", "bad-version", "reserved").contains(file)) "invalid_header"
    else if (file == "wrong-id") "integrity_error"
    else if (file == "forward" or (file == "delta" and m.pendingObjects == 0)) "not_found"
    else "ok"
  pure def expectedStatus(m: Model, op: str, arg: str): str =
    if (op == "null_import") "invalid_state"
    else if (op == "import") importStatus(m, arg)
    else if (op == "commit" and m.poisoned) "invalid_state"
    else "ok"
  pure def advanceModel(m: Model, op: str, arg: str): Model = {
    val status = expectedStatus(m, op, arg)
    if (op == "begin") { ...m, mode: arg, poisoned: false,
      pendingObjects: m.objects, pendingTracking: m.tracking, pendingRemotes: m.remotes }
    else if (op == "abort" or (op == "commit" and status != "ok")) { ...m, mode: "none", poisoned: false }
    else if (op == "commit") { ...m, mode: "none", poisoned: false,
      objects: m.pendingObjects, tracking: m.pendingTracking, remotes: m.pendingRemotes }
    else if (op == "import" and m.mode == "write" and status != "ok") { ...m, poisoned: true }
    else if (op == "import" and status == "ok" and Set("full", "delta", "repeat").contains(arg))
      { ...m, pendingObjects: 3 }
    else if (op == "import" and status == "ok" and arg == "tree") { ...m, pendingObjects: 1 }
    else if (op == "define") { ...m, pendingRemotes: 1 }
    else if (op == "track") { ...m, pendingTracking: 1 }
    else m
  }
  pure def verdict(m: Model, op: str, arg: str, a: Attempt): str =
    if (a.status != expectedStatus(m, op, arg)) "status"
    else if (op == "stats" and (a.objects != m.pendingObjects or a.tracking != m.pendingTracking
      or a.remotes != m.pendingRemotes or a.refs != 0 or a.receipts != 0)) "atomic-state"
    else if (op != "stats" and (a.objects != -1 or a.tracking != -1 or a.remotes != -1 or a.refs != -1 or a.receipts != -1)) "unexpected-observation"
    else "pass"
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != requests.length()) List("missing-history")
    else range(0, requests.length()).foldl({model: initial, verdicts: List()}, (acc, i) => {
      val request = requests[i]
      {model: advanceModel(acc.model, request.op, request.args[0]),
       verdicts: acc.verdicts.append(verdict(acc.model, request.op, request.args[0], o.attempts[i]))}
    }).verdicts
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == requests.length()
  pure val good: Attempt = {status: "ok", objects: 0, tracking: 0, remotes: 0, refs: 0, receipts: 0}
  pure val controlsPass = verdict(initial, "stats", "-", good) == "pass"
    and verdict(initial, "stats", "-", {...good, objects: 1}) != "pass"
    and verdict(initial, "stats", "-", {...good, tracking: 1}) != "pass"
    and verdict(initial, "stats", "-", {...good, receipts: 1}) != "pass"
    and importStatus({...initial, mode: "write"}, "missing") == "storage_error"
    and importStatus({...initial, mode: "write", poisoned: true}, "missing") == "invalid_state"
    and advanceModel({...initial, mode: "write", poisoned: true, pendingObjects: 3}, "commit", "-").objects == 0
}
