module named_tracking_histories {
  import transfer_histories as h from "./transfer_histories"
  import transfer_fixture as f from "./transfer_fixture"
  pure val headImport = "repo_import_file_tracking_remote_expected"
  pure val tag = "repo_import_file_tracking_tag_remote_expected"
  pure def receive(op: str, wire: str, expected: str, backend: str, target: str): h::Request =
    h::call(op, List("dest", wire, "scratch", "origin", "main", expected, backend, target, "selected"))
  pure def create(target: str): h::Request = h::call("txn_remote_create", List("definition", "origin", "filesystem", target))
  pure def remove(target: str): h::Request = h::call("txn_remote_delete_expected", List("definition", "origin", "filesystem", target))
  pure val requests = h::seedBoth.concat(List(
    receive(headImport, h::minimal, "none", "filesystem", "A"),
    h::begin("dest", "write", "definition"), create("A"), h::commit("definition"),
    receive(headImport, h::minimal, "none", "ssh", "A"),
    receive(tag, h::minimal, "none", "filesystem", "B"),
    h::begin("dest", "write", "definition"), remove("A"), create("B"), h::commit("definition"),
    receive(headImport, h::minimal, "none", "filesystem", "A"),
    receive(tag, h::minimal, "none", "filesystem", "A"),
    h::begin("dest", "write", "definition"), remove("B"), create("A"), h::commit("definition")
  )).concat(f::variants.select(v => v.status != "ok").foldl(List(), (out, row) => out.concat(List(
    receive(headImport, row.packed, "none", "filesystem", "A"), receive(tag, row.packed, "none", "filesystem", "A")))))
    .concat(List(
    receive(headImport, h::minimal, "none", "filesystem", "A"),
    receive(tag, h::alternative, "none", "filesystem", "A"),
    receive(headImport, h::minimal, "oldHead", "filesystem", "A"),
    receive(tag, h::alternative, "root", "filesystem", "A"),
    // Even same-tip must check the definition, and original tracking CAS stays strict.
    receive(headImport, h::minimal, "oldHead", "filesystem", "B"),
    receive(tag, h::alternative, "root", "ssh", "A"),
    receive(headImport, h::alternative, "none", "filesystem", "A"),
    receive(tag, h::minimal, "oldHead", "filesystem", "A"),
    h::begin("dest", "read", "inspect"),
    h::call("txn_tracking_ref_get", List("inspect", "origin", "main", "head-observed")),
    h::call("txn_tracking_tag_get", List("inspect", "origin", "main", "tag-observed")), h::abort("inspect")
  )).concat(h::integrity("dest")).concat(h::finish)
  var histories: List[List[h::Request]]
  action init = histories' = List(requests)
  action step = histories' = histories
}
