module recorded_calls_identity_rules {
  import recorded_calls_identity_histories as h from "./recorded_calls_identity_histories"
  import recorded_calls_rules as r from "./recorded_calls_rules"

  type Attempt = (r::Attempt)
  type Observation = { scenario: int, attempts: List[Attempt] }
  pure val overflowDiagnostics = List(
    "work-scale: example.scale.direct@1 result is not a signed 64-bit integer",
    "work-scale: example.scale.decomposed@1 result is not a signed 64-bit integer")

  // The oracle uses the deliberately supplied stored scalar, never a+b and
  // never a production evaluator. Case outputs and overflow outcomes are literals.
  pure def storedResult(a: Attempt, c: h::Case, implementation: str, sumDag: str): bool =
    if (a.calls.length() != 2) false else {
      val summed = a.calls[0]
      val scaled = a.calls[1]
      all {
        summed.dag == sumDag, summed.implementation == "example.sum@1", summed.resultValue == c.stored._2,
        summed.arguments.foldl(List(), (out, arg) => out.append((arg.name, arg.value, arg.producer))) ==
          List(("a", 2, ""), ("b", 3, "")),
        scaled.implementation == implementation, scaled.resultValue == c.value,
        scaled.arguments.foldl(List(), (out, arg) => out.append((arg.name, arg.value, arg.producer))) ==
          List(("factor", c.factor._2, ""), ("input", c.stored._2, sumDag)),
        scaled.dag != "", scaled.resultNode != "", summed.resultNode != ""
      }
    }

  pure def historyVerdicts(row: Observation): List[str] = {
    if (not(h::identityHistories.indices().contains(row.scenario))) List("unknown_history")
    else {
      val c = h::cases[row.scenario / 2]
      val implementation = h::implementations[row.scenario % 2]
      val reqs = h::identityHistories[row.scenario]
      val rows = row.attempts
      val setup = h::producer(c.stored._1).length()
      if (rows.length() != reqs.length()) List("missing_steps") else {
        val producer = r::storedObject(rows, "stored-sum-commit")
        val sumDag = r::storedObject(rows, "stored-sum-dag")
        val request = rows[setup + 1].commit
        val result = rows[setup + 3].commit
        range(0, reqs.length()).foldl(List(), (out, i) => {
          val a = rows[i]
          val req = reqs[i]
          val verdict = if (i < setup) r::rejectionNativeVerdict(a, req, "ok")
          else if (req.op == "request_scale") r::scaleWriteVerdict(a, req, producer)
          else if (req.op == "export_request") {
            if (r::matches(a, req) and a.unchanged and a.bundlePresent and a.commit != "" and
              a.expectedCommit == rows[setup].commit) "exported" else "wrong_request_export"
          } else if (req.op == "stage_input") {
            if (r::matches(a, req) and a.commit == request and not(a.unchanged)) "staged" else "wrong_request_import"
          } else if (req.op == "work_scale" and c.overflow) {
            val rejected = r::rejectedWriteVerdict(a, req, request)
            if (rejected == "rejected" and a.stderr == overflowDiagnostics[row.scenario % 2]) "rejected"
            else "wrong_overflow_rollback"
          } else if (req.op == "work_scale") r::scaleWriteVerdict(a, req, request)
          else if (req.op == "inspect") {
            if (r::matches(a, req) and a.unchanged and a.commit == result and a.requestCommit == request and
              a.producerCommit == producer and storedResult(a, c, implementation, sumDag)) "inspected"
            else "wrong_stored_input_result"
          } else "unclassified_identity_step"
          out.append(verdict)
        })
      }
    }
  }
  pure def verdictAccepted(verdict: str): bool =
    Set("native_ok", "recorded", "exported", "staged", "rejected", "inspected").contains(verdict)
  pure def coveragePass(rows: List[Observation], verdicts: List[List[str]]): bool =
    rows.length() == h::identityHistories.length() and verdicts.length() == rows.length() and
    rows.indices().forall(i => rows[i].scenario == i and verdicts[i].length() == h::identityHistories[i].length() and
      verdicts[i].foldl(true, (ok, verdict) => ok and verdictAccepted(verdict))) and
    h::cases.indices().forall(i => {
      val direct = rows[2 * i].attempts
      val decomposed = rows[2 * i + 1].attempts
      val setup = h::producer(h::cases[i].stored._1).length()
      all {
        direct[setup].commit != decomposed[setup].commit,
        direct[setup + 1].commit != decomposed[setup + 1].commit,
        if (h::cases[i].overflow) direct[setup + 3].commit == "" and decomposed[setup + 3].commit == ""
        else direct[setup + 4].calls[1].resultNode == decomposed[setup + 4].calls[1].resultNode and
          direct[setup + 3].commit != decomposed[setup + 3].commit
      }
    })

  pure val summed: r::Call = { dag: "sum", implementation: "example.sum@1", resultNode: "stored-root", resultValue: -17,
    arguments: List({ name: "a", node: "left", value: 2, producer: "" }, { name: "b", node: "right", value: 3, producer: "" }) }
  pure val scaled: r::Call = { dag: "scale", implementation: "example.scale.decomposed@1", resultNode: "result", resultValue: -102,
    arguments: List({ name: "factor", node: "factor", value: 6, producer: "" },
      { name: "input", node: "source", value: -17, producer: "sum" }) }
  pure val sample = { ...r::recorded, calls: List(summed, scaled) }
  pure val controlsPass = all {
    storedResult(sample, h::cases[0], h::implementations[1], "sum"),
    not(storedResult({ ...sample, calls: List(summed, { ...scaled, resultValue: 30 }) }, h::cases[0], h::implementations[1], "sum")),
    not(storedResult({ ...sample, calls: List({ ...summed, resultValue: 5 }, scaled) }, h::cases[0], h::implementations[1], "sum")),
    not(storedResult(sample, h::cases[0], h::implementations[0], "sum")),
    not(storedResult(sample, h::cases[0], h::implementations[1], "another-sum"))
  }
}
