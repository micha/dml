module transfer_histories {
  import transfer_fixture.* from "./transfer_fixture"
  type Request = { op: str, args: List[str] }
  pure def call(op: str, args: List[str]): Request = { op: op, args: args }
  pure def open(repo: str, mode: str): Request = call("repo_open", List(repo, mode))
  pure def close(repo: str): Request = call("repo_close", List(repo))
  pure def begin(repo: str, mode: str, txn: str): Request = call("txn_begin", List(repo, mode, txn))
  pure def commit(txn: str): Request = call("txn_commit", List(txn))
  pure def abort(txn: str): Request = call("txn_abort", List(txn))
  pure def create(txn: str, ref: str, id: str): Request = call("txn_ref_create", List(txn, ref, id))
  pure def update(txn: str, ref: str, id: str): Request = call("txn_ref_update", List(txn, ref, id))
  pure def release(txn: str, ref: str, id: str): Request = call("txn_ref_delete_expected", List(txn, ref, id))
  pure def read(txn: str, ref: str, id: str): Request = call("txn_ref_get", List(txn, ref, id))
  pure def store(txn: str, names: List[str]): List[Request] = names.foldl(List(), (out, name) => {
    val row = byName.get(name)
    out.append(if (row.kind == "datum") call("txn_put_datum", List(txn, row.packed, name))
      else call("txn_put_object", List(txn, row.kind, row.packed, name)))
  })
  pure val seedSource = List(open("source", "create"), begin("source", "write", "seed"))
    .concat(store("seed", source.concat(sourceDetached)))
    .concat(List(create("seed", "main", "other"), create("seed", "pinned", "root"), commit("seed")))
  pure val seedDest = List(open("dest", "create"), begin("dest", "write", "seed"))
    .concat(store("seed", destination)).concat(List(create("seed", "main", "keep"), commit("seed")))
  pure val seedBoth = seedSource.concat(seedDest)
  pure val finish = List(close("source"), close("dest"))
  // Exact independent input bytes, materialized as files by replay setup.
  pure val minimal = variants.select(v => v.name == "valid").head().packed
  pure val alternative = variants.select(v => v.name == "alternative").head().packed
  pure val thin = variants.select(v => v.name == "thin").head().packed
  pure def unpinned(wire: str, out: str): Request = call("repo_import_file", List("dest", wire, "scratch", out))
  pure def stage(wire: str, name: str, out: str): Request = call("repo_import_file_staged", List("dest", wire, "scratch", name, out))
  pure def publish(wire: str, name: str, expected: str, out: str): Request =
    call("repo_import_file_expected", List("dest", wire, "scratch", name, expected, out))
  pure def receive(wire: str, remote: str, name: str, expected: str, out: str): Request =
    call("repo_import_file_tracking", List("dest", wire, "scratch", remote, name, expected, out))
  pure def applyTracking(selected: str, name: str, expected: str): Request =
    call("repo_apply_tracking", List("dest", "origin", "main", selected, name, expected))
  pure def collect(repo: str): List[Request] = List(begin(repo, "write", "collect"),
    call("txn_collect_garbage", List("collect")), commit("collect"))
  pure def integrity(repo: str): List[Request] = List(begin(repo, "read", "integrity"),
    call("txn_check_integrity", List("integrity")), abort("integrity"))
  pure val imports = seedBoth.concat(variants.foldl(List(), (out, row) => out.append(unpinned(row.packed, row.name))))
    .concat(List(unpinned(minimal, "again"), unpinned(thin, "thin-over-existing"),
      stage(alternative, "incoming", "staged"), stage(alternative, "incoming", "occupied-same"),
      stage(minimal, "incoming", "occupied-different"), stage(minimal, "bad/name", "invalid-name"),
      begin("dest", "read", "busy"), unpinned(minimal, "busy-import"), abort("busy")))
    .concat(integrity("dest")).concat(finish)
  pure val guarded = seedBoth.concat(List(
    publish(minimal, "incoming", "oldHead", "absent"), publish(minimal, "bad/name", "none", "bad-name"),
    publish(minimal, "incoming", "none", "created"), publish(minimal, "incoming", "none", "stale"),
    publish(thin, "incoming", "oldHead", "thin-same"), publish(minimal, "incoming", "oldHead", "same"),
    publish(alternative, "incoming", "ancestor", "stale-advance"),
    publish(alternative, "incoming", "oldHead", "advanced"), publish(minimal, "incoming", "root", "rewind"),
    applyTracking("oldHead", "pinned", "none"),
    receive(alternative, "bad/name", "main", "none", "bad-remote"),
    receive(alternative, "origin", "bad/name", "none", "bad-tracking"),
    receive(alternative, "origin", "main", "none", "fetched"),
    receive(alternative, "origin", "main", "root", "same-tracking"),
    begin("dest", "read", "inspect"), call("txn_tracking_ref_get", List("inspect", "origin", "main", "selected")),
    read("inspect", "incoming", "selected-head"), abort("inspect"),
    receive(minimal, "origin", "main", "oldHead", "stale-rewind"),
    receive(minimal, "origin", "main", "root", "rewound"),
    applyTracking("selected", "pinned", "none"), applyTracking("oldHead", "incoming", "root"),
    applyTracking("oldHead", "pinned", "none"), applyTracking("oldHead", "pinned", "oldHead"),
    receive(alternative, "origin", "main", "oldHead", "refetched"),
    begin("dest", "write", "compete"), update("compete", "pinned", "root"), commit("compete"),
    applyTracking("root", "pinned", "oldHead"), applyTracking("root", "pinned", "root"),
    applyTracking("root", "main", "keep"),
    begin("dest", "read", "busy"), applyTracking("root", "pinned", "root"),
    receive(alternative, "origin", "main", "root", "busy-fetch"), abort("busy")))
    .concat(collect("dest")).concat(integrity("dest")).concat(finish)
  var histories: List[List[Request]]
  action init = histories' = List(imports, guarded)
  action step = histories' = histories
}
