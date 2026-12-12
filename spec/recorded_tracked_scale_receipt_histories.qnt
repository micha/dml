module recorded_tracked_scale_receipt_histories {
  import recorded_transport_histories as f from "./recorded_transport_histories"
  import recorded_scale_ssh_histories as h from "./recorded_scale_ssh_histories"

  pure val local = h::requester
  pure val worker = h::worker
  pure val publish = h::publishCommand
  pure val filePublish = "publish-requested-scale"
  pure val key = "scale-result" // Same spelling as the tracking name, different namespace.
  pure val profile = "scale-tracked-publication-v1"
  pure val names = List("plan_ref", "plan_commit", "remote_label", "tracking_ref", "result_commit")
  pure val mismatch = "receipt does not match the requested tracked publication"
  pure val wrongRole = "expected a parentless scale-tracked-publication-v1 receipt"
  pure val staleMain = "main does not point to the expected commit"
  pure def attempt(pin: str, plan: str, remote: str, trackingName: str, result: str, receipt: str): f::Step =
    h::cli(local, publish, "", List(pin, plan, remote, trackingName, result)
      .concat(if (receipt == "") List() else List("--receipt-ref", receipt)))
  pure val first = attempt("pending", "plan", "peer", "scale-result", "result", key)
  pure def reject(label: str, stepDef: f::Step, detail: str): f::Step =
    h::reject(label, stepDef, List(publish, detail))
  pure def rejected(label: str, receipt: str, detail: str): f::Step =
    reject(label, attempt("pending", "plan", "peer", "scale-result", "result", receipt), detail)
  pure def retry(label: str): f::Step = { ...first, label: label, destination: "same",
    output: List(List(f::id("result"))) }
  pure def pin(name: str, alias: str): f::Step = f::request("pin", List(local, name, alias))
  pure def unpin(name: str, alias: str): f::Step = f::request("unpin", List(local, name, alias))
  pure def track(remote: str, name: str, id: str, old: str): f::Step = {
    ...f::request("track", List(local, remote, name, id, old)), output: List(List(f::id(id))) }
  pure def localMain(id: str): f::Step = h::point(local, "main", id)
  pure def fetched(remote: str, result: str): f::Step = h::fetch("ok", result, remote, "absent")
  pure def inspect(keyRef: str): f::Step = { ...h::cli(local, "inspect", "", List(keyRef)), destination: "same" }
  pure def row(name: str, value: f::Cell): List[f::Cell] = List(f::text(name), value)
  pure def trackedReport(label: str): f::Step = { ...inspect(key), label: label, output: List(
    row("commit", f::id("tracked-receipt")), row("plan_commit", f::id("plan")),
    row("plan_ref", f::text("pending")), row("publication_kind", f::text(profile)),
    row("remote_label", f::text("peer")), row("result_commit", f::id("result")),
    row("tracking_ref", f::text("scale-result"))) }
  pure def graphNode(name: str, root: bool, value: f::Cell): List[f::Cell] =
    List(f::text(name), f::text(if (root) "root" else "binding"), f::text("literal"), f::text("6"), value)
  pure def graph(ref: str, capture: str, commit: f::Cell, parents: str, root: str, label: str): f::Step = {
    ...f::request("receipt_graph", List(local, ref, capture).concat(names)), label: label, output: List(
      List(commit, f::text(parents), f::text("1"), f::text(profile), f::text("5")),
      graphNode("plan_ref", root == "plan_ref", f::text("pending")),
      graphNode("plan_commit", false, f::id("plan")), graphNode("remote_label", false, f::text("peer")),
      graphNode("tracking_ref", false, f::text("scale-result")),
      graphNode("result_commit", root == "result_commit", f::id("result"))) }
  pure def clone(out: str, root: str, parent: str): f::Step =
    f::request("clone_receipt", List(local, key, out, root, parent).concat(names))
  pure def fileAttempt(receipt: str): f::Step = h::cli(local, filePublish, "",
    List("pending", "plan", "returned", "result", "--receipt-ref", receipt))

  pure val inputs = List(
    f::seed(local, "main", "private", "90", List()),
    f::seed(worker, "main", "worker-main", "99", List()),
    f::seed(local, "independent", "local-tip", "81", List()),
    h::cli(local, "record-sum", "sum", List("producer", "7", "5")),
    h::plan("pending", "plan", "example.scale.decomposed@1"),
    h::plan("decoy-plan", "decoy-plan-id", "example.scale.direct@1"),
    h::planReport("pending", "plan", "request"), h::planReport("decoy-plan", "decoy-plan-id", "decoy-request"),
    { ...h::push("pending", "plan", "scale-stage", "absent"), output: List(List(f::id("request"))) },
    { ...h::push("decoy-plan", "decoy-plan-id", "decoy-stage", "absent"), output: List(List(f::id("decoy-request"))) },
    h::work("scale-stage", "request", "scale-result", "result"),
    h::work("decoy-stage", "decoy-request", "decoy-result", "decoy"),
    { ...fetched("peer", "result"), label: "exact-fetch" },
    h::point(worker, "scale-result", "decoy"), fetched("different-request", "decoy"),
    { ...f::request("hide", List(worker)), output: List(List(f::text("absent"))) }
  )

  pure val firstPublication = List(
    rejected("alias-main", "main", "plan, receipt, and main refs must be distinct"),
    rejected("alias-plan", "pending", "plan, receipt, and main refs must be distinct"),
    rejected("occupied", "producer", wrongRole),
    reject("wrong-request", attempt("pending", "plan", "different-request", "scale-result", "decoy", key),
      "result does not retain the expected request commit"),
    track("peer", "scale-result", "decoy", "result"),
    rejected("stale-tracking", key, "tracking ref does not point to the selected result commit"),
    track("peer", "scale-result", "result", "decoy"),
    // Having main at the requested result is not a receipt or a live plan match.
    localMain("result"), rejected("stale-main-rolls-back", key, staleMain),
    h::missing("no-receipt-after-failure", "ref", List(local, key, "")),
    localMain("local-tip"), h::plan("recaptured", "new-plan", "example.scale.decomposed@1"),
    localMain("private"), h::point(local, "pending", "new-plan"),
    rejected("stale-plan", key, "plan ref does not point to the expected plan commit"),
    h::point(local, "pending", "plan"),
    { ...first, call: { ...first.call, op: "lost_cli" }, label: "first-reply-discarded" },
    h::missing("plan-consumed", "ref", List(local, "pending", "")),
    h::ref(local, "main", "", "result"), h::ref(local, "scale-result", "peer", "result"),
    h::ref(local, "scale-result", "different-request", "decoy"), h::ref(local, "independent", "", "local-tip"),
    graph(key, "tracked-receipt", f::capture("tracked-receipt"), "0", "result_commit", "receipt-native"),
    trackedReport("receipt-inspect"), retry("lost-reply-retry"),
    rejected("no-flag-not-a-retry", "", "not_found"), rejected("unused-key-not-a-retry", "unused-key", "not_found"),
    h::missing("ok", "ref", List(local, "unused-key", ""))
  )

  pure val conflicts = List(
    localMain("private"), pin("pending", "plan"), pin("other-plan", "plan"),
    track("mirror", "scale-result", "result", ""), track("peer", "other-head", "result", ""),
    retry("all-live-guards-restored"),
    reject("different-plan-name", attempt("other-plan", "plan", "peer", "scale-result", "result", key), mismatch),
    reject("different-remote", attempt("pending", "plan", "mirror", "scale-result", "result", key), mismatch),
    reject("different-tracking-name", attempt("pending", "plan", "peer", "other-head", "result", key), mismatch),
    reject("different-result-id", attempt("pending", "plan", "peer", "scale-result", "decoy", key), mismatch),
    localMain("local-tip"), h::point(local, "pending", "new-plan"),
    reject("different-plan-id", attempt("pending", "new-plan", "peer", "scale-result", "result", key), mismatch),
    localMain("private"), h::point(local, "pending", "plan"),
    clone("wrong-root", "plan_ref", ""), clone("parented", "result_commit", "sum"),
    graph("wrong-root", "", f::capture("wrong-root-id"), "0", "plan_ref", "wrong-root-fixture"),
    graph("parented", "", f::capture("parented-id"), "1", "result_commit", "parented-fixture"),
    rejected("malformed-root", "wrong-root", "tracked publication receipt has the wrong DAG layout"),
    h::reject("malformed-inspect", inspect("wrong-root"), List("inspect", "tracked publication receipt has the wrong DAG layout")),
    rejected("malformed-parent", "parented", wrongRole),
    pin("returned", "result"),
    h::reject("tracked-is-not-file", fileAttempt(key), List(filePublish, "expected a parentless scale-publication-v1 receipt")),
    { ...fileAttempt("file-ack"), label: "file-publication-unchanged", output: List(List(f::id("result"))) },
    h::ref(local, "main", "", "result"), h::missing("ok", "ref", List(local, "pending", "")),
    h::missing("ok", "ref", List(local, "returned", "")),
    { ...inspect("file-ack"), label: "file-report-unchanged", output: List(
      row("commit", f::capture("file-receipt")), row("plan_commit", f::id("plan")), row("plan_ref", f::text("pending")),
      row("result_commit", f::id("result")), row("staging_ref", f::text("returned"))) },
    localMain("private"), pin("pending", "plan"), rejected("file-is-not-tracked", "file-ack", wrongRole)
  )

  pure val afterCollection = List(
    localMain("local-tip"), h::point(local, "pending", "local-tip"), unpin("other-plan", "plan"),
    unpin("recaptured", "new-plan"), unpin("decoy-plan", "decoy-plan-id"),
    track("peer", "scale-result", "decoy", "result"), track("mirror", "scale-result", "decoy", "result"),
    track("peer", "other-head", "decoy", "result"),
    { ...f::request("collect", List(local)), label: "collected" },
    h::missing("old-plan-reclaimed", "commit", List(local, "plan")),
    h::missing("old-result-reclaimed", "commit", List(local, "result")),
    h::missing("old-main-reclaimed", "commit", List(local, "private")),
    retry("retry-after-reclamation"), trackedReport("inspect-after-reclamation"),
    graph(key, "", f::id("tracked-receipt"), "0", "result_commit", "retained-native-receipt"),
    h::ref(local, "main", "", "local-tip"), h::ref(local, "pending", "", "local-tip"),
    h::ref(local, "scale-result", "peer", "decoy"), h::ref(local, "producer", "", "sum")
  )

  pure val oneShot = List(
    h::plan("oneshot", "oneshot-plan", "example.scale.direct@1"),
    { ...attempt("oneshot", "oneshot-plan", "peer", "scale-result", "decoy", ""), label: "oneshot-published",
      output: List(List(f::id("decoy"))) },
    h::ref(local, "main", "", "decoy"), h::missing("ok", "ref", List(local, "oneshot", "")),
    reject("no-retroactive-receipt", attempt("oneshot", "oneshot-plan", "peer", "scale-result", "decoy", "never-recorded"),
      "not_found"),
    h::missing("still-no-receipt", "ref", List(local, "never-recorded", ""))
  )

  pure val scenarios = List(inputs.concat(firstPublication).concat(conflicts).concat(afterCollection).concat(oneShot))
  var histories: List[List[f::Request]]
  action init = histories' = scenarios.foldl(List(), (out, history) =>
    out.append(history.foldl(List(), (steps, stepDef) => steps.append(stepDef.call))))
  action step = histories' = histories
}
