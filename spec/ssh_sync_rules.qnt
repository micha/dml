module ssh_sync_rules {
  import ssh_sync_histories as h from "./ssh_sync_histories"
  import filesystem_sync_histories as f from "./filesystem_sync_histories"
  import filesystem_sync_rules as r from "./filesystem_sync_rules"

  type Wire = { argvTail: List[str], requestSize: int, sentSize: int, replyPrefix: str,
    replyLength: int, replySize: int, receivedSize: int, serverCode: int, relayCode: int }
  type Attempt = { result: r::Attempt, wire: List[Wire] }
  type Observation = { scenario: int, attempts: List[Attempt] }

  pure def checkWire(stepDef: f::Step, seen: List[Wire]): bool = {
    if (stepDef.call.op != "ssh" or stepDef.code == 2 or
      stepDef.diagnostic == List("source", "not_found")) seen.length() == 0
    else if (seen.length() != 1) false
    else {
      val wire = seen[0]
      val args = stepDef.call.args
      val pushing = args[0] == "push" or args[0] == "push-id"
      val mode = args[1]
      val remoteStatus = if (stepDef.diagnostic.length() == 2 and stepDef.diagnostic[0] == "remote")
        stepDef.diagnostic[1] else ""
      val requestDelta = if (mode == "cut_request") -1 else if (mode == "extra_request") 1 else 0
      val replySize = if (mode == "cut_request" or mode == "drop_reply") 0
        else if (mode == "cut_reply") wire.replySize - 1
        else if (mode == "extra_reply") wire.replySize + 1
        else wire.replySize
      val rejectionLengths = Map("invalid_state" -> 13, "invalid_header" -> 14, "not_found" -> 9)
      val response = if (mode == "cut_request" or remoteStatus == "protocol_error")
        wire.replyPrefix == "444d4c530102" and wire.replyLength == 0
        else if (rejectionLengths.keys().contains(remoteStatus))
          wire.replyPrefix == "444d4c530101" and wire.replyLength == rejectionLengths.get(remoteStatus)
        else wire.replyPrefix == "444d4c530100" and (
          if (args[0] == "fetch") 28 <= wire.replyLength and wire.replyLength <= 67108864
          else wire.replyLength == 16)
      all {
        wire.argvTail == List("--", "test-sync-host", "dml-transfer-v1"),
        if (pushing) wire.requestSize >= (if (args[4] == "absent") 45 else 61) else wire.requestSize == 16,
        wire.sentSize == wire.requestSize + requestDelta,
        wire.serverCode == 0,
        wire.relayCode == (if (mode == "failed_exit") 255 else 0),
        wire.replySize == 10 + wire.replyLength,
        wire.receivedSize == replySize,
        response
      }
    }
  }

  pure def compare(ids: r::Ids, expected: f::Step, attempt: Attempt): (r::Ids, str) = {
    val actual = attempt.result
    val output = r::matchRows(ids, expected.output, actual.stdout)
    val diagnostics = if (expected.code == 2) r::parserDiagnostic(expected.diagnostic, actual.stderr)
      else if (expected.diagnostic.length() == 0) actual.stderr == List()
      else actual.stderr == List(expected.diagnostic)
    val verdict = if (expected.call != { op: actual.op, args: actual.args }) "wrong_request"
      else if (expected.code != actual.code) "wrong_exit"
      else if (not(diagnostics)) "wrong_diagnostic"
      else if (expected.source != actual.source) "wrong_source_inventory"
      else if (expected.destination != actual.destination) "wrong_destination_inventory"
      else if (not(output.valid)) "wrong_output"
      else if (not(checkWire(expected, attempt.wire))) "wrong_wire"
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

  pure val required = Set("push_create", "push_same", "push_same_stale", "push_ff", "push_divergent", "push_stale",
    "push_interrupted", "push_trailing", "push_bad_marker", "push_bad_bundle", "intact_after_interrupt", "push_second_parent",
    "push_missing", "push_retained", "push_unrelated_head", "lost_reply_after_publish", "committed_without_reply",
    "tip_reconciliation", "no_blind_retry", "ack_wrong_commit", "committed_with_wrong_ack", "ack_failed_exit",
    "tip_after_failed_exit", "tip_truncated_reply", "fetch_create", "fetch_stale", "fetch_truncated_reply",
    "fetch_trailing_reply", "fetch_divergent", "fetch_same", "fetch_rewind", "fetch_missing", "tip_missing",
    "fetch_local_head", "fetch_retained", "fetch_other_remote", "fetch_other_ref", "wrong_command",
    "exact_push_both_selectors", "exact_push_neither_selector", "exact_push_by_id", "exact_push_missing_id",
    "exact_push_retained", "exact_fetch_source_moved", "exact_fetch_invalid_id", "exact_fetch_bad_frame",
    "exact_fetch_bad_bundle_header", "exact_fetch_bad_bundle_root", "exact_fetch_nonzero_ssh", "exact_fetch_selected",
    "exact_fetch_stale_destination", "exact_fetch_missing_source", "exact_fetch_retained", "exact_local_head")
    .union(h::malformed.indices().map(i => h::malformed[i]))
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or required.contains(verdict)
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool = all {
    evidence.length() == h::scenarios.length(),
    evidence.indices().forall(i => evidence[i].scenario == i),
    required.subseteq(verdicts.indices().fold(Set(), (seen, i) =>
      seen.union(verdicts[i].indices().map(j => verdicts[i][j]))))
  }

  pure val drop = h::unknown("lost_reply_after_publish", h::push("drop_reply", "main", "absent"), "changed")
  pure val lostWire: Wire = { argvTail: List("--", "test-sync-host", "dml-transfer-v1"), requestSize: 200,
    sentSize: 200, replyPrefix: "444d4c530100", replyLength: 16, replySize: 26, receivedSize: 0,
    serverCode: 0, relayCode: 0 }
  pure val lost: Attempt = { result: { op: drop.call.op, args: drop.call.args, code: 1, stdout: List(),
    stderr: List(List("transport", "outcome_unknown")), source: "same", destination: "changed" }, wire: List(lostWire) }
  pure val cut = h::unknown("push_interrupted", h::push("cut_request", "merge", "right"), "same")
  pure val cutWire: Wire = { ...lostWire, sentSize: 199, replyPrefix: "444d4c530102",
    replyLength: 0, replySize: 10 }
  pure val interrupted: Attempt = { result: { ...lost.result, args: cut.call.args, destination: "same" }, wire: List(cutWire) }
  pure val controlsPass = all {
    r::controlsPass,
    compare(Map(), drop, lost)._2 == "lost_reply_after_publish",
    compare(Map(), cut, interrupted)._2 == "push_interrupted",
    compare(Map(), drop, { ...lost, result: { ...lost.result, destination: "same" } })._2 == "wrong_destination_inventory",
    compare(Map(), cut, { ...interrupted, wire: List(lostWire) })._2 == "wrong_wire",
    compare(Map(), drop, { ...lost, wire: List(lostWire, lostWire) })._2 == "wrong_wire",
    compare(Map(), drop, { ...lost, wire: List({ ...lostWire, receivedSize: 26 }) })._2 == "wrong_wire",
    compare(Map(), drop, { ...lost, result: { ...lost.result, stderr: List(List("remote", "invalid_state")) } })._2
      == "wrong_diagnostic"
  }
}
