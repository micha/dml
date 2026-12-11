// Explicit workflow schedules, separate from implementation observations.
module remote_tag_delete_histories {
  import remote_tag_delete_workflow_rules as workflow from "./remote_tag_delete_workflow_rules"
  import remote_tag_delete_cas_rules as cas from "./remote_tag_delete_cas_rules"
  type Request = { op: str, args: List[str] }
  var histories: List[List[Request]]
  action init = histories' = List(workflow::backends.foldl(List(), (out, backend) =>
    workflow::labels(backend).foldl(out, (rows, label) =>
      rows.append({ op: "cli", args: List(backend, label) }))))
  action initCas = histories' = List(cas::labels.foldl(List(), (out, label) =>
    out.append({ op: "cas", args: List(label) })))
  action step = histories' = histories
}
