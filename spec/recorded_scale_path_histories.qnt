module recorded_scale_path_histories {
  import recorded_transport_histories as f from "./recorded_transport_histories"
  import recorded_scale_ssh_histories as h from "./recorded_scale_ssh_histories"

  pure val local = h::requester
  pure val worker = h::worker
  pure val pushCommand = "push-scale-request-path"
  pure val fetchCommand = "fetch-scale-result-path"
  pure val receipt = "path-ack"

  pure def push(plan: str, selected: str, staging: str, expected: str): f::Step =
    h::cli(local, pushCommand, "", List(plan, selected, staging, expected))
  pure def fetch(role: str, remote: str, selected: str, expected: str): f::Step =
    h::cli(role, fetchCommand, "", List("scale-result", remote, selected, expected))
  pure def publish(remote: str, selected: str): f::Step =
    h::cli(local, h::publishCommand, "", List("pending", "plan", remote, "scale-result", selected,
      "--receipt-ref", receipt))
  pure def ref(role: str, name: str, tip: str): f::Step = h::ref(role, name, "", tip)
  pure def missingCommit(label: str, role: str, id: str): f::Step =
    h::missing(label, "commit", List(role, id))
  pure val selectedHead = "worker head does not point to the selected result commit"
  // The local CAS would admit a write. Only the wrong source ID rejects it.
  pure val wrongSource = h::reject("wrong-source-result", fetch(local, "peer", "result", "result"),
    List(fetchCommand, selectedHead))
  pure val accepted = publish("peer", "result")
  pure val retry = f::receive("receipt-retry-offline", accepted, "result", "same")

  pure val requests = List(
    f::seed(local, "main", "private", "90", List()),
    f::seed(worker, "main", "worker-main", "99", List()),
    f::seed(local, "scale-result", "unrelated", "81", List()),
    h::cli(local, "record-sum", "sum", List("producer", "7", "5")),
    h::plan("pending", "plan", "example.scale.decomposed@1"),
    h::plan("decoy-plan", "decoy-plan-id", "example.scale.direct@1"),
    h::planReport("pending", "plan", "request"), h::planReport("decoy-plan", "decoy-plan-id", "decoy-request"),
    h::reject("wrong-plan-push", push("pending", "decoy-plan-id", "scale-stage", "absent"),
      List(pushCommand, "plan ref does not point to the expected plan commit")),
    h::reject("staging-not-main", push("pending", "plan", "main", "worker-main"),
      List(pushCommand, "worker staging head must differ from main")),
    f::receive("portable-request", push("pending", "plan", "scale-stage", "absent"), "request", "changed"),
    h::reject("stale-staging", push("pending", "plan", "scale-stage", "absent"), List(pushCommand, "invalid_state")),
    // Incremental same-tip push atomically adds its fresh historical receipt.
    f::receive("same-staging", push("pending", "plan", "scale-stage", "request"), "request", "changed"),
    ref(local, "pending", "plan"), ref(worker, "main", "worker-main"), ref(worker, "scale-stage", "request"),
    h::missing("no-plan-ref", "ref", List(worker, "pending", "")),
    missingCommit("no-plan-object", worker, "plan"), missingCommit("no-private-main", worker, "private"),
    h::missing("no-automatic-work", "ref", List(worker, "scale-result", "")),
    h::reject("worker-exact-selection", h::work("scale-stage", "decoy-request", "scale-result", ""),
      List("work-scale", "incoming ref does not point to the expected request commit")),
    h::work("scale-stage", "request", "scale-result", "result"),
    h::reject("divergent-staging", push("decoy-plan", "decoy-plan-id", "scale-stage", "request"),
      List(pushCommand, "invalid_state")),
    f::receive("ok", push("decoy-plan", "decoy-plan-id", "decoy-stage", "absent"), "decoy-request", "changed"),
    h::work("decoy-stage", "decoy-request", "decoy-result", "decoy")
  )

  pure val results = List(
    h::reject("missing-worker-head", h::cli(local, fetchCommand, "", List("unknown-result", "peer", "result", "absent")),
      List(fetchCommand, "not_found")),
    f::receive("exact-result", fetch(local, "peer", "result", "absent"), "result", "changed"),
    f::receive("same-tracking", fetch(local, "peer", "result", "result"), "result", "same"),
    h::reject("stale-same-tracking", fetch(local, "peer", "result", "absent"), List(fetchCommand, "invalid_state")),
    ref(local, "main", "private"), ref(local, "scale-result", "unrelated"),
    h::ref(local, "scale-result", "peer", "result"), missingCommit("no-worker-main", local, "worker-main"),
    h::point(worker, "scale-result", "decoy"),
    missingCommit("decoy-not-yet-imported", local, "decoy"),
    wrongSource,
    missingCommit("no-unselected-result-object", local, "decoy"),
    // With no receiving repository, opening it first would mask wrong selection.
    h::reject("wrong-result-before-open", fetch("missing", "peer", "result", "absent"),
      List(fetchCommand, selectedHead)),
    h::reject("missing-destination", fetch("missing", "peer", "decoy", "absent"), List(fetchCommand, "not_found")),
    h::reject("stale-tracking-cas", fetch(local, "peer", "decoy", "absent"), List(fetchCommand, "invalid_state")),
    missingCommit("no-stale-result-object", local, "decoy"),
    f::receive("tracking-replaced", fetch(local, "peer", "decoy", "result"), "decoy", "changed"),
    f::receive("ok", fetch(local, "other", "decoy", "absent"), "decoy", "changed"),
    h::point(worker, "scale-result", "result"),
    f::receive("ok", fetch(local, "peer", "result", "decoy"), "result", "changed"),
    { ...f::request("hide", List(worker)), output: List(List(f::text("absent"))) }
  )

  pure val publication = List(
    { ...h::tracked(h::inspectCommand, "plan", "peer", "result"), label: "inspect-offline", destination: "same",
      output: List(List(f::id("result"), f::id("request"), f::id("sum"), f::id("private")),
        List(f::text("example.sum@1"), f::text("12")), List(f::text("example.scale.decomposed@1"), f::text("36"))) },
    h::reject("stale-tracking", publish("other", "result"),
      List(h::publishCommand, "tracking ref does not point to the selected result commit")),
    h::reject("wrong-request", publish("other", "decoy"),
      List(h::publishCommand, "result does not retain the expected request commit")),
    h::point(local, "main", "unrelated"),
    h::reject("stale-main", accepted, List(h::publishCommand, "main does not point to the expected commit")),
    h::plan("replacement", "replacement-id", "example.scale.decomposed@1"),
    h::point(local, "main", "private"), h::point(local, "pending", "replacement-id"),
    h::reject("stale-plan", accepted, List(h::publishCommand, "plan ref does not point to the expected plan commit")),
    h::missing("no-receipt-after-rejections", "ref", List(local, receipt, "")),
    h::point(local, "pending", "plan"),
    { ...accepted, call: { ...accepted.call, op: "lost_cli" }, label: "publish-offline-reply-lost" },
    h::missing("plan-consumed", "ref", List(local, "pending", "")),
    ref(local, "main", "result"), ref(local, "scale-result", "unrelated"), ref(local, "producer", "sum"),
    h::ref(local, "scale-result", "peer", "result"), h::ref(local, "scale-result", "other", "decoy"),
    { ...h::cli(local, "inspect", "", List(receipt)), label: "receipt-inspect", destination: "same", output: List(
      List(f::text("commit"), f::capture("receipt-id")),
      List(f::text("plan_commit"), f::id("plan")), List(f::text("plan_ref"), f::text("pending")),
      List(f::text("publication_kind"), f::text("scale-tracked-publication-v1")),
      List(f::text("remote_label"), f::text("peer")), List(f::text("result_commit"), f::id("result")),
      List(f::text("tracking_ref"), f::text("scale-result"))) },
    ref(local, receipt, "receipt-id"), retry
  )

  pure val scenarios = List(requests.concat(results).concat(publication))
  var histories: List[List[f::Request]]
  action init = histories' = scenarios.foldl(List(), (out, history) =>
    out.append(history.foldl(List(), (steps, stepDef) => steps.append(stepDef.call))))
  action step = histories' = histories
}
