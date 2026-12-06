module file_transfer_rules {
  import transfer_rules as r from "./transfer_rules"
  type Observation = { attempts: List[r::Attempt] }
  pure def historyVerdicts(o: Observation): List[str] = r::historyVerdicts(o)
  pure def verdictAccepted(v: str): bool = r::verdictAccepted(v)
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val rows = e.foldl(List(), (out, row) => out.concat(row.attempts))
    all { e.length() == 1, v.length() == 1,
      rows.select(a => a.op == "repo_import_file_staged" and a.status == "ok").length() == 1,
      rows.select(a => a.op == "repo_import_file_staged" and a.status == "invalid_state").length() == 1,
      rows.select(a => a.op == "repo_import_file_expected" and a.status == "ok").length() == 2,
      rows.select(a => a.op == "repo_import_file_expected" and a.status == "invalid_state").length() == 2,
      rows.select(a => a.op == "repo_import_file_tracking" and a.status == "ok").length() == 2,
      rows.select(a => a.op == "repo_import_file_tracking" and a.status == "invalid_state").length() == 1 }
  }
  pure val controlsPass = r::controlsPass
}
