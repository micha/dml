module maintenance_histories {
  import maintenance_fixture.* from "./maintenance_fixture"
  type Request = { op: str, args: List[str] }
  var histories: List[List[Request]]
  action init = histories' = maintenanceChecks.foldl(List(), (out, checks) =>
    out.append(checks.foldl(List(), (requests, check) => requests.append({ op: check.op, args: check.args }))))
  action step = init
}
