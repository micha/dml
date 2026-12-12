// Independent golden IDs/statuses: observations do not define the contract.
module guarded_refs_rules {
  type Attempt = { label: str, status: str, value: str }
  type Observation = { attempts: List[Attempt] }
  pure val base = "d371ef52cac51307726f79c02f367a56"
  pure val child = "964f70d29d2e06523c0fded8f1d94528"
  pure val tree = "3d59a6a9e972e506439764c073478164"
  pure val conflicts = Set("stale-check", "stale-before-target", "poisoned-commit",
    "all-guards-before-target", "batch-poisoned-commit", "unlisted-tracking", "definition-poisoned-commit")
  pure def status(label: str): str = if (conflicts.contains(label)) "invalid_state"
    else if (label == "invalid-remote-index") "invalid_argument"
    else if (Set("conversion-row", "conversion-sequence").contains(label)) "TypeError"
    else if (Set("conversion-target", "conversion-guard", "conversion-limit").contains(label)) "ValueError"
    else "ok"
  pure def value(label: str): str =
    if (label == "tree") tree
    else if (Set("base", "head-rolled-back", "tracking-head-rolled-back", "ack-tag", "bulk-last", "final-index", "final-bulk").contains(label)) base
    else if (Set("child", "head-tag-separated", "index-separated", "tracking-tag-rolled-back", "ack-head", "final-head").contains(label)) child
    else if (label == "definition-rolled-back") "66696c6573797374656d|41"
    else if (label == "new-definition") "66696c6573797374656d|42" else ""
  pure def accepted(a: Attempt): bool = a.status == status(a.label) and a.value == value(a.label)
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(a)) "pass" else "guarded_ref_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure val labels = List("open", "seed-writer", "tree", "base", "child", "absent", "check-absent", "create-head", "create-index", "create-tag",
    "create-definition", "seed-tracking", "seed-commit", "stale-writer", "stale-check", "check-not-poisoned", "stale-before-target", "poisoned-commit",
    "batch-writer", "tentative-head", "all-guards-before-target", "batch-poisoned-commit", "match-writer", "head-rolled-back", "head-tag-separated",
    "index-separated", "tracking-head-rolled-back", "tracking-tag-rolled-back", "matching-head", "matching-index", "atomic-ack", "match-commit",
    "definition-writer", "unlisted-tracking", "definition-poisoned-commit", "replace-writer", "definition-rolled-back", "ack-head", "ack-tag",
    "replace-all", "replace-commit", "bulk-writer", "pruned-head", "pruned-tag", "new-definition", "empty-ack", "bulk-256", "bulk-last",
    "conversion-row", "conversion-target", "conversion-guard", "conversion-limit", "conversion-sequence", "bulk-commit", "final-reader",
    "final-head", "final-index", "final-bulk", "invalid-remote-index", "final-abort", "close")
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, a) => out.append(a.label)) == labels
  pure val control: Attempt = { label: "all-guards-before-target", status: "invalid_state", value: "" }
  pure val controlsPass = accepted(control) and not(accepted({ ...control, status: "not_found" })) and
    not(accepted({ ...control, status: "ok" })) and not(accepted({ label: "head-rolled-back", status: "ok", value: child })) and
    not(accepted({ label: "definition-rolled-back", status: "ok", value: "66696c6573797374656d|42" }))
}
