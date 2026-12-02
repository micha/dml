module ssh_sync_histories {
  import filesystem_sync_histories as f from "./filesystem_sync_histories"

  pure def ssh(direction: str, mode: str, ref: str, target: str, expected: str): f::Step = {
    ...f::request("ssh", List(direction, mode, ref, target, expected)),
    source: "same", destination: "same"
  }
  pure def push(mode: str, ref: str, expected: str): f::Step = ssh("push", mode, ref, "main", expected)
  pure def fetch(mode: str, ref: str, remote: str, expected: str): f::Step = ssh("fetch", mode, ref, remote, expected)
  pure def tip(mode: str): f::Step = ssh("tip", mode, "main", "", "")
  pure def unknown(label: str, stepDef: f::Step, destination: str): f::Step = {
    ...f::reject(label, stepDef, "transport", "outcome_unknown"), destination: destination
  }
  pure def checkout(label: str, role: str, ref: str, remote: str, id: str, graph: List[List[f::Cell]]): f::Step = {
    ...f::inspect(label, ref, remote, id, graph), call: { op: "inspect", args: List(role, ref, remote) }
  }
  pure def raw(fixture: str): f::Step = {
    ...f::request("raw", List(fixture)), label: fixture, source: "same", destination: "same",
    output: List(List(f::text("444d4c53010200000000")))
  }

  pure val pushes = f::branchHistory.concat(List(
    f::seed("sender", "merge", "merge", "40", List("left", "right")),
    f::seed("receiver", "private", "local", "99", List()),
    f::receive("push_create", push("pass", "main", "absent"), "root", "changed"),
    f::receive("push_same", push("pass", "main", "root"), "root", "same"),
    f::reject("push_same_stale", push("pass", "main", "absent"), "remote", "invalid_state"),
    f::receive("push_ff", push("pass", "right", "root"), "right", "changed"),
    f::reject("push_divergent", push("pass", "left", "right"), "remote", "invalid_state"),
    f::reject("push_stale", push("pass", "merge", "root"), "remote", "invalid_state"),
    unknown("push_interrupted", push("cut_request", "merge", "right"), "same"),
    f::reject("push_trailing", push("extra_request", "merge", "right"), "remote", "protocol_error"),
    f::reject("push_bad_marker", push("bad_marker", "merge", "right"), "remote", "protocol_error"),
    f::reject("push_bad_bundle", push("bad_bundle", "merge", "right"), "remote", "invalid_header"),
    checkout("intact_after_interrupt", "receiver", "main", "", "right", List(f::right, f::root)),
    f::receive("push_second_parent", push("pass", "merge", "right"), "merge", "changed"),
    f::reject("push_missing", push("pass", "missing", "merge"), "source", "not_found"),
    f::hideSender,
    f::collect("0"),
    checkout("push_retained", "receiver", "main", "", "merge", List(f::merge, f::left, f::right, f::root)),
    checkout("push_unrelated_head", "receiver", "private", "", "local", List(f::local))
  ))

  pure val unknowns = f::branchHistory.concat(List(
    f::seed("sender", "merge", "merge", "40", List("left", "right")),
    f::request("init_repo", List("receiver")),
    unknown("lost_reply_after_publish", push("drop_reply", "main", "absent"), "changed"),
    checkout("committed_without_reply", "receiver", "main", "", "root", List(f::root)),
    f::receive("tip_reconciliation", tip("pass"), "root", "same"),
    f::reject("no_blind_retry", push("pass", "main", "absent"), "remote", "invalid_state"),
    unknown("ack_wrong_commit", push("wrong_tip", "left", "root"), "changed"),
    checkout("committed_with_wrong_ack", "receiver", "main", "", "left", List(f::left, f::root)),
    unknown("ack_failed_exit", push("failed_exit", "merge", "left"), "changed"),
    f::receive("tip_after_failed_exit", tip("pass"), "merge", "same"),
    f::reject("tip_truncated_reply", tip("cut_reply"), "transport", "transport_error")
  ))

  pure val fetched = List(
    f::seed("receiver", "main", "root", "10", List()),
    f::seed("receiver", "left", "left", "20", List("root")),
    f::seed("receiver", "right", "right", "30", List("root")),
    f::seed("sender", "main", "local", "99", List()),
    f::request("point", List("receiver", "main", "left")),
    f::receive("fetch_create", fetch("pass", "main", "origin", "absent"), "left", "changed"),
    f::receive("ok", fetch("pass", "main", "mirror", "absent"), "left", "changed"),
    f::receive("ok", fetch("pass", "left", "origin", "absent"), "left", "changed"),
    f::request("point", List("receiver", "main", "right")),
    f::reject("fetch_stale", fetch("pass", "main", "origin", "root"), "destination", "invalid_state"),
    f::reject("fetch_truncated_reply", fetch("cut_reply", "main", "origin", "left"), "transport", "transport_error"),
    f::reject("fetch_trailing_reply", fetch("extra_reply", "main", "origin", "left"), "transport", "transport_error"),
    f::receive("fetch_divergent", fetch("pass", "main", "origin", "left"), "right", "changed"),
    f::receive("fetch_same", fetch("pass", "main", "origin", "right"), "right", "same"),
    f::request("point", List("receiver", "main", "root")),
    f::receive("fetch_rewind", fetch("pass", "main", "origin", "right"), "root", "changed"),
    f::request("unpin", List("receiver", "main", "root")),
    f::reject("fetch_missing", fetch("pass", "main", "origin", "root"), "remote", "not_found"),
    f::reject("tip_missing", tip("pass"), "remote", "not_found"),
    { ...f::hideSender, call: { op: "hide", args: List("receiver") } },
    { ...f::collect("5"), call: { op: "collect", args: List("sender") } },
    checkout("fetch_local_head", "sender", "main", "", "local", List(f::local)),
    checkout("fetch_retained", "sender", "main", "origin", "root", List(f::root)),
    checkout("fetch_other_remote", "sender", "main", "mirror", "left", List(f::left, f::root)),
    checkout("fetch_other_ref", "sender", "left", "origin", "left", List(f::left, f::root))
  )

  pure val malformed = List("wrong_magic", "wrong_version", "wrong_op", "empty_ref", "oversize_ref",
    "fetch_has_bundle", "short_bundle", "oversize_bundle", "short_header", "short_ref", "invalid_name", "short_expected",
    "trailing_tip")
  pure val frames = List(
    f::seed("sender", "main", "root", "10", List()),
    f::seed("receiver", "private", "local", "99", List()),
    { ...raw("wrong_command"), code: 1, diagnostic: List("server", "restricted command required"), output: List() }
  ).concat(malformed.foldl(List(), (cases, fixture) => cases.append(raw(fixture))))

  pure val exactPushes = f::branchHistory.concat(List(
    f::request("init_repo", List("receiver")),
    f::move("main", "left"),
    f::badSourceId("exact_push_both_selectors", f::selecting(push("pass", "main", "absent"), "root"),
      "argument --source-id: not allowed with argument local_ref"),
    f::badSourceId("exact_push_neither_selector", ssh("push-id", "pass", "", "main", "absent"),
      "one of the arguments local_ref --source-id is required"),
    f::receive("exact_push_by_id", f::selecting(ssh("push-id", "pass", "", "main", "absent"), "root"), "root", "changed"),
    f::reject("exact_push_missing_id", f::selecting(ssh("push-id", "pass", "", "main", "root"),
      "ffffffffffffffffffffffffffffffff"), "source", "not_found"),
    f::hideSender,
    checkout("exact_push_retained", "receiver", "main", "", "root", List(f::root))
  ))

  pure val exactFetched = List(
    f::seed("receiver", "main", "root", "10", List()),
    f::seed("receiver", "left", "left", "20", List("root")),
    f::receive("ok", tip("pass"), "root", "same"),
    f::request("point", List("receiver", "main", "left")),
    f::reject("exact_fetch_source_moved", f::selecting(fetch("pass", "main", "origin", "absent"), "root"),
      "source", "invalid_state"),
    f::seed("sender", "main", "local", "99", List()),
    f::badSourceId("exact_fetch_invalid_id", f::selecting(fetch("pass", "main", "origin", "absent"), "bad-id"),
      "argument --source-id: expected a 32-digit hexadecimal commit ID"),
    f::reject("exact_fetch_bad_frame", f::selecting(fetch("cut_reply", "main", "origin", "absent"), "left"),
      "transport", "transport_error"),
    f::reject("exact_fetch_bad_bundle_header", f::selecting(fetch("bad_bundle_reply", "main", "origin", "absent"), "left"),
      "transport", "transport_error"),
    f::reject("exact_fetch_bad_bundle_root", f::selecting(fetch("fake_bundle_root", "main", "origin", "absent"),
      "00000000000000000000000000000000"), "destination", "integrity_error"),
    f::reject("exact_fetch_nonzero_ssh", f::selecting(fetch("failed_exit", "main", "origin", "absent"), "left"),
      "transport", "transport_error"),
    f::receive("exact_fetch_selected", f::selecting(fetch("pass", "main", "origin", "absent"), "left"), "left", "changed"),
    f::reject("exact_fetch_stale_destination", f::selecting(fetch("pass", "main", "origin", "absent"), "left"),
      "destination", "invalid_state"),
    f::request("unpin", List("receiver", "main", "left")),
    f::reject("exact_fetch_missing_source", f::selecting(fetch("pass", "main", "origin", "left"), "left"),
      "remote", "not_found"),
    { ...f::hideSender, call: { op: "hide", args: List("receiver") } },
    { ...f::collect("0"), call: { op: "collect", args: List("sender") } },
    checkout("exact_fetch_retained", "sender", "main", "origin", "left", List(f::left, f::root)),
    checkout("exact_local_head", "sender", "main", "", "local", List(f::local))
  )

  pure val scenarios = List(pushes, unknowns, fetched, frames, exactPushes, exactFetched)
  var histories: List[List[f::Request]]
  action init = histories' = scenarios.foldl(List(), (out, history) =>
    out.append(history.foldl(List(), (steps, stepDef) => steps.append(stepDef.call))))
  action step = histories' = histories
}
