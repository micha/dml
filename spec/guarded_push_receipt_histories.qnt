module guarded_push_receipt_histories {
  import filesystem_sync_histories as f from "./filesystem_sync_histories"

  pure def receipt(mode: str, selected: str, ref: str, expected: str, key: str): f::Step = {
    ...f::request("receipt", List(mode, selected, ref, expected, key)), source: "same"
  }
  pure def reply(label: str, selected: str, ref: str, expected: str, key: str, change: str): f::Step =
    f::receive(label, receipt("normal", selected, ref, expected, key), selected, change)
  pure def rejected(label: str, selected: str, ref: str, expected: str, key: str, stage: str): f::Step =
    f::reject(label, receipt("normal", selected, ref, expected, key), stage, "invalid_state")
  pure def lookup(mode: str, key: str, mutation: str, selected: str, ref: str, expected: str): f::Step = {
    ...f::request("lookup", List(mode, key, mutation, selected, ref, expected)), source: "same", destination: "same"
  }
  pure def recoveryLookup(mode: str, mutation: str): f::Step = lookup(mode, "r", mutation, "left", "main", "root")
  pure def lookupRejected(label: str, mutation: str, stage: str, status: str): f::Step =
    f::reject(label, recoveryLookup("normal", mutation), stage, status)
  pure def stored(role: str, alias: str, result: str): f::Step = {
    ...f::request("object_status", List(role, alias)), output: List(List(f::text(result)))
  }
  pure val prepare = f::branchHistory.concat(List(
    f::request("init_repo", List("receiver")),
    f::receive("ok", f::push("main", "absent"), "root", "changed")
  ))
  pure val plainFsLost = { ...receipt("discard_output", "left", "main", "root", "r"),
    label: "lost_output", destination: "changed" }
  pure def sshProtocol(mode: str): f::Step = f::reject(mode,
    receipt(mode, "left", "main", "root", "r"), "remote", "protocol_error")
  pure def sshUnknown(label: str, mode: str): f::Step = f::reject(label,
    receipt(mode, "left", "main", "root", "r"), "transport", "outcome_unknown")
  pure val sshLost = { ...sshUnknown("lost_reply", "drop_reply"), destination: "changed" }
  pure def recovery(stage: str): List[f::Step] = List(
    f::inspect("first_visible", "main", "", "left", List(f::left, f::root)),
    f::reject("save_failed_no_publication", receipt("blocked_save", "left", "side", "absent", "s"),
      "operands", "storage_error"),
    rejected("collision_expected", "left", "main", "left", "r", stage),
    f::receive("ok", f::sync("push", "main", "side", "absent"), "root", "changed"),
    rejected("collision_other_ref", "left", "side", "root", "r", stage),
    f::request("unpin", List("receiver", "side", "root")),
    f::move("main", "right"),
    f::seed("receiver", "local", "local", "99", List()),
    f::request("point", List("receiver", "main", "local")),
    f::collect("10"),
    stored("receiver", "left", "not_found"),
    reply("historical_retry", "left", "main", "root", "r", "same"),
    f::inspect("current_tip_unaffected", "main", "", "local", List(f::local)),
    f::request("unpin", List("sender", "left", "left")),
    { ...f::request("collect", List("sender")), output: List(List(f::text("5"))) },
    stored("sender", "left", "not_found"),
    f::reject("missing_source_no_reselection", receipt("normal", "left", "main", "root", "r"),
      "source", "not_found"),
    f::hideSender,
    f::receive("lookup_without_source_or_bundle", recoveryLookup("normal", "exact"), "left", "same"),
    lookupRejected("lookup_missing_receipt", "key", stage, "not_found"),
    lookupRejected("lookup_wrong_head", "head", stage, "invalid_state"),
    lookupRejected("lookup_wrong_expectation", "expected", stage, "invalid_state"),
    lookupRejected("lookup_wrong_selection", "selected", stage, "invalid_state"),
    lookupRejected("lookup_wrong_digest", "digest", stage, "invalid_state"),
    lookupRejected("lookup_bad_profile", "profile", "operands", "invalid_argument"),
    f::inspect("ok", "main", "", "local", List(f::local))
  )
  pure def lookupFrameError(label: str, mode: str): f::Step =
    f::reject(label, recoveryLookup(mode, "exact"), "remote", "protocol_error")
  pure def lookupTransportError(label: str, mode: str): f::Step =
    f::reject(label, recoveryLookup(mode, "exact"), "transport", "transport_error")
  pure val sshLookupFailures = List(
    lookupFrameError("lookup_cut_request", "cut_lookup"),
    lookupFrameError("lookup_extra_request", "extra_request"),
    lookupFrameError("lookup_nonzero_bundle", "lookup_bundle_size"),
    lookupFrameError("lookup_old_peer", "old_peer"),
    lookupTransportError("lookup_lost_reply", "drop_reply"),
    lookupTransportError("lookup_wrong_root", "wrong_tip"),
    lookupTransportError("lookup_unclean_exit", "failed_exit"),
    lookupTransportError("lookup_cut_reply", "cut_reply"),
    lookupTransportError("lookup_extra_reply", "extra_reply")
  )
  pure def safeguards(stage: str): List[f::Step] = prepare.concat(List(
    f::seed("sender", "merge", "merge", "40", List("left", "right")),
    f::receive("ok", f::push("right", "root"), "right", "changed"),
    rejected("no_backfill", "right", "main", "root", "r", stage),
    rejected("non_fast_forward", "left", "main", "right", "r", stage),
    reply("same_tip_receipt_only", "right", "main", "right", "r", "receipt-only"),
    reply("same_tip_receipt_retry", "right", "main", "right", "r", "same"),
    rejected("collision_selected", "merge", "main", "right", "r", stage),
    reply("second_parent", "merge", "main", "right", "s", "changed"),
    rejected("stale_new_key", "left", "main", "right", "t", stage),
    f::receive("create_from_absence", receipt("save", "merge", "side", "absent", "t"), "merge", "changed"),
    f::receive("lookup_original_absence", lookup("normal", "t", "exact", "merge", "side", "absent"), "merge", "same"),
    reply("retry_absence", "merge", "side", "absent", "t", "same"),
    rejected("collision_present_vs_absence", "merge", "side", "merge", "t", stage),
    f::inspect("copies_still_live", "main", "", "merge", List(f::merge, f::left, f::right, f::root))
  ))
  pure val filesystemScenarios = List(prepare.append(plainFsLost).concat(recovery("destination")), safeguards("destination"))
  pure val sshScenarios = List(prepare.concat(List(sshUnknown("cut_request", "cut_request"), sshProtocol("extra_request"),
    sshProtocol("cut_receipt_id"), sshProtocol("bad_receipt_id"), sshProtocol("oversize_receipt_id"),
    sshProtocol("unknown_opcode"),
    f::reject("bad_bundle", receipt("bad_bundle", "left", "main", "root", "r"), "remote", "invalid_header"),
    sshLost, sshUnknown("wrong_receipted_ack", "wrong_tip"),
    sshUnknown("receipted_ack_unclean_exit", "failed_exit"))).concat(recovery("remote")).concat(sshLookupFailures),
    safeguards("remote"))

  var histories: List[List[f::Request]]
  pure def calls(scenarios: List[List[f::Step]]): List[List[f::Request]] =
    scenarios.foldl(List(), (out, history) => out.append(history.foldl(List(), (steps, s) => steps.append(s.call))))
  action filesystemInit = histories' = calls(filesystemScenarios)
  action sshInit = histories' = calls(sshScenarios)
  action step = histories' = histories
}
