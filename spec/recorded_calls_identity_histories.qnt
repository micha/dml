// Current implementations share stored-input semantics, including non-arithmetic
// producer evidence and signed-I64 extremes. Native replay calls stay one per step.
module recorded_calls_identity_histories {
  import recorded_calls_fixtures.* from "./recorded_calls_fixtures"

  type Case = { stored: (str, int), factor: (str, int), value: int, overflow: bool }
  pure val implementations = List("example.scale.direct@1", "example.scale.decomposed@1")
  pure val cases: List[Case] = List(
    { stored: ("-17", -17), factor: ("6", 6), value: -102, overflow: false },
    { stored: ("0", 0), factor: ("-9223372036854775808", -9223372036854775808), value: 0, overflow: false },
    { stored: ("0", 0), factor: ("9223372036854775807", 9223372036854775807), value: 0, overflow: false },
    { stored: ("1", 1), factor: ("-9223372036854775808", -9223372036854775808), value: -9223372036854775808, overflow: false },
    { stored: ("-1", -1), factor: ("-9223372036854775808", -9223372036854775808), value: 0, overflow: true },
    { stored: ("9223372036854775807", 9223372036854775807), factor: ("-1", -1), value: -9223372036854775807, overflow: false },
    { stored: ("-9223372036854775808", -9223372036854775808), factor: ("1", 1), value: -9223372036854775808, overflow: false },
    { stored: ("-9223372036854775808", -9223372036854775808), factor: ("-1", -1), value: 0, overflow: true },
    { stored: ("9223372036854775807", 9223372036854775807), factor: ("0", 0), value: 0, overflow: false }
  )

  pure def producer(stored: str): List[Request] = openRepo("source", "create", "write")
    .concat(putLiteral("string", "example.sum@1", "implementation-datum", "implementation-node"))
    .concat(putLiteral("i64", "2", "left-datum", "left-node"))
    .concat(putLiteral("i64", "3", "right-datum", "right-node"))
    .concat(putLiteral("i64", stored, "root-datum", "root-node"))
    .concat(putObject("dag", List("root-node", "implementation", "implementation-node", "a", "left-node", "b", "right-node"), "stored-sum-dag"))
    .concat(putObject("tree", List("recorded-sum-v1", "stored-sum-dag"), "stored-sum-tree"))
    .concat(putObject("commit", List("stored-sum-tree"), "stored-sum-commit"))
    .append(pin("producer", "stored-sum-commit")).concat(closeRepo("source", "txn_commit"))

  pure def history(c: Case, implementation: str): List[Request] = producer(c.stored._1).concat(List(
    source("request_scale", List("producer", "native:stored-sum-commit", "plan", c.factor._1, "--implementation", implementation)),
    source("export_request", List("plan", "plan", "request.dmll")),
    worker("stage_input", List("incoming", "request.dmll")),
    worker("work_scale", List("incoming", "plan", "result"))
  )).concat(if (c.overflow) List() else List(worker("inspect", List("result"))))
  pure val identityHistories = cases.foldl(List(), (out, c) => implementations.foldl(out,
    (rows, implementation) => rows.append(history(c, implementation))))
  var histories: List[List[Request]]
  action init = histories' = identityHistories
  action step = histories' = histories
}
