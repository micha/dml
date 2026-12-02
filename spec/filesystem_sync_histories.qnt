module filesystem_sync_histories {
  type Request = { op: str, args: List[str] }
  type Cell = { kind: str, value: str }
  type Step = { call: Request, label: str, code: int, diagnostic: List[str],
    output: List[List[Cell]], source: str, destination: str }

  pure def text(value: str): Cell = { kind: "text", value: value }
  pure def id(value: str): Cell = { kind: "id", value: value }
  pure def capture(value: str): Cell = { kind: "capture", value: value }
  pure def request(op: str, args: List[str]): Step = {
    call: { op: op, args: args }, label: "ok", code: 0, diagnostic: List(), output: List(),
    source: "unobserved", destination: "unobserved"
  }
  pure def seed(role: str, ref: str, alias: str, value: str, parents: List[str]): Step = {
    ...request("seed", List(role, ref, alias, value).concat(parents)), output: List(List(capture(alias)))
  }
  pure def move(ref: str, alias: str): Step = request("point", List("sender", ref, alias))
  pure def sync(direction: str, ref: str, target: str, expected: str): Step = {
    ...request("sync", List(direction, "sender", ref, "receiver", target, expected)), source: "same"
  }
  pure def receive(label: str, stepDef: Step, alias: str, destination: str): Step = {
    ...stepDef, label: label, output: List(List(id(alias))), destination: destination
  }
  pure def reject(label: str, stepDef: Step, stage: str, status: str): Step = {
    ...stepDef, label: label, code: 1, diagnostic: List(stage, status), destination: "same"
  }
  pure def tip(role: str, ref: str): Step = {
    ...request("tip", List(role, ref)), source: "same", destination: "same"
  }
  pure def push(ref: str, expected: str): Step = sync("push", ref, "main", expected)
  pure def fetch(ref: str, remote: str, expected: str): Step = sync("fetch", ref, remote, expected)
  pure def selecting(stepDef: Step, selected: str): Step = {
    ...stepDef, call: { ...stepDef.call, args: stepDef.call.args.append(selected) }
  }
  pure def pushId(expected: str): Step = sync("push-id", "", "main", expected)
  pure def badSourceId(label: str, stepDef: Step, detail: str): Step = {
    ...reject(label, stepDef, "error", detail), code: 2
  }
  pure def applyTracking(ref: str, selected: str, localHead: str, expected: str): Step = {
    ...request("apply_tracking", List("origin", ref, selected, localHead, expected)), source: "same"
  }
  pure def inspectTracking(label: str, ref: str, selected: str, localHead: str, old: Cell, parents: List[str]): Step = {
    ...request("inspect_tracking", List("origin", ref, localHead)), label: label, source: "same", destination: "same",
    output: List(List(text("tracking"), id(selected)), List(text("head"), old))
      .concat(parents.foldl(List(), (rows, parent) => rows.append(List(text("parent"), id(parent)))))
  }
  pure val hideSender = { ...request("hide", List("sender")), output: List(List(text("absent"))) }
  pure def collect(removed: str): Step = {
    ...request("collect", List("receiver")), output: List(List(text(removed)))
  }
  pure def commit(alias: str, value: str, parents: List[str]): List[Cell] =
    parents.foldl(List(id(alias), text("1"), text("736e617073686f74"), text(value)),
      (row, parent) => row.append(id(parent)))
  pure def inspect(label: str, ref: str, remote: str, tip: str, graph: List[List[Cell]]): Step = {
    ...request("inspect", List("receiver", ref, remote)), label: label, output: List(List(id(tip))).concat(graph)
  }

  pure val branchHistory = List(
    seed("sender", "main", "root", "10", List()),
    seed("sender", "left", "left", "20", List("root")),
    seed("sender", "right", "right", "30", List("root"))
  )
  pure val root = commit("root", "10", List())
  pure val left = commit("left", "20", List("root"))
  pure val right = commit("right", "30", List("root"))
  pure val merge = commit("merge", "40", List("left", "right"))
  pure val local = commit("local", "99", List())

  pure val pushHistory = branchHistory.concat(List(
    seed("sender", "merge", "merge", "40", List("left", "right")),
    reject("tip-uninitialized", tip("receiver", "main"), "source", "not_found"),
    receive("tip-exact", tip("sender", "main"), "root", "same"),
    reject("push-uninitialized", push("main", "absent"), "destination", "not_found"),
    request("init_repo", List("receiver")),
    receive("push-create", push("main", "absent"), "root", "changed"),
    receive("push-same", push("main", "root"), "root", "same"),
    reject("push-same-stale", push("main", "absent"), "destination", "invalid_state"),
    receive("push-fast-forward", push("right", "root"), "right", "changed"),
    reject("push-divergent", push("left", "right"), "destination", "invalid_state"),
    reject("push-stale", push("merge", "root"), "destination", "invalid_state"),
    receive("push-second-parent", push("merge", "right"), "merge", "changed"),
    reject("push-missing", push("missing", "merge"), "source", "not_found"),
    hideSender,
    collect("0"),
    inspect("push-retained", "main", "", "merge", List(merge, left, right, root))
  ))

  pure val fetchHistory = branchHistory.concat(List(
    seed("receiver", "main", "local", "99", List()),
    move("main", "left"),
    receive("fetch-create", fetch("main", "origin", "absent"), "left", "changed"),
    receive("ok", fetch("main", "mirror", "absent"), "left", "changed"),
    receive("ok", fetch("left", "origin", "absent"), "left", "changed"),
    move("main", "right"),
    receive("tip-after-move", tip("sender", "main"), "right", "same"),
    reject("fetch-stale", fetch("main", "origin", "root"), "destination", "invalid_state"),
    receive("fetch-divergent", fetch("main", "origin", "left"), "right", "changed"),
    receive("fetch-same", fetch("main", "origin", "right"), "right", "same"),
    move("main", "root"),
    receive("fetch-rewind", fetch("main", "origin", "right"), "root", "changed"),
    request("unpin", List("sender", "main", "root")),
    reject("tip-missing", tip("sender", "main"), "source", "not_found"),
    reject("fetch-missing", fetch("main", "origin", "root"), "source", "not_found"),
    hideSender,
    collect("5"),
    inspect("fetch-local-head", "main", "", "local", List(local)),
    inspect("fetch-retained", "main", "origin", "root", List(root)),
    inspect("fetch-other-remote", "main", "mirror", "left", List(left, root)),
    inspect("fetch-other-ref", "left", "origin", "left", List(left, root))
  ))

  pure val applyHistory = branchHistory.concat(List(
    seed("sender", "merge", "merge", "40", List("left", "right")),
    request("init_repo", List("receiver")),
    receive("ok", push("right", "absent"), "right", "changed"),
    receive("ok", fetch("merge", "origin", "absent"), "merge", "changed"),
    receive("ok", fetch("left", "mirror", "absent"), "left", "changed"),
    inspectTracking("inspect-tracking", "merge", "merge", "main", id("right"), List("left", "right")),
    request("point", List("receiver", "main", "root")),
    reject("apply-stale-head", applyTracking("merge", "merge", "main", "right"), "apply", "invalid_state"),
    request("point", List("receiver", "main", "right")),
    move("merge", "root"),
    receive("ok", fetch("merge", "origin", "merge"), "root", "changed"),
    reject("apply-stale-tracking", applyTracking("merge", "merge", "main", "right"), "apply", "invalid_state"),
    inspectTracking("inspect-rewound", "merge", "root", "main", id("right"), List()),
    reject("apply-rewind", applyTracking("merge", "root", "main", "right"), "apply", "invalid_state"),
    move("merge", "merge"),
    receive("ok", fetch("merge", "origin", "root"), "merge", "changed"),
    hideSender,
    inspectTracking("inspect-offline", "merge", "merge", "main", id("right"), List("left", "right")),
    receive("apply-second-parent", applyTracking("merge", "merge", "main", "right"), "merge", "changed"),
    receive("apply-same", applyTracking("merge", "merge", "main", "merge"), "merge", "same"),
    inspectTracking("inspect-unresolved", "merge", "merge", "reviewed", text("unresolved"), List("left", "right")),
    receive("apply-create", applyTracking("merge", "merge", "reviewed", "absent"), "merge", "changed"),
    collect("0"),
    inspect("apply-retained", "main", "", "merge", List(merge, left, right, root)),
    inspect("apply-tracking-unchanged", "merge", "origin", "merge", List(merge, left, right, root)),
    inspect("apply-other-tracking-unchanged", "left", "mirror", "left", List(left, root))
  ))

  pure val exactHistory = branchHistory.concat(List(
    receive("ok", tip("sender", "main"), "root", "same"),
    move("main", "left"),
    reject("exact-fetch-source-moved", selecting(fetch("main", "origin", "absent"), "root"), "source", "invalid_state"),
    seed("receiver", "private", "local", "99", List()),
    badSourceId("exact-fetch-invalid-id", selecting(fetch("main", "origin", "absent"), "bad-id"),
      "argument --source-id: expected a 32-digit hexadecimal commit ID"),
    receive("exact-fetch-selected", selecting(fetch("main", "origin", "absent"), "left"), "left", "changed"),
    reject("exact-fetch-stale-destination", selecting(fetch("main", "origin", "absent"), "left"),
      "destination", "invalid_state"),
    badSourceId("exact-push-both-selectors", selecting(push("main", "absent"), "root"),
      "argument --source-id: not allowed with argument source_ref"),
    badSourceId("exact-push-neither-selector", pushId("absent"), "one of the arguments source_ref --source-id is required"),
    receive("exact-push-by-id", selecting(pushId("absent"), "root"), "root", "changed"),
    reject("exact-push-missing-id", selecting(pushId("root"), "ffffffffffffffffffffffffffffffff"), "source", "not_found"),
    request("unpin", List("sender", "main", "left")),
    reject("exact-fetch-missing-source", selecting(fetch("main", "origin", "left"), "left"), "source", "not_found"),
    hideSender,
    collect("0"),
    inspect("exact-push-retained", "main", "", "root", List(root)),
    inspect("exact-fetch-retained", "main", "origin", "left", List(left, root)),
    inspect("exact-other-head", "private", "", "local", List(local))
  ))

  pure val scenarios = List(pushHistory, fetchHistory, applyHistory, exactHistory)
  var histories: List[List[Request]]
  action init = histories' = scenarios.foldl(List(), (out, history) =>
    out.append(history.foldl(List(), (steps, stepDef) => steps.append(stepDef.call))))
  action step = histories' = histories
}
