module local_tags_histories {
  import python_binding_fixture.* from "./python_binding_fixture"
  pure def tag(op: str, name: str, id: str): Check = check(if (op == "create") "txn_tag_create" else "txn_tag_delete_expected", List("txn", name, id), ok)
  pure def tags(count: int, items: List[Value]): Check = check("txn_tag_list", List("txn"),
    { ...ok, count: count, items: items })
  pure def readTag(name: str, saved: str): Check = check("txn_tag_get", List("txn", name, "read"),
    { ...bytesResult, value: Saved(saved) })
  pure def errorTag(op: str, name: str, id: str, status: str): Check =
    check(if (op == "create") "txn_tag_create" else "txn_tag_delete_expected", List("txn", name, id), nativeError(status, ""))
  pure def integrity(refs: str, objects: str, loose: str): Check = check("txn_check_integrity", List("txn"),
    { ...ok, items: List(Exact(refs), Exact("0"), Exact("0"), Exact("0"), Exact(objects),
      Exact("0"), Exact("0"), Exact(loose), Exact("0")) })
  pure val seed = writer("repo").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root"))
    .concat(putObject("commit", List("tree", "root"), "child"))
    .concat(putDatum("i64", List("99"), "loose"))
    .concat(List(check("txn_ref_create", List("txn", "v1", "root"), ok),
      tag("create", "v1", "child"), tag("create", "alias", "child"),
      tags(2, List(Exact("616c696173"), Saved("child"), Exact("7631"), Saved("child"))), commit))
  pure val rejection = List("duplicate", "different", "missing", "wrong-kind", "bad-name", "stale-delete", "absent-delete")
    .foldl(List(), (out, problem) => out.concat(List(
      begin("repo", "write"), tag("create", "rollback", "root"),
      if (problem == "duplicate") errorTag("create", "v1", "child", "invalid_state")
      else if (problem == "different") errorTag("create", "v1", "root", "invalid_state")
      else if (problem == "missing") errorTag("create", "new", "00000000000000000000000000000000", "not_found")
      else if (problem == "wrong-kind") errorTag("create", "new", "tree", "not_found")
      else if (problem == "bad-name") errorTag("create", "bad/name", "root", "invalid_argument")
      else if (problem == "stale-delete") errorTag("delete_expected", "v1", "root", "invalid_state")
      else errorTag("delete_expected", "missing", "root", "not_found"),
      check("txn_commit", List("txn"), nativeError("invalid_state", "")),
      begin("repo", "read"), readTag("v1", "child"), readTag("alias", "child"),
      check("txn_tag_get", List("txn", "rollback", "absent"), nativeError("not_found", "")), abort)))
  pure val lifecycle = seed.concat(rejection).concat(List(
    begin("repo", "read"), integrity("3", "3", "1"),
    errorTag("create", "readonly", "child", "invalid_state"),
    errorTag("delete_expected", "v1", "child", "invalid_state"), abort,
    begin("repo", "write"), check("txn_ref_delete_expected", List("txn", "v1", "root"), ok),
    tag("delete_expected", "alias", "child"), check("txn_collect_garbage", List("txn"), { ...ok, count: 1 }), abort,
    begin("repo", "read"), integrity("3", "3", "1"), abort,
    begin("repo", "write"), check("txn_ref_delete_expected", List("txn", "v1", "root"), ok),
    tag("delete_expected", "alias", "child"), check("txn_collect_garbage", List("txn"), { ...ok, count: 1 }), commit,
    close("repo"), check("repo_open", List("repo", "existing"), handle),
    begin("repo", "read"), readTag("v1", "child"),
    check("txn_ref_list", List("txn"), { ...ok, count: 0 }), integrity("1", "3", "0"), abort,
    begin("repo", "write"), tag("delete_expected", "v1", "child"),
    check("txn_collect_garbage", List("txn"), { ...ok, count: 3 }), abort,
    begin("repo", "read"), readTag("v1", "child"), integrity("1", "3", "0"), abort,
    begin("repo", "write"), tag("delete_expected", "v1", "child"),
    check("txn_collect_garbage", List("txn"), { ...ok, count: 3 }), commit,
    begin("repo", "read"), tags(0, List()), integrity("0", "0", "0"), abort, close("repo")))
  pure val cases = List(lifecycle)
  var histories: List[List[Request]]
  action init = histories' = cases.mapList(history => history.mapList(c => c.request))
  action step = init
}
