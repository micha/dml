module recorded_tracked_scale_receipt_rules {
  import recorded_tracked_scale_receipt_histories as h from "./recorded_tracked_scale_receipt_histories"
  import recorded_scale_ssh_rules as base from "./recorded_scale_ssh_rules"
  import recorded_transport_histories as f from "./recorded_transport_histories"
  import recorded_transport_rules as r from "./recorded_transport_rules"

  type Observation = r::Observation

  pure def compare(ids: r::Ids, expected: f::Step, actual: r::Attempt): (r::Ids, str) =
    if (expected.call.op != "collect") base::compare(ids, expected, actual)
    else if (actual.stdout.length() != 1 or actual.stdout[0].length() != 1 or
      Set("", "0").contains(actual.stdout[0][0])) (ids, "no_objects_collected")
    else base::compare(ids, { ...expected, output: List(List(f::text(actual.stdout[0][0]))) }, actual)

  pure def historyVerdicts(observed: r::Observation): List[str] = {
    if (observed.scenario != 0) List("missing_history")
    else {
      val expected = h::scenarios[0]
      if (observed.attempts.length() != expected.length()) List("wrong_step_count")
      else range(0, expected.length()).foldl({ ids: Map(), verdicts: List() }, (state, i) => {
        val (ids, verdict) = compare(state.ids, expected[i], observed.attempts[i])
        { ids: ids, verdicts: state.verdicts.append(verdict) }
      }).verdicts
    }
  }

  pure val required = Set("exact-fetch", "alias-main", "alias-plan", "occupied", "wrong-request", "stale-tracking",
    "stale-main-rolls-back", "no-receipt-after-failure", "stale-plan", "first-reply-discarded", "plan-consumed",
    "receipt-native", "receipt-inspect", "lost-reply-retry", "no-flag-not-a-retry", "unused-key-not-a-retry",
    "all-live-guards-restored", "different-plan-name", "different-remote", "different-tracking-name", "different-result-id",
    "different-plan-id", "wrong-root-fixture", "parented-fixture", "malformed-root", "malformed-inspect",
    "malformed-parent", "tracked-is-not-file", "file-publication-unchanged", "file-report-unchanged", "file-is-not-tracked",
    "collected", "old-plan-reclaimed", "old-result-reclaimed", "old-main-reclaimed", "retry-after-reclamation",
    "inspect-after-reclamation", "retained-native-receipt", "oneshot-published", "no-retroactive-receipt",
    "still-no-receipt")
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or required.contains(verdict)
  pure def coveragePass(evidence: List[r::Observation], verdicts: List[List[str]]): bool = all {
    evidence.length() == 1, evidence[0].scenario == 0, verdicts.length() == 1,
    required.subseteq(verdicts[0].indices().map(i => verdicts[0][i])),
  }

  pure val retry = h::retry("retry-after-reclamation")
  pure val ids = Map("result" -> "original-result")
  pure val reported: r::Attempt = { op: retry.call.op, args: retry.call.args, code: 0, stdout: List(List("original-result")),
    stderr: List(), source: "same", destination: "same" }
  pure val controlsPass = all {
    compare(ids, retry, reported)._2 == "retry-after-reclamation",
    compare(ids, retry, { ...reported, destination: "bytes_changed" })._2 == "wrong_destination_inventory",
    compare(ids, retry, { ...reported, stdout: List(List("new-result")) })._2 == "wrong_output",
  }
}
