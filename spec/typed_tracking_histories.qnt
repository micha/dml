module typed_tracking_histories {
  import python_binding_fixture.* from "./python_binding_fixture"
  pure def advance(kind: str, remote: str, name: str, tip: str, expected: str): Check =
    check(if (kind == "tag") "txn_tracking_tag_advance_expected" else "txn_tracking_ref_advance_expected", List("txn", remote, name, tip, expected), ok)
  pure def readTracking(kind: str, remote: str, name: str, saved: str): Check =
    check(if (kind == "tag") "txn_tracking_tag_get" else "txn_tracking_ref_get", List("txn", remote, name, "read"), { ...bytesResult, value: Saved(saved) })
  pure def release(kind: str, remote: str, name: str, expected: str): Check =
    check(if (kind == "tag") "txn_tracking_tag_delete_expected" else "txn_tracking_ref_delete_expected", List("txn", remote, name, expected), ok)
  pure def listing(kind: str, remote: str, count: int, items: List[Value]): Check =
    check(if (kind == "tag") "txn_tracking_tag_list" else "txn_tracking_ref_list", List("txn", remote), { ...ok, count: count, items: items })
  pure def integrity(refs: str, objects: str, loose: str): Check = check("txn_check_integrity", List("txn"),
    { ...ok, items: List(Exact(refs), Exact("0"), Exact("0"), Exact("0"), Exact(objects), Exact("0"), Exact("0"), Exact(loose), Exact("0")) })
  pure val seed = writer("repo").concat(putObject("tree", List(), "tree"))
    .concat(putObject("commit", List("tree"), "root"))
    .concat(putObject("commit", List("tree", "root"), "child"))
    .concat(putObject("commit", List("tree", "child"), "grandchild"))
    .concat(putObject("commit", List("tree", "root", "child"), "divergent"))
    .concat(List(check("txn_ref_create", List("txn", "main", "root"), ok),
      check("txn_tag_create", List("txn", "main", "root"), ok),
      advance("ref", "origin", "main", "child", "none"),
      advance("tag", "origin", "main", "grandchild", "none"),
      advance("tag", "origin2", "main", "root", "none"),
      listing("ref", "origin", 1, List(Exact("6f726967696e"), Exact("6d61696e"), Saved("child"))),
      listing("tag", "origin", 1, List(Exact("6f726967696e"), Exact("6d61696e"), Saved("grandchild"))), commit))
  pure val failures = List("ref", "tag").foldl(List(), (out, kind) =>
    out.concat(List("absent-guard", "stale", "missing-row", "missing-target", "wrong-kind", "bad-name", "stale-delete", "missing-delete")
      .foldl(List(), (cases, problem) => {
        val current = if (kind == "ref") "child" else "grandchild"
        val op = if (problem == "stale-delete" or problem == "missing-delete")
          (if (kind == "tag") "txn_tracking_tag_delete_expected" else "txn_tracking_ref_delete_expected")
          else (if (kind == "tag") "txn_tracking_tag_advance_expected" else "txn_tracking_ref_advance_expected")
        val args = if (problem == "stale-delete") List("txn", "origin", "main", "root")
          else if (problem == "missing-delete") List("txn", "origin", "missing", "root")
          else List("txn", "origin", if (problem == "missing-row") "missing" else if (problem == "bad-name") "bad/name" else "main",
            if (problem == "missing-target") "00000000000000000000000000000000" else if (problem == "wrong-kind") "tree" else "root",
            if (problem == "absent-guard") "none" else if (problem == "stale" or problem == "missing-row") "root" else current)
        val status = if (Set("missing-target", "wrong-kind", "missing-delete").contains(problem)) "not_found"
          else if (problem == "bad-name") "invalid_argument" else "invalid_state"
        cases.concat(List(begin("repo", "write"), advance("tag", "rollback", "main", "root", "none"),
          check(op, args, nativeError(status, "")), check("txn_commit", List("txn"), nativeError("invalid_state", "")),
          begin("repo", "read"), readTracking(kind, "origin", "main", current),
          listing("tag", "rollback", 0, List()), abort))
      })))
  pure val lifecycle = seed.concat(failures).concat(List(
    begin("repo", "write"), advance("ref", "origin", "main", "child", "child"),
    advance("ref", "origin", "main", "grandchild", "child"),
    advance("tag", "origin", "main", "root", "grandchild"),
    advance("tag", "origin", "main", "divergent", "root"), abort,
    begin("repo", "read"), readTracking("ref", "origin", "main", "child"), readTracking("tag", "origin", "main", "grandchild"), abort,
    begin("repo", "write"), advance("ref", "origin", "main", "grandchild", "child"),
    advance("tag", "origin", "main", "root", "grandchild"), advance("tag", "origin", "main", "divergent", "root"), commit,
    close("repo"), check("repo_open", List("repo", "existing"), handle),
    begin("repo", "read"), readTracking("ref", "origin", "main", "grandchild"), readTracking("tag", "origin", "main", "divergent"),
    listing("tag", "origin2", 1, List(Exact("6f726967696e32"), Exact("6d61696e"), Saved("root"))),
    check("txn_ref_get", List("txn", "main", "read"), { ...bytesResult, value: Saved("root") }),
    check("txn_tag_get", List("txn", "main", "read"), { ...bytesResult, value: Saved("root") }), abort,
    begin("repo", "write"), check("txn_ref_delete_expected", List("txn", "main", "root"), ok),
    check("txn_tag_delete_expected", List("txn", "main", "root"), ok), release("ref", "origin", "main", "grandchild"),
    release("tag", "origin2", "main", "root"), check("txn_collect_garbage", List("txn"), { ...ok, count: 1 }), commit,
    begin("repo", "read"), integrity("1", "4", "0"), abort,
    begin("repo", "write"), release("tag", "origin", "main", "divergent"),
    check("txn_collect_garbage", List("txn"), { ...ok, count: 4 }), abort,
    begin("repo", "read"), readTracking("tag", "origin", "main", "divergent"), integrity("1", "4", "0"), abort,
    begin("repo", "write"), release("tag", "origin", "main", "divergent"),
    check("txn_collect_garbage", List("txn"), { ...ok, count: 4 }), commit,
    begin("repo", "read"), listing("ref", "none", 0, List()), listing("tag", "none", 0, List()), integrity("0", "0", "0"), abort, close("repo")))
  pure val cases = List(lifecycle)
  var histories: List[List[Request]]
  action init = histories' = cases.mapList(history => history.mapList(c => c.request))
  action step = init
}
