module recorded_scale_ssh_histories {
  import recorded_transport_histories as f from "./recorded_transport_histories"

  pure val requester = "sender"
  pure val worker = "receiver"
  pure val pushCommand = "push-scale-request"
  pure val fetchCommand = "fetch-scale-result"
  pure val inspectCommand = "inspect-tracked-scale"
  pure val publishCommand = "publish-tracked-scale"

  pure def cli(role: str, command: str, capture: str, args: List[str]): f::Step = {
    ...f::request("cli", List(role, command, capture).concat(args)), source: "same", destination: "changed",
    output: if (capture == "") List() else List(List(f::capture(capture)))
  }
  pure def reject(label: str, stepDef: f::Step, diagnostic: List[str]): f::Step = {
    ...stepDef, label: label, code: 1, diagnostic: diagnostic, output: List(), destination: "same"
  }
  pure def ref(role: str, name: str, remote: str, tip: str): f::Step = {
    ...f::request("ref", List(role, name, remote)), output: List(List(f::id(tip)))
  }
  pure def missing(label: str, op: str, args: List[str]): f::Step = {
    ...f::request(op, args), label: label, code: 1, diagnostic: List(op, "not_found")
  }
  pure def plan(ref: str, alias: str, version: str): f::Step =
    cli(requester, "request-scale", alias, List("producer", "sum", ref, "3", "--implementation", version))
  pure def planReport(ref: str, alias: str, request: str): f::Step = {
    ...cli(requester, "inspect", request, List(ref)), destination: "same",
    output: List(List(f::id(alias), f::capture(request), f::id("sum"), f::id("private")),
      List(f::text("example.sum@1"), f::text("12")))
  }
  pure def push(planRef: str, planId: str, staging: str, expected: str): f::Step =
    cli(requester, pushCommand, "", List(planRef, planId, staging, expected))
  pure def work(staging: str, request: str, out: str, result: str): f::Step =
    cli(worker, "work-scale", result, List(staging, request, out))
  pure def fetch(label: str, result: str, remote: str, expected: str): f::Step = {
    ...cli(requester, fetchCommand, "", List("scale-result", remote, result, expected)),
    label: label, output: List(List(f::id(result)))
  }
  pure def tracked(command: str, planId: str, remote: str, result: str): f::Step =
    cli(requester, command, "", List("pending", planId, remote, "scale-result", result))
  pure def point(role: str, refName: str, alias: str): f::Step = f::request("point", List(role, refName, alias))

  pure val scenario = List(
    f::seed(requester, "main", "private", "90", List()),
    f::seed(worker, "main", "worker-main", "99", List()),
    f::seed(requester, "scale-result", "local-only", "81", List()),
    cli(requester, "record-sum", "sum", List("producer", "7", "5")),
    plan("pending", "plan", "example.scale.decomposed@1"),
    plan("decoy-plan", "decoy-plan-id", "example.scale.direct@1"),
    planReport("pending", "plan", "request"),
    planReport("decoy-plan", "decoy-plan-id", "decoy-request"),
    reject("wrong-plan-push", push("pending", "decoy-plan-id", "scale-stage", "absent"),
      List(pushCommand, "plan ref does not point to the expected plan commit")),
    reject("staging-is-not-main", push("pending", "plan", "main", "worker-main"),
      List(pushCommand, "worker staging head must differ from main")),
    { ...push("pending", "plan", "scale-stage", "absent"), label: "portable-push", output: List(List(f::id("request"))) },
    ref(requester, "pending", "", "plan"),
    ref(worker, "main", "", "worker-main"),
    ref(worker, "scale-stage", "", "request"),
    missing("no-plan-ref", "ref", List(worker, "pending", "")),
    missing("no-plan-object", "commit", List(worker, "plan")),
    missing("no-private-main-object", "commit", List(worker, "private")),
    missing("no-ssh-work", "ref", List(worker, "scale-result", "")),
    reject("worker-exact-selection", work("scale-stage", "sum", "scale-result", ""),
      List("work-scale", "incoming ref does not point to the expected request commit")),
    work("scale-stage", "request", "scale-result", "result"),
    reject("divergent-staging", push("decoy-plan", "decoy-plan-id", "scale-stage", "request"),
      List(pushCommand, "remote", "invalid_state")),
    { ...push("decoy-plan", "decoy-plan-id", "decoy-stage", "absent"), output: List(List(f::id("decoy-request"))) },
    work("decoy-stage", "decoy-request", "decoy-result", "decoy"),
    fetch("exact-fetch", "result", "peer", "absent"),
    ref(requester, "main", "", "private"),
    ref(requester, "scale-result", "", "local-only"),
    ref(requester, "scale-result", "peer", "result"),
    point(worker, "scale-result", "decoy"),
    reject("worker-head-moved", fetch("", "result", "peer", "result"),
      List(fetchCommand, "worker head does not point to the selected result commit")),
    reject("stale-fetch-expectation", fetch("", "decoy", "peer", "absent"), List(fetchCommand, "invalid_state")),
    fetch("ok", "decoy", "peer", "result"),
    reject("tracking-moved", tracked(publishCommand, "plan", "peer", "result"),
      List(publishCommand, "tracking ref does not point to the selected result commit")),
    fetch("ok", "decoy", "mirror", "absent"),
    point(worker, "scale-result", "result"),
    fetch("ok", "result", "peer", "decoy"),
    { ...f::request("hide", List(worker)), output: List(List(f::text("absent"))) },
    { ...tracked(inspectCommand, "plan", "peer", "result"), label: "inspect-offline", destination: "same",
      output: List(List(f::id("result"), f::id("request"), f::id("sum"), f::id("private")),
        List(f::text("example.sum@1"), f::text("12")), List(f::text("example.scale.decomposed@1"), f::text("36"))) },
    reject("wrong-request", tracked(publishCommand, "plan", "mirror", "decoy"),
      List(publishCommand, "result does not retain the expected request commit")),
    point(requester, "main", "local-only"),
    reject("stale-main", tracked(publishCommand, "plan", "peer", "result"),
      List(publishCommand, "main does not point to the expected commit")),
    plan("replacement", "replacement-id", "example.scale.decomposed@1"),
    point(requester, "main", "private"),
    point(requester, "pending", "replacement-id"),
    reject("plan-moved", tracked(publishCommand, "plan", "peer", "result"),
      List(publishCommand, "plan ref does not point to the expected plan commit")),
    point(requester, "pending", "plan"),
    { ...tracked(publishCommand, "plan", "peer", "result"), label: "publish-offline",
      output: List(List(f::id("result"))) },
    missing("plan-consumed", "ref", List(requester, "pending", "")),
    ref(requester, "main", "", "result"),
    ref(requester, "scale-result", "", "local-only"),
    ref(requester, "scale-result", "peer", "result"),
    ref(requester, "scale-result", "mirror", "decoy"),
    ref(requester, "producer", "", "sum"),
    ref(requester, "decoy-plan", "", "decoy-plan-id")
  )
  pure val scenarios = List(scenario)
  var histories: List[List[f::Request]]
  action init = histories' = scenarios.foldl(List(), (out, history) =>
    out.append(history.foldl(List(), (steps, stepDef) => steps.append(stepDef.call))))
  action step = histories' = histories
}
