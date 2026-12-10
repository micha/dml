module native_index_error_rules {
  import python_binding_fixture.* from "./python_binding_fixture"
  import native_index_error_histories as h from "./native_index_error_histories"
  type Change = { kind: str, key: str, before: str, after: str }
  type Attempt = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], otherChanges: List[Change] }
  type Observation = { attempts: List[Attempt] }
  pure def matches(saved: str -> str, value: str, expected: Value): bool = match expected {
    | NoValue => true
    | Exact(text) => value == text
    | Saved(key) => saved.keys().contains(key) and value == saved.get(key)
    | SavedPacked(key) => saved.keys().contains(key) and value == saved.get(key)
  }
  pure def requests(history: List[Check]): List[Request] = history.foldl(List(), (out, c) => out.append(c.request))
  pure def verdict(a: Attempt, c: Check, saved: str -> str): str =
    if (a.status != c.expect.status) "wrong_status"
    else if (a.count != c.expect.count or not(matches(saved, a.value, c.expect.value))) "wrong_result"
    else if (a.items.length() != c.expect.items.length() or
      not(c.expect.items.indices().forall(i => matches(saved, a.items[i], c.expect.items[i])))) "wrong_items"
    else if ((a.changes.length() > 0) != c.expect.writes or a.otherChanges.length() != 0) "wrong_inventory"
    else "ok"
  pure def historyVerdicts(row: Observation): List[str] = {
    val found = h::cases.select(history => requests(history) == row.attempts.foldl(List(), (out, a) => out.append({ op: a.op, args: a.args })))
    if (found.length() != 1) row.attempts.foldl(List(), (out, _) => out.append("unknown_history")) else {
      val checks = found[0]
      val initial: { saved: str -> str, verdicts: List[str] } = { saved: Map(), verdicts: List() }
      range(0, checks.length()).foldl(initial, (out, i) => {
        val c = checks[i]
        val a = row.attempts[i]
        val result = verdict(a, c, out.saved)
        { saved: if (result == "ok" and c.save != "") out.saved.put(c.save, a.value) else out.saved,
          verdicts: out.verdicts.append(result) }
      }).verdicts
    }
  }
  pure val probe: Attempt = { op: "txn_index_list", args: List("txn"), status: "ok", value: "", count: 1,
    items: List("73616d65", "id"), changes: List(), otherChanges: List() }
  pure val probeRule = h::indexRows(1, List(Exact("73616d65"), Exact("id")))
  pure val controlsPass = and {
    verdict(probe, probeRule, Map()) == "ok",
    verdict({ ...probe, status: "not_found" }, probeRule, Map()) == "wrong_status",
    verdict({ ...probe, count: 0 }, probeRule, Map()) == "wrong_result",
    verdict({ ...probe, items: List("73616d65", "wrong") }, probeRule, Map()) == "wrong_items",
    verdict(probe, { ...probeRule, expect: { ...probeRule.expect, writes: true } }, Map()) == "wrong_inventory"
  }
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool =
    rows.foldl(List(), (out, row) => out.append(row.attempts.foldl(List(), (reqs, a) => reqs.append({ op: a.op, args: a.args })))) == h::cases.foldl(List(), (out, history) => out.append(requests(history))) and
    results.indices().forall(i => results[i].length() == h::cases[i].length() and results[i].indices().forall(j => verdictAccepted(results[i][j])))
}
