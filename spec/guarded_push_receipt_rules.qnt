module guarded_push_receipt_rules {
  import guarded_push_receipt_histories as h from "./guarded_push_receipt_histories"
  import filesystem_sync_histories as f from "./filesystem_sync_histories"
  import filesystem_sync_rules as r from "./filesystem_sync_rules"

  type Wire = { argvTail: List[str], requestSize: int, sentSize: int, replyPrefix: str, replyLength: int,
    replySize: int, receivedSize: int, serverCode: int, relayCode: int, headerMagic: str, version: int,
    opcode: int, ref: str, bundleSize: int, expectationTag: int, expected: str, idField: str, root: str,
    digest: str, savedDigest: str }
  type Attempt = { result: r::Attempt, wire: List[Wire] }
  type Observation = { scenario: int, ssh: bool, attempts: List[Attempt] }

  pure val encodedIds = Map("q" -> "0171", "r" -> "0172", "s" -> "0173", "t" -> "0174")
  pure def pushWireMatches(ids: r::Ids, expected: f::Step, attempt: Wire): bool = {
      val args = expected.call.args
      val mode = args[0]
      val absent = args[3] == "absent"
      // These wire fixtures use four-byte head names and one-byte operation IDs.
      val fixedBytes = 12 + 4 + (if (absent) 1 else 17) + 2
      val badFrame = Set("cut_request", "extra_request", "cut_receipt_id", "bad_receipt_id", "oversize_receipt_id",
        "unknown_opcode").contains(mode)
      val acknowledged = expected.code == 0 or Set("drop_reply", "wrong_tip", "failed_exit").contains(mode)
      val prefix = if (badFrame) "444d4c530102" else if (acknowledged) "444d4c530100" else "444d4c530101"
      val replyBytes = if (badFrame) 0 else if (acknowledged) 16 else if (mode == "bad_bundle") 14 else 13
      val forwarded = if (mode == "cut_request") attempt.requestSize - 1
        else if (mode == "extra_request") attempt.requestSize + 1
        else if (mode == "cut_receipt_id") fixedBytes - 1
        else attempt.requestSize
      all {
        attempt.argvTail == List("--", "test-sync-host", "dml-transfer-v1"),
        attempt.serverCode == 0 and attempt.relayCode == (if (mode == "failed_exit") 255 else 0),
        attempt.headerMagic == "444d4c53" and attempt.version == 1 and attempt.opcode == 4,
        attempt.ref == args[2] and attempt.expectationTag == (if (absent) 0 else 1),
        attempt.expected == (if (absent) "" else ids.get(args[3])),
        attempt.idField == encodedIds.get(args[4]) and attempt.root == ids.get(args[1]),
        attempt.bundleSize >= 28 and attempt.bundleSize <= 67108864,
        attempt.digest != "" and attempt.savedDigest == (if (Set("drop_reply", "save").contains(mode)) attempt.digest else ""),
        attempt.requestSize == fixedBytes + attempt.bundleSize,
        attempt.sentSize == forwarded,
        attempt.replyPrefix == prefix and attempt.replyLength == replyBytes and attempt.replySize == 10 + replyBytes,
        attempt.receivedSize == (if (Set("cut_request", "drop_reply").contains(mode)) 0 else attempt.replySize),
      }
  }

  pure val zeroId = "00000000000000000000000000000000"
  pure val zeroDigest = "0000000000000000000000000000000000000000000000000000000000000000"
  pure def lookupWireMatches(ids: r::Ids, expected: f::Step, attempt: Wire): bool = {
    val args = expected.call.args
    val mode = args[0]
    val mutation = args[2]
    val absent = args[5] == "absent" or mutation == "expected"
    val frameBytes = 12 + 4 + (if (absent) 1 else 17) + 2 + 16 + 32
    val badFrame = Set("cut_lookup", "extra_request", "lookup_bundle_size", "old_peer").contains(mode)
    val acknowledged = mutation == "exact" and not(badFrame)
    val prefix = if (badFrame) "444d4c530102" else if (acknowledged) "444d4c530100" else "444d4c530101"
    val replyBytes = if (badFrame) 0 else if (acknowledged) 16 else if (mutation == "key") 9 else 13
    val sentDelta = if (mode == "cut_lookup") -1 else if (mode == "extra_request") 1 else 0
    val received = if (mode == "drop_reply") 0 else 10 + replyBytes +
      (if (mode == "cut_reply") -1 else if (mode == "extra_reply") 1 else 0)
    all {
      attempt.argvTail == List("--", "test-sync-host", "dml-transfer-v1"),
      attempt.serverCode == 0 and attempt.relayCode == (if (mode == "failed_exit") 255 else 0),
      attempt.headerMagic == "444d4c53" and attempt.version == 1 and attempt.opcode == 5 and attempt.bundleSize == 0,
      attempt.ref == (if (mutation == "head") "side" else args[4]),
      attempt.expectationTag == (if (absent) 0 else 1), attempt.expected == (if (absent) "" else ids.get(args[5])),
      attempt.idField == encodedIds.get(if (mutation == "key") "q" else args[1]),
      attempt.root == (if (mutation == "selected") zeroId else ids.get(args[3])),
      attempt.digest != "" and (attempt.digest == zeroDigest) == (mutation == "digest") and attempt.savedDigest == "",
      attempt.requestSize == frameBytes and attempt.sentSize == frameBytes + sentDelta,
      attempt.replyPrefix == prefix and attempt.replyLength == replyBytes and attempt.replySize == 10 + replyBytes,
      attempt.receivedSize == received,
    }
  }

  pure def wireMatches(ids: r::Ids, ssh: bool, expected: f::Step, seen: List[Wire]): bool = {
    val op = expected.call.op
    if (not(ssh) or not(Set("receipt", "lookup").contains(op)) or
        Set("missing_source_no_reselection", "save_failed_no_publication", "lookup_bad_profile").contains(expected.label))
      seen == List()
    else if (seen.length() != 1) false // No fallback or automatic retry.
    else if (op == "receipt") pushWireMatches(ids, expected, seen[0])
    else lookupWireMatches(ids, expected, seen[0])
  }

  pure def compare(ids: r::Ids, ssh: bool, expected: f::Step, seen: Attempt): (r::Ids, str) = {
    // SSH status replies omit local details, unlike local operand errors.
    val twoFields = ssh and Set("receipt", "lookup").contains(expected.call.op) and
      expected.diagnostic.length() == 2 and expected.diagnostic[0] != "operands"
    val correctDiag = not(twoFields) or seen.result.stderr == List(expected.diagnostic)
    val base = if (twoFields and correctDiag) {
      ...seen.result, stderr: List(expected.diagnostic.append(""))
    } else seen.result
    val (selected, verdict) = r::compare(ids, expected, base)
    (selected, if (not(correctDiag)) "wrong_diagnostic"
      else if (verdict != expected.label) verdict
      else if (not(wireMatches(ids, ssh, expected, seen.wire))) "wrong_wire"
      else verdict)
  }

  pure def historyVerdicts(observed: Observation): List[str] = {
    val scenarios = if (observed.ssh) h::sshScenarios else h::filesystemScenarios
    if (not(scenarios.indices().contains(observed.scenario))) List("missing_history")
    else {
      val expected = scenarios[observed.scenario]
      if (observed.attempts.length() != expected.length()) List("wrong_step_count")
      else range(0, expected.length()).foldl({ ids: Map(), verdicts: List() }, (state, i) => {
        val (ids, verdict) = compare(state.ids, observed.ssh, expected[i], observed.attempts[i])
        { ids: ids, verdicts: state.verdicts.append(verdict) }
      }).verdicts
    }
  }

  pure val common = Set("first_visible", "collision_expected", "collision_other_ref", "historical_retry", "current_tip_unaffected",
    "missing_source_no_reselection", "no_backfill", "non_fast_forward", "same_tip_receipt_only", "same_tip_receipt_retry",
    "collision_selected", "second_parent", "stale_new_key", "create_from_absence", "retry_absence", "collision_present_vs_absence",
    "copies_still_live", "save_failed_no_publication", "lookup_without_source_or_bundle", "lookup_missing_receipt",
    "lookup_wrong_head", "lookup_wrong_expectation", "lookup_wrong_selection", "lookup_wrong_digest",
    "lookup_bad_profile", "lookup_original_absence")
  pure val fsOnly = Set("lost_output")
  pure val sshOnly = Set("cut_request", "extra_request", "cut_receipt_id", "bad_receipt_id", "oversize_receipt_id",
    "unknown_opcode", "bad_bundle", "lost_reply", "wrong_receipted_ack", "receipted_ack_unclean_exit",
    "lookup_cut_request", "lookup_extra_request", "lookup_nonzero_bundle", "lookup_old_peer", "lookup_lost_reply",
    "lookup_wrong_root", "lookup_unclean_exit", "lookup_cut_reply", "lookup_extra_reply")
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or common.union(fsOnly).union(sshOnly).contains(verdict)
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool = {
    if (evidence.length() != 2) false else all {
      evidence[0].scenario == 0 and evidence[1].scenario == 1 and evidence[0].ssh == evidence[1].ssh,
      common.union(if (evidence[0].ssh) sshOnly else fsOnly).subseteq(verdicts.indices().fold(Set(), (seen, i) =>
        seen.union(verdicts[i].indices().map(j => verdicts[i][j])))),
    }
  }
  pure val aliases = Map("left" -> "selected", "root" -> "old")
  pure val lose = h::sshLost
  pure val lostFrame: Wire = { argvTail: List("--", "test-sync-host", "dml-transfer-v1"), requestSize: 100, sentSize: 100,
    replyPrefix: "444d4c530100", replyLength: 16, replySize: 26, receivedSize: 0, serverCode: 0, relayCode: 0,
    headerMagic: "444d4c53", version: 1, opcode: 4, ref: "main", bundleSize: 65, expectationTag: 1, expected: "old",
    idField: "0172", root: "selected", digest: "actual-digest", savedDigest: "actual-digest" }
  pure val lost: Attempt = { result: { ...r::accepted, op: lose.call.op, args: lose.call.args,
    code: 1, stdout: List(), stderr: List(List("transport", "outcome_unknown")) }, wire: List(lostFrame) }
  pure val retry = h::reply("historical_retry", "left", "main", "root", "r", "same")
  pure val retryObservation: Attempt = { result: { ...r::accepted, op: retry.call.op, args: retry.call.args,
    stdout: List(List("selected")), destination: "same" }, wire: List() }
  pure val controlsPass = all {
    r::controlsPass,
    compare(aliases, true, lose, lost)._2 == "lost_reply",
    compare(aliases, true, lose, { ...lost, wire: List(lostFrame, lostFrame) })._2 == "wrong_wire",
    compare(aliases, true, lose, { ...lost, wire: List({ ...lostFrame, opcode: 1 }) })._2 == "wrong_wire",
    compare(aliases, true, lose, { ...lost, wire: List({ ...lostFrame, idField: "00" }) })._2 == "wrong_wire",
    compare(aliases, false, retry, retryObservation)._2 == "historical_retry",
    compare(aliases, false, retry, { ...retryObservation, result: { ...retryObservation.result,
      destination: "file-only" } })._2 == "wrong_destination_inventory",
  }
}
