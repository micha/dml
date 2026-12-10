module native_index_error_histories {
  import python_binding_fixture.* from "./python_binding_fixture"
  import native_index_error_fixture as f from "./native_index_error_fixture"
  pure def index(op: str, name: str, id: str): Check = check(if (op == "create") "txn_index_create" else if (op == "update") "txn_index_update" else "txn_index_delete_expected", List("txn", name, id), ok)
  pure def readIndex(name: str, id: str): Check = check("txn_index_get", List("txn", name, "read-index"),
    { ...bytesResult, value: Saved(id) })
  pure def indexRows(count: int, items: List[Value]): Check = check("txn_index_list", List("txn"), { ...ok, count: count, items: items })
  pure def integrity(refs: str, objects: str, loose: str): Check = check("txn_check_integrity", List("txn"),
    { ...ok, items: List(Exact(refs), Exact("0"), Exact("0"), Exact("0"), Exact(objects), Exact("0"), Exact("0"), Exact(loose), Exact("0")) })
  pure val seed = writer("repo").concat(putDatum("string", List("problem"), "payload"))
    .concat(putDatum("error", List("payload"), "error"))
    .concat(putObject("node", List("error", "error"), "node"))
    .concat(putObject("dag", List("node"), "dag"))
    .concat(putObject("tree", List("failed", "dag"), "tree"))
    .concat(putObject("commit", List("tree"), "root"))
    .concat(putObject("commit", List("tree", "root"), "child"))
    .concat(putDatum("i64", List("99"), "loose"))
    .concat(List(index("create", "same", "child"),
      check("txn_remote_create", List("txn", "same", "filesystem", "target"), ok),
      check("txn_remote_delete_expected", List("txn", "same", "filesystem", "target"), ok),
      check("txn_ref_create", List("txn", "same", "root"), ok),
      check("txn_tag_create", List("txn", "same", "root"), ok),
      check("txn_tracking_ref_advance_expected", List("txn", "same", "same", "root", "none"), ok), commit))
  pure val rejection = List("duplicate", "missing-update", "missing-target", "wrong-kind", "bad-name", "stale-delete", "absent-delete")
    .foldl(List(), (out, problem) => out.concat(List(begin("repo", "write"), index("create", "rollback", "root"),
      check(if (problem == "stale-delete" or problem == "absent-delete") "txn_index_delete_expected"
          else if (problem == "missing-update") "txn_index_update" else "txn_index_create",
        List("txn", if (problem == "bad-name") "bad/name" else if (problem == "absent-delete" or problem == "missing-update") "missing"
          else if (problem == "duplicate" or problem == "stale-delete") "same" else "new",
          if (problem == "missing-target") "00000000000000000000000000000000" else if (problem == "wrong-kind") "tree" else "root"),
        nativeError(if (problem == "bad-name") "invalid_argument" else if (problem == "duplicate" or problem == "stale-delete") "invalid_state" else "not_found", "")),
      check("txn_commit", List("txn"), nativeError("invalid_state", "")), begin("repo", "read"), readIndex("same", "child"),
      indexRows(1, List(Exact("73616d65"), Saved("child"))), abort)))
  pure val lifecycle = seed.concat(rejection).concat(List(begin("repo", "read"), integrity("4", "7", "1"),
    check("txn_get_datum", List("txn", "error", "read-error"), { ...bytesResult, value: Exact(f::errorPacked) }),
    check("datum_decode", List("read-error"), { ...ok, count: 11, value: Saved("payload") }),
    check("txn_get_object", List("txn", "node", "node", "read-node"), bytesResult),
    check("object_decode", List("read-node", "view"), { ...handle, value: Saved("error") }),
    check("object_view_info", List("view"), { ...ok, value: Exact("3"), count: 3 }), abort,
    begin("repo", "write"), check("txn_ref_delete_expected", List("txn", "same", "root"), ok),
    check("txn_tag_delete_expected", List("txn", "same", "root"), ok),
    check("txn_tracking_ref_delete_expected", List("txn", "same", "same", "root"), ok),
    check("txn_collect_garbage", List("txn"), { ...ok, count: 1 }), commit,
    close("repo"), check("repo_open", List("repo", "existing"), handle), begin("repo", "read"),
    readIndex("same", "child"), integrity("1", "7", "0"), check("txn_ref_list", List("txn"), ok),
    check("txn_tag_list", List("txn"), ok), check("txn_tracking_ref_list", List("txn"), ok), abort,
    begin("repo", "write"), index("delete_expected", "same", "child"), check("txn_collect_garbage", List("txn"), { ...ok, count: 7 }), abort,
    begin("repo", "read"), readIndex("same", "child"), integrity("1", "7", "0"), abort,
    begin("repo", "write"), index("update", "same", "root"), check("txn_collect_garbage", List("txn"), { ...ok, count: 1 }), commit,
    begin("repo", "write"), index("delete_expected", "same", "root"), check("txn_collect_garbage", List("txn"), { ...ok, count: 6 }), commit,
    begin("repo", "read"), indexRows(0, List()), integrity("0", "0", "0"), abort, close("repo")))
  pure val invalidNode = writer("repo").concat(putDatum("string", List("plain"), "plain"))
    .concat(List(check("object_encode", List("node", "error", "plain", "bad-node"), bytesResult),
      check("txn_put_object", List("txn", "node", "bad-node", "bad"), nativeError("invalid_kind", "")),
      check("txn_commit", List("txn"), nativeError("invalid_state", "")),
      begin("repo", "read"), check("txn_get_datum", List("txn", "plain", "absent"), nativeError("not_found", "")), abort, close("repo")))
  pure val transfer = List(check("repo_open", List("repo", "create"), { ...handle, writes: true }),
    check("repo_import_file_staged", List("repo", f::badStream, "scratch", "incoming", "bad"), nativeError("invalid_kind", "")),
    check("repo_import_file_staged", List("repo", f::goodStream, "scratch", "incoming", "imported"), { ...bytesResult, value: Exact(f::rootId), writes: true }),
    begin("repo", "read"), integrity("1", "6", "0"),
    check("txn_get_datum", List("txn", f::errorId, "error-read"), { ...bytesResult, value: Exact(f::errorPacked) }),
    decode("error-read", 11, f::payloadId),
    check("txn_export_record_file", List("txn", "datum", f::errorId, "error-frame"),
      { ...ok, items: List(Exact("2"), Exact(f::errorId), Exact(f::errorPacked)) }),
    check("txn_export_record_file", List("txn", "node", f::nodeId, "node-frame"),
      { ...ok, items: List(Exact("3"), Exact(f::nodeId), Exact(f::nodePacked)) }), abort, close("repo"))
  // First open observes the externally seeded inventory baseline, not an API write.
  pure val damaged = List(check("repo_open", List("error-damage", "existing"), { ...handle, writes: true }),
    begin("error-damage", "read"),
    check("txn_get_object", List("txn", "node", "64481dd439e47d2c230ef4d14f63a3ed", "bad-read"), nativeError("invalid_kind", "")),
    check("txn_check_integrity", List("txn"), { ...ok,
      items: List(Exact("2"), Exact("0"), Exact("0"), Exact("0"), Exact("4"), Exact("1"), Exact("0"), Exact("1"), Exact("0")) }), abort,
    begin("error-damage", "write"),
    check("txn_collect_garbage", List("txn"), nativeError("integrity_error", "")),
    check("txn_commit", List("txn"), nativeError("invalid_state", "")),
    check("repo_compact", List("error-damage", "bad-copy"), nativeError("integrity_error", "")),
    check("repo_apply_tracking", List("error-damage", "origin", "bad", "3f8b4c93d2d3290f19bac31a47b8a639", "main", "none"), nativeError("invalid_kind", "")),
    begin("error-damage", "read"), check("txn_ref_list", List("txn"), ok),
    check("txn_index_get", List("txn", "run", "still-retained"), { ...bytesResult, value: Exact("3f8b4c93d2d3290f19bac31a47b8a639") }), abort, close("error-damage"))
  pure val cases = List(lifecycle, invalidNode, transfer, damaged)
  var histories: List[List[Request]]
  action init = histories' = cases.foldl(List(), (out, history) => out.append(history.mapList(c => c.request)))
  action step = init
}
