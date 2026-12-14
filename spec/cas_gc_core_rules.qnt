// Independent selected histories; every observation is one public C API call.
module cas_gc_core_rules {
  type Attempt = { op: str, status: str, removed: int, removed_bytes: int,
    attempted: bool, unknown: bool, terminal: bool, closed: bool, key: str,
    live: int, unreachable: int, collectible: bool, token: str,
    result_removed: int, result_bytes: int }
  type Observation = { name: str, token: str, attempts: List[Attempt] }
  pure val names = Set("sweep", "deep_sweep", "partial", "bad_close", "stale_token", "foreign", "badpage", "stale")
  pure val zero = "0000000000000000000000000000000000000000000000000000000000000000"
  pure def previous(o: Observation, i: int, op: str): int =
    o.attempts.indices().filter(j => j < i and o.attempts[j].op == op).size()
  pure def successful(o: Observation): bool = Set("sweep", "deep_sweep", "bad_close").contains(o.name)
  pure def status(o: Observation, i: int): str = {
    val a = o.attempts[i]
    if (a.op == "no_quiescence") "invalid_argument"
    else if (a.op == "key2" or (a.op == "key1" and o.name == "partial")) "not_found"
    else if (a.op == "bad_close") "transport_error"
    else if (a.op == "inspect" and o.name == "badpage") "protocol_error"
    else if (a.op == "stale_token") "core_error"
    else if (a.op == "collect") {
      if (previous(o, i, "collect") > 0) "invalid_argument"
      else if (Set("stale", "foreign").contains(o.name)) "core_error"
      else if (o.name == "partial") "transport_error" else "ok"
    } else "ok"
  }
  pure def accepted(o: Observation, i: int): bool = {
    val a = o.attempts[i]
    val collected = previous(o, i, "collect") > 0
    val attempted = collected and (successful(o) or o.name == "partial")
    val removed = if (not(attempted)) 0 else if (o.name == "partial") 1 else 2
    val removedBytes = if (not(attempted)) 0 else if (o.name == "partial") 17 else 36
    val closed = previous(o, i, "finish") + previous(o, i, "bad_close") > 0
    all {
      a.status == status(o, i),
      if (a.op == "info") all {
        a.removed == removed, a.removed_bytes == removedBytes,
        a.attempted == attempted,
        a.unknown == (o.name == "partial" or (o.name == "bad_close" and closed)),
        a.closed == closed,
        a.terminal == (collected or previous(o, i, "stale_token") > 0 or closed)
      } else all { a.removed == 0, a.removed_bytes == 0, not(a.attempted),
        not(a.unknown), not(a.terminal), not(a.closed) },
      if (a.op == "inspect" and a.status == "ok") all {
        a.live == 0, a.unreachable == (if (o.name == "foreign") 0 else 2),
        a.collectible == (o.name != "foreign"),
        a.token == (if (o.name == "foreign") "" else o.token)
      } else all { a.live == -1, a.unreachable == -1, not(a.collectible), a.token == "" },
      if (a.op == "collect" and a.status == "ok") all {
        a.result_removed == 2, a.result_bytes == 36
      } else all { a.result_removed == -1, a.result_bytes == -1 },
      a.key == (if (a.op == "key0" and a.status == "ok") "packs/0000000000000000000000000000000000000000000000000000000000000000"
        else if (a.op == "key1" and a.status == "ok") "packs/1111111111111111111111111111111111111111111111111111111111111111" else "")
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(o, out.length())) "pass" else "cas_gc_core_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = all {
    e.length() == names.size(), v.length() == e.length(),
    names.forall(name => e.select(o => o.name == name).length() == 1),
    e.indices().forall(i => {
      val o = e[i]
      all { o.attempts.length() >= 7, o.attempts[0].op == "snapshot",
        o.attempts[1].op == (if (o.name == "deep_sweep") "open_deep" else "open"),
        o.attempts[2].op == "snapshot_close",
        o.attempts[o.attempts.length()-1].op == "close" }
    })
  }
  pure val empty: Attempt = { op: "info", status: "ok", removed: 1, removed_bytes: 17,
    attempted: true, unknown: true, terminal: true, closed: false, key: "", live: -1,
    unreachable: -1, collectible: false, token: "", result_removed: -1, result_bytes: -1 }
  pure val control: Observation = { name: "partial", token: "x",
    attempts: List({ ...empty, op: "collect" }, empty) }
  pure val controlsPass = accepted(control, 1) and
    not(accepted({ ...control, attempts: List(control.attempts[0], { ...empty, removed: 2 }) }, 1)) and
    not(accepted({ ...control, attempts: List(control.attempts[0], { ...empty, unknown: false }) }, 1))
}
