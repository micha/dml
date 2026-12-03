module full_sync_protocol_rules {
  type Attempt = { mode: str, status: str, result: str }
  type Observation = { attempts: List[Attempt] }
  pure val modes = List("valid", "wrong-publish", "unknown-status", "truncated", "bad-close", "trailing", "nonzero",
    "native-reject", "reject-nonzero", "terminal-reject", "terminal-nonzero", "wrong-lookup",
    "wrong-tip", "wrong-selection", "corrupt-get", "s3-prefix-877", "s3-prefix-878", "s3-constructor-878")
  pure def expected(mode: str): str =
    if (Set("valid", "s3-prefix-877").contains(mode)) "ok"
    else if (Set("s3-prefix-878", "s3-constructor-878").contains(mode)) "invalid_argument"
    else if (Set("native-reject", "terminal-reject").contains(mode)) "invalid_state"
    else if (Set("wrong-lookup", "wrong-tip", "wrong-selection", "corrupt-get").contains(mode)) "transport_error"
    else "outcome_unknown"
  pure def verdict(a: Attempt): str =
    if (not(modes.indices().exists(i => modes[i] == a.mode))) "unknown-request"
    else if (a.status != expected(a.mode)) "wrong-authority"
    else if (a.result != (if (a.mode == "valid") "00000000000000000000000000000000"
      else if (a.mode == "s3-prefix-877") "1024" else "")) "wrong-result"
    else "pass"
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != modes.length()) List("missing-cases")
    else range(0, modes.length()).foldl(List(), (out, i) => out.append(
      if (o.attempts[i].mode != modes[i]) "wrong-request" else verdict(o.attempts[i])))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == modes.length()
  pure val controlsPass = all {
    not(verdictAccepted(verdict({ mode: "wrong-publish", status: "ok", result: "11111111111111111111111111111111" }))),
    not(verdictAccepted(verdict({ mode: "reject-nonzero", status: "invalid_state", result: "" }))),
    not(verdictAccepted(verdict({ mode: "corrupt-get", status: "ok", result: "4" }))),
  }
}
