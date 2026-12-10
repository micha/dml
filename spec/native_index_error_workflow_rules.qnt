module native_index_error_workflow_rules {
  import native_index_error_fixture as f from "./native_index_error_fixture"
  type Attempt = { label: str, value: str }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("stats", "stream", "roundtrip", "datum", "node", "inventory")
  // CLI JSON is canonicalized, with quotes replaced by apostrophes for replay transport.
  pure val expected = List(
    "[25,1,1]", f::goodStream,
    "['0e395b1ae6316d68a3ba941228b81418',0,6]",
    "{'id':'36520c68576e56e719a7fcd0271ce280','kind':'error','payload_hex':'dc5d2b634d4feede78c9b278065995cd','type':'datum','value':'dc5d2b634d4feede78c9b278065995cd'}",
    "{'datum':'36520c68576e56e719a7fcd0271ce280','id':'d6c076cfb64ff7e015c3b375ad3ba397','kind':'error','type':'node'}",
    "[{'id':'0e395b1ae6316d68a3ba941228b81418','kind':'head','name':'public'}]")
  pure def verdict(a: Attempt, i: int): str = if (a.label == labels[i] and a.value == expected[i]) "ok" else "wrong_observation"
  pure def historyVerdicts(row: Observation): List[str] = range(0, row.attempts.length()).foldl(List(), (out, i) =>
    out.append(if (i >= labels.length()) "extra_step" else verdict(row.attempts[i], i)))
  pure def verdictAccepted(v: str): bool = v == "ok"
  pure def coveragePass(rows: List[Observation], results: List[List[str]]): bool =
    rows.length() == 1 and results.length() == 1 and rows[0].attempts.length() == labels.length() and
    results[0].length() == labels.length() and results[0].indices().forall(i => verdictAccepted(results[0][i]))
  pure val controlsPass = labels.indices().forall(i =>
    verdict({ label: labels[i], value: expected[i] }, i) == "ok" and
    verdict({ label: labels[i], value: "wrong" }, i) == "wrong_observation" and
    verdict({ label: "wrong", value: expected[i] }, i) == "wrong_observation")
}
