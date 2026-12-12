// Native history cursor contract; neither ordering nor limits are inferred from observations.
module history_rules {
  type Attempt = { label: str, status: str, value: str }
  type Observation = { attempts: List[Attempt] }
  pure val firstRows = List("row|merge|tree|first,side", "row|first|tree|root", "row|root|tree|")
  pure val allRows = firstRows.append("row|side|tree|first")
  pure def status(label: str): str =
    if (Set("missing-next", "missing-again-next").contains(label)) "not_found"
    else if (Set("bad-mode", "bool-limit", "bad-txn").contains(label)) "TypeError"
    else if (Set("bad-limit", "huge-limit").contains(label)) "OverflowError"
    else if (label == "bad-root") "ValueError"
    else if (Set("live-abort", "live-commit", "foreign-next", "foreign-close").contains(label)) "RuntimeError"
    else if (label == "closed-next") "invalid_argument"
    else if (label == "finite-bound") "invalid_bounds" else "ok"
  pure val values = Map(
    "first-0-next" -> firstRows[0], "first-1-next" -> firstRows[1], "first-2-next" -> firstRows[2],
    "first-3-next" -> "end", "first-4-next" -> "end",
    "all-0-next" -> allRows[0], "all-1-next" -> allRows[1], "all-2-next" -> allRows[2],
    "all-3-next" -> allRows[3], "all-4-next" -> "end", "all-5-next" -> "end",
    "zero-0-next" -> "limit", "zero-1-next" -> "limit",
    "finite-0-next" -> allRows[0], "finite-1-next" -> allRows[1],
    "finite-2-next" -> "limit", "finite-3-next" -> "limit",
    "exact-0-next" -> allRows[0], "exact-1-next" -> allRows[1], "exact-2-next" -> allRows[2],
    "exact-3-next" -> allRows[3], "exact-4-next" -> "limit", "exact-5-next" -> "limit",
    "missing-next" -> "not_found|history.read", "missing-again-next" -> "not_found|history.read",
    "closed-next" -> "invalid_argument|history.arguments", "finite-bound" -> "invalid_bounds|history.bounds",
    "foreign-owned-next" -> allRows[0], "copied-row" -> allRows[0])
  pure def value(label: str): str = if (values.keys().contains(label)) values.get(label) else ""
  pure def accepted(a: Attempt): bool = a.status == status(a.label) and a.value == value(a.label)
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(a)) "pass" else "history_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure val labels = List(
    "first-open", "first-0-next", "first-1-next", "first-2-next", "first-3-next", "first-4-next", "live-abort", "live-commit", "foreign-next", "foreign-close", "first-close", "first-close-again", "closed-next",
    "all-open", "all-0-next", "all-1-next", "all-2-next", "all-3-next", "all-4-next", "all-5-next", "all-close", "all-close-again",
    "zero-open", "zero-0-next", "zero-1-next", "zero-close", "zero-close-again",
    "finite-open", "finite-0-next", "finite-1-next", "finite-2-next", "finite-3-next", "finite-close", "finite-close-again",
    "exact-open", "exact-0-next", "exact-1-next", "exact-2-next", "exact-3-next", "exact-4-next", "exact-5-next", "exact-close", "exact-close-again",
    "bad-mode", "bad-limit", "bool-limit", "huge-limit", "finite-bound", "bad-root", "bad-txn", "missing-open", "missing-next", "missing-again-next", "missing-close", "foreign-owned-next", "abort", "close", "copied-row")
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, a) => out.append(a.label)) == labels
  pure val controlsPass = accepted({label: "all-3-next", status: "ok", value: allRows[3]}) and
    not(accepted({label: "all-3-next", status: "ok", value: firstRows[1]})) and
    not(accepted({label: "exact-4-next", status: "ok", value: "end"})) and
    not(accepted({label: "missing-next", status: "ok", value: "end"}))
}
