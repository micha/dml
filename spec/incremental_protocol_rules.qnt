module incremental_protocol_rules {
  type Attempt = { mode: str, status: str, published: bool, unchanged: bool, batch: List[bool], heads: List[str] }
  type Observation = { attempts: List[Attempt] }
  pure val modes = List("lying-inventory", "missing-after-probe", "corrupt-after-probe", "typed-row", "thin-native",
    "second-parent", "divergent", "cache-filesystem-fetch", "m1-capability", "m1-manifest", "inventory-ack", "inventory-bad-ack", "inventory-truncated", "inventory-nonzero", "ssh-features", "ssh-fallback")
  pure def verdict(a: Attempt): str = {
    val expected = if (Set("inventory-ack", "second-parent", "ssh-features").contains(a.mode)) "ok"
      else if (a.mode == "divergent") "invalid_state"
      else if (a.mode == "cache-filesystem-fetch") "invalid_argument"
      else if (Set("m1-capability", "ssh-fallback").contains(a.mode)) "unsupported_profile"
      else if (a.mode == "inventory-bad-ack") "protocol_error"
      else if (Set("inventory-truncated", "inventory-nonzero").contains(a.mode)) "transport_error"
      else if (a.mode == "thin-native") "invalid_payload" else "integrity_error"
    if (a.status != expected) "status"
    else if (Set("ssh-features", "ssh-fallback").contains(a.mode) and a.batch != List(true, false)) "batch-order"
    else if (a.heads != (if (a.mode == "ssh-features") List("review:33333333333333333333333333333333") else List())) "heads"
    else if (a.published != (a.mode == "second-parent")) "inventory-authorized-publication"
    else if (a.unchanged != (a.mode != "second-parent")) "native-mutation-on-rejection"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != modes.length()) List("missing-history")
    else range(0, modes.length()).foldl(List(), (out, i) =>
      out.append(if (o.attempts[i].mode != modes[i]) "wrong-request" else verdict(o.attempts[i])))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == modes.length()
  pure val controlsPass = verdict({ mode: "lying-inventory", status: "ok", published: true, unchanged: true, batch: List(), heads: List() }) != "pass"
    and verdict({ mode: "corrupt-after-probe", status: "integrity_error", published: false, unchanged: false, batch: List(), heads: List() }) != "pass"
}
