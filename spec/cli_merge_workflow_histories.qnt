// Explicit M1 CLI histories; workflow rules own the independent result contract.
module cli_merge_workflow_histories {
  import cli_merge_workflow_rules as rules from "./cli_merge_workflow_rules"
  type Request = { op: str, args: List[str] }
  var histories: List[List[Request]]
  action init = histories' = List(rules::labels.foldl(List(), (out, label) =>
    out.append({ op: "cli", args: List(label) })))
  action step = histories' = histories
}
