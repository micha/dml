// Packed-specific contract: each observation is one public driver API call.
// Request histories, never observed outcomes, choose sequence/order/ACK verdicts.
module packed_sync_core_rules {
  type Attempt = { op: str, status: str, kind: str, sequence: int,
    pack_count: int, row_count: int, ranged: bool, start: int, end: int,
    recheck: bool, attempted: bool, acknowledged: bool, outcome: str, failure: str }
  type Observation = { name: str, implementation: str, indexOffset: int, packSize: int, attempts: List[Attempt] }
  pure val names = Set("push", "existing", "false_cas", "false_historical",
    "stage_unknown", "budget_zero", "invalid_events", "missing_index", "repository_rejects")
  pure val acknowledged = Set("push", "existing", "false_historical", "invalid_events")
  pure def kinds(name: str): List[str] =
    if (name == "existing") List("negotiate", "lookup", "snapshot", "stage", "probe", "publish", "close", "local_ready", "done")
    else if (name == "false_cas") List("negotiate", "lookup", "snapshot", "stage", "publish", "snapshot", "close", "done")
    else if (name == "false_historical") List("negotiate", "lookup", "snapshot", "stage", "publish", "snapshot", "close", "local_ready", "done")
    else if (name == "stage_unknown") List("negotiate", "lookup", "snapshot", "stage", "close", "done")
    else if (name == "missing_index") List("negotiate", "lookup", "snapshot", "get_pack_index", "close", "done")
    else if (name == "budget_zero") List("negotiate", "lookup", "snapshot", "close", "paused")
    else List("negotiate", "lookup", "snapshot", "stage", "publish", "close", "local_ready", "done")
  pure def sequences(name: str): List[int] =
    if (name == "existing") List(1,2,3,4,5,5,6,7,8,9)
    else if (name == "invalid_events") List(1,1,2,3,3,4,4,4,5,5,6,7,8)
    else if (name == "false_historical") List(1,2,3,4,5,6,7,8,9)
    else if (Set("stage_unknown", "missing_index").contains(name)) List(1,2,3,4,5,6)
    else if (name == "budget_zero") List(1,2,3,4,5)
    else List(1,2,3,4,5,6,7,8)
  pure def previousNext(o: Observation, i: int): int =
    o.attempts.indices().filter(j => j < i and o.attempts[j].op == "next").size()
  pure def status(o: Observation, a: Attempt): str =
    if (a.op == "create_repo" or a.op == "badcaps:1") "unsupported_profile"
    else if (a.op == "malformed:3") "unsupported_profile"
    else if (Set("wrongcount:5", "created:999").contains(a.op)) "invalid_argument"
    else "ok"
  pure def expectedStatus(o: Observation, i: int): str = {
    val a = o.attempts[i]
    val prior = o.attempts.indices().filter(j => j < i and o.attempts[j].op == a.op).size()
    if (o.name == "invalid_events" and prior == 0 and Set("created:4", "published:5").contains(a.op))
      "invalid_argument" else status(o, a)
  }
  pure def expectedFailure(name: str, sequence: int): str =
    if (name == "false_cas" and sequence >= 6) "conflict"
    else if (name == "false_historical" and sequence == 6) "conflict"
    else if (name == "stage_unknown" and sequence >= 5) "transport_error"
    else if (name == "missing_index" and sequence >= 5) "integrity_error"
    else "ok"
  pure def accepted(o: Observation, i: int): bool = {
    val a = o.attempts[i]
    if (a.op != "next") all {
      a.status == expectedStatus(o, i), a.kind == "", a.sequence == 0,
      a.pack_count == 0, a.row_count == 0, not(a.ranged), a.start == 0, a.end == 0,
      not(a.recheck), not(a.attempted), not(a.acknowledged), a.outcome == "", a.failure == ""
    } else {
      val ordinal = previousNext(o, i)
      val expectedSequence = sequences(o.name)[ordinal]
      val kind = kinds(o.name)[expectedSequence-1]
      val final = Set("done", "paused", "local_ready").contains(kind)
      val published = acknowledged.contains(o.name) and Set("done", "local_ready").contains(kind)
      val metadataAttempted = (o.name == "existing" and expectedSequence >= 7) or
        (Set("push", "invalid_events", "false_cas", "false_historical").contains(o.name) and expectedSequence >= 6)
      all {
        a.status == "ok", a.sequence == expectedSequence, a.kind == kind,
        a.row_count == 0, a.pack_count == (if (Set("stage", "probe", "get_pack_index").contains(kind)) 1 else 0),
        a.ranged == (kind == "get_pack_index"),
        a.start == (if (kind == "get_pack_index") o.indexOffset else 0),
        a.end == (if (kind == "get_pack_index") o.packSize-1 else 0),
        a.recheck == (Set("false_cas", "false_historical").contains(o.name) and expectedSequence == 6),
        a.attempted == metadataAttempted, a.acknowledged == published,
        a.failure == expectedFailure(o.name, expectedSequence),
        Set("not_attempted", "acknowledged", "rejected", "unknown").contains(a.outcome),
        if (final) a.outcome == (if (published) "acknowledged" else if (o.name == "false_cas") "rejected"
          else if (o.name == "stage_unknown") "unknown" else "not_attempted") else true
      }
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) =>
    out.append(if (accepted(o, out.length())) "pass" else "packed_sync_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = all {
    e.length() == names.size(), v.length() == e.length(),
    names.forall(name => e.select(o => o.name == name and o.implementation == "native").length() == 1),
    e.indices().forall(i => {
      val o = e[i]
      if (o.name == "repository_rejects")
      o.attempts.foldl(List(), (out, a) => out.append(a.op)) == List("create_repo", "destroy") else all {
        o.attempts.length() >= 12,
        o.attempts.select(a => a.op == "next").length() == sequences(o.name).length(),
        o.attempts[0].op == (if (o.name == "budget_zero") "create_budget0" else "create"),
        o.attempts[o.attempts.length()-1].op == "destroy",
        o.attempts.select(a => a.op == "rejected:5").length() ==
          (if (Set("false_cas", "false_historical").contains(o.name)) 1 else 0),
        o.attempts.select(a => a.op == "snapshot:6" or a.op == "latest:6").length() ==
          (if (Set("false_cas", "false_historical").contains(o.name)) 1 else 0),
        o.attempts.select(a => a.op == "badcaps:1" or a.op == "malformed:3" or a.op == "created:999").length() ==
          (if (o.name == "invalid_events") 3 else 0)
      }
    })
  }
  pure val good: Attempt = { op: "next", status: "ok", kind: "negotiate", sequence: 1,
    pack_count: 0, row_count: 0, ranged: false, start: 0, end: 0, recheck: false,
    attempted: false, acknowledged: false, outcome: "not_attempted", failure: "ok" }
  pure val control: Observation = { name: "push", implementation: "native", indexOffset: 16, packSize: 160, attempts: List(good) }
  pure val finalGood: Attempt = { ...good, kind: "done", sequence: 8, attempted: true,
    acknowledged: true, outcome: "acknowledged" }
  pure val finalControl: Observation = { ...control,
    attempts: List(good,good,good,good,good,good,good,finalGood) }
  pure val controlsPass = all {
    accepted(control, 0), accepted(finalControl, 7),
    not(accepted({ ...control, attempts: List({ ...good, kind: "stage" }) }, 0)),
    not(accepted({ ...control, attempts: List({ ...good, sequence: 2 }) }, 0)),
    not(accepted({ ...control, attempts: List({ ...good, pack_count: 1 }) }, 0)),
    not(accepted({ ...control, attempts: List({ ...good, row_count: 1 }) }, 0)),
    not(accepted({ ...control, attempts: List({ ...good, recheck: true }) }, 0)),
    not(accepted({ ...control, name: "missing_index", attempts: List(good,good,good,good,good,
      { ...good, kind: "done", sequence: 6, failure: "not_found" }) }, 5)),
    not(accepted({ ...control, name: "missing_index", attempts: List(good,good,good,
      { ...good, kind: "get_pack_index", sequence: 4, pack_count: 1, ranged: false }) }, 3)),
    not(accepted({ ...finalControl, attempts: finalControl.attempts.replaceAt(7, { ...finalGood, acknowledged: false }) }, 7)),
    not(accepted({ ...finalControl, attempts: finalControl.attempts.replaceAt(7, { ...finalGood, outcome: "unknown" }) }, 7))
  }
}
