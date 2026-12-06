module recorded_scale_ssh_rules {
  import recorded_scale_ssh_histories as h from "./recorded_scale_ssh_histories"
  import recorded_transport_histories as f from "./recorded_transport_histories"
  import recorded_transport_rules as r from "./recorded_transport_rules"

  type Observation = { scenario: int, attempts: List[r::Attempt] }

  pure def compare(ids: r::Ids, expected: f::Step, actual: r::Attempt): (r::Ids, str) = {
    val output = r::matchRows(ids, expected.output, actual.stdout)
    val diagnostics = if (expected.diagnostic == List()) List() else List(expected.diagnostic)
    val verdict = if (expected.call != { op: actual.op, args: actual.args }) "wrong_request"
      else if (expected.code != actual.code) "wrong_exit"
      else if (diagnostics != actual.stderr) "wrong_diagnostic"
      else if (expected.source != actual.source) "wrong_source_inventory"
      else if (expected.destination != actual.destination) "wrong_destination_inventory"
      else if (not(output.valid)) "wrong_output"
      else expected.label
    (output.ids, verdict)
  }

  pure def historyVerdicts(observed: Observation): List[str] = {
    if (not(h::scenarios.indices().contains(observed.scenario))) List("missing_history")
    else {
      val expected = h::scenarios[observed.scenario]
      if (observed.attempts.length() != expected.length()) List("wrong_step_count")
      else range(0, expected.length()).foldl({ ids: Map(), verdicts: List() }, (state, i) => {
        val (ids, verdict) = compare(state.ids, expected[i], observed.attempts[i])
        { ids: ids, verdicts: state.verdicts.append(verdict) }
      }).verdicts
    }
  }

  pure val required = Set("wrong-plan-push", "staging-is-not-main", "portable-push", "no-plan-ref",
    "no-plan-object", "no-private-main-object", "no-ssh-work", "worker-exact-selection", "divergent-staging",
    "exact-fetch", "worker-head-moved", "stale-fetch-expectation", "tracking-moved", "inspect-offline",
    "wrong-request", "stale-main", "plan-moved", "publish-offline", "plan-consumed")
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or required.contains(verdict)
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool = all {
    evidence.length() == h::scenarios.length(),
    evidence.indices().forall(i => evidence[i].scenario == i),
    required.subseteq(verdicts.indices().fold(Set(), (seen, i) =>
      seen.union(verdicts[i].indices().map(j => verdicts[i][j]))))
  }

  pure val stale = h::reject("stale-main", h::tracked(h::publishCommand, "plan", "peer", "result"),
    List(h::publishCommand, "main does not point to the expected commit"))
  pure val observed: r::Attempt = { op: stale.call.op, args: stale.call.args, code: 1, stdout: List(),
    stderr: List(stale.diagnostic), source: "same", destination: "same" }
  pure val controlsPass = all {
    compare(Map(), stale, observed)._2 == "stale-main",
    compare(Map(), stale, { ...observed, destination: "changed" })._2 == "wrong_destination_inventory",
    compare(Map(), stale, { ...observed, code: 0 })._2 == "wrong_exit",
    compare(Map(), stale, { ...observed, stderr: List(List(h::publishCommand, "not_found")) })._2
      == "wrong_diagnostic"
  }
}
