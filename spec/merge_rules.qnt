// Expected results are declared from the fixture topology, never read from observations.
module merge_rules {
  type Attempt = { label: str, status: str, value: str }
  type Observation = { attempts: List[Attempt] }
  pure val noop = "noop|left|left|root|"
  pure val ff = "fast_forward|root|left|root|"
  pure val merged = "merged|left|joined|left,right|root"
  pure def status(label: str): str =
    if (Set("ff-reject", "strict-unrelated").contains(label)) "unsupported_profile"
    else if (label == "missing") "integrity_error"
    else if (Set("stale-before-missing", "stale-noop-apply", "index-apply").contains(label)) "conflict"
    else if (Set("stale-noop-poisoned", "index-poisoned").contains(label)) "invalid_state"
    else if (Set("read-apply", "closed-info").contains(label)) "invalid_argument"
    else if (label == "bad-flags") "TypeError"
    else if (Set("foreign-info", "foreign-close").contains(label)) "RuntimeError"
    else "ok"
  pure val values = Map(
    "noop-info" -> noop, "noop-apply" -> noop, "noop-ref" -> "left",
    "ff-info" -> ff, "ff-apply" -> ff, "ff-ref" -> "left",
    "merge-info" -> merged, "merge-apply" -> merged, "merge-ref" -> "joined",
    "strict-info" -> merged, "strict-apply" -> merged, "strict-ref" -> "joined",
    "stale-noop-info" -> "noop|root|root||", "detached-info" -> merged,
    "ff-reject" -> "ok", "strict-unrelated" -> "ok", "missing" -> "not_found",
    "stale-before-missing" -> "invalid_state", "read-apply" -> "invalid_argument",
    "stale-noop-apply" -> "invalid_state", "index-apply" -> "invalid_state",
    "closed-info" -> "invalid_argument")
  pure def value(label: str): str = if (values.keys().contains(label)) values.get(label) else ""
  pure def accepted(a: Attempt): bool = a.status == status(a.label) and a.value == value(a.label)
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(a)) "pass" else "merge_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure val labels = List(
    "noop-plan", "noop-info", "ff-plan", "ff-info", "merge-plan", "merge-info",
    "strict-plan", "strict-info", "stale-noop-plan", "stale-noop-info", "index-plan",
    "ff-reject", "strict-unrelated", "missing", "stale-before-missing", "bad-flags", "read-apply",
    "read-abort", "repo-close", "detached-info", "foreign-info", "foreign-close",
    "noop-apply", "noop-commit", "noop-ref", "ff-apply", "ff-commit", "ff-ref",
    "merge-apply", "merge-commit", "merge-ref", "strict-apply", "strict-commit", "strict-ref",
    "stale-noop-apply", "stale-noop-poisoned", "index-apply", "index-poisoned",
    "noop-close", "ff-close", "merge-close", "strict-close", "stale-noop-close", "index-close",
    "close-again", "closed-info", "final-close")
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, a) => out.append(a.label)) == labels
  pure val controlsPass = accepted({label: "merge-apply", status: "ok", value: merged}) and
    not(accepted({label: "merge-apply", status: "ok", value: "merged|left|joined|right,left|root"})) and
    not(accepted({label: "ff-reject", status: "ok", value: ff})) and
    not(accepted({label: "stale-before-missing", status: "integrity_error", value: "not_found"})) and
    not(accepted({label: "index-apply", status: "ok", value: ff}))
}
