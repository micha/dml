module recorded_scale_path_rules {
  import recorded_scale_path_histories as h from "./recorded_scale_path_histories"
  import recorded_scale_ssh_rules as base from "./recorded_scale_ssh_rules"
  import recorded_transport_rules as r from "./recorded_transport_rules"

  type Observation = r::Observation

  pure def historyVerdicts(observed: Observation): List[str] = {
    if (observed.scenario != 0) List("missing_history")
    else {
      val expected = h::scenarios[0]
      if (observed.attempts.length() != expected.length()) List("wrong_step_count")
      else range(0, expected.length()).foldl({ ids: Map(), verdicts: List() }, (state, i) => {
        val (ids, verdict) = base::compare(state.ids, expected[i], observed.attempts[i])
        { ids: ids, verdicts: state.verdicts.append(verdict) }
      }).verdicts
    }
  }

  pure val required = Set("wrong-plan-push", "staging-not-main", "portable-request", "stale-staging", "same-staging",
    "no-plan-ref", "no-plan-object", "no-private-main", "no-automatic-work", "worker-exact-selection", "divergent-staging",
    "missing-worker-head", "exact-result", "same-tracking", "stale-same-tracking", "no-worker-main",
    "decoy-not-yet-imported", "wrong-source-result",
    "no-unselected-result-object", "wrong-result-before-open", "missing-destination", "stale-tracking-cas",
    "no-stale-result-object", "tracking-replaced", "inspect-offline", "stale-tracking", "wrong-request", "stale-main",
    "stale-plan", "no-receipt-after-rejections", "publish-offline-reply-lost", "plan-consumed", "receipt-inspect", "receipt-retry-offline")
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or required.contains(verdict)
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool = all {
    evidence.length() == 1, evidence[0].scenario == 0, verdicts.length() == 1,
    required.subseteq(verdicts[0].indices().map(i => verdicts[0][i])),
  }

  pure val failed: r::Attempt = { op: h::wrongSource.call.op, args: h::wrongSource.call.args, code: 1, stdout: List(),
    stderr: List(List(h::fetchCommand, h::selectedHead)), source: "same", destination: "same" }
  pure val ids = Map("result" -> "selected-result")
  pure val acknowledged: r::Attempt = { op: h::retry.call.op, args: h::retry.call.args, code: 0,
    stdout: List(List("selected-result")), stderr: List(), source: "same", destination: "same" }
  pure val controlsPass = all {
    base::compare(ids, h::wrongSource, failed)._2 == "wrong-source-result",
    base::compare(ids, h::wrongSource, { ...failed, destination: "changed" })._2 == "wrong_destination_inventory",
    base::compare(ids, h::wrongSource, { ...failed, destination: "bytes_changed" })._2 == "wrong_destination_inventory",
    base::compare(ids, h::wrongSource, { ...failed, stderr: List(List(h::fetchCommand, "invalid_state")) })._2 == "wrong_diagnostic",
    base::compare(ids, h::retry, acknowledged)._2 == "receipt-retry-offline",
    base::compare(ids, h::retry, { ...acknowledged, source: "bytes_changed" })._2 == "wrong_source_inventory",
    base::compare(ids, h::retry, { ...acknowledged, stdout: List(List("another-result")) })._2 == "wrong_output",
  }
}
