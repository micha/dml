module ref_histories {
  type Request = { op: str, args: List[str] }

  pure def request(op: str, args: List[str]): Request = { op: op, args: args }
  pure def open(mode: str): Request = request("repo_open", List("repo", mode))
  pure val close = request("repo_close", List("repo"))
  pure def begin(mode: str, txn: str): Request = request("txn_begin", List("repo", mode, txn))
  pure def commit(txn: str): Request = request("txn_commit", List(txn))
  pure def abort(txn: str): Request = request("txn_abort", List(txn))
  pure def encode(args: List[str]): Request = request("object_encode", args)
  pure def storeObject(txn: str, kind: str, packed: str, id: str): Request =
    request("txn_put_object", List(txn, kind, packed, id))
  pure def create(txn: str, name: str, id: str): Request = request("txn_ref_create", List(txn, name, id))
  pure def update(txn: str, name: str, id: str): Request = request("txn_ref_update", List(txn, name, id))
  pure def readRef(txn: str, name: str, id: str): Request = request("txn_ref_get", List(txn, name, id))

  pure def heads(txn: str): Request = request("txn_ref_list", List(txn))
  pure def tracking(txn: str, remote: str): Request = request("txn_tracking_ref_list", List(txn, remote))
  pure def prune(txn: str, remote: str, name: str, id: str): Request =
    request("txn_tracking_ref_delete_expected", List(txn, remote, name, id))
  pure val trackingBundle = "444d4c4c0100000001000000000000000300000000000000964f70d29d2e06523c0fded8f1d9452805000000180000003d59a6a9e972e506439764c073478164444d4c3101000500180000000000000000000000000000000600000028000000d371ef52cac51307726f79c02f367a56444d4c31010006002800000000000000000000003d59a6a9e972e506439764c073478164000000000600000038000000964f70d29d2e06523c0fded8f1d94528444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56"
  pure def receive(remote: str, name: str): Request =
    request("repo_import_file_tracking", List("repo", trackingBundle, "scratch", remote, name, "none", "fetched"))

  // The initially unreferenced siblings B and C share parent A, but not its tree in C's case.
  pure val fixture = List(
    open("create"), begin("write", "seed"),
    request("datum_encode", List("i64", "42", "datum")),
    request("txn_put_datum", List("seed", "datum", "literal")),
    encode(List("node", "literal", "node")), storeObject("seed", "node", "node", "root"),
    encode(List("dag", "root", "dag")), storeObject("seed", "dag", "dag", "graph"),
    encode(List("tree", "empty")), storeObject("seed", "tree", "empty", "emptyTree"),
    encode(List("commit", "emptyTree", "rootCommit")), storeObject("seed", "commit", "rootCommit", "A"),
    encode(List("commit", "emptyTree", "A", "siblingB")), storeObject("seed", "commit", "siblingB", "B"),
    encode(List("tree", "candidate", "graph", "candidate")),
    storeObject("seed", "tree", "candidate", "candidateTree"),
    encode(List("commit", "candidateTree", "A", "siblingC")), storeObject("seed", "commit", "siblingC", "C"),
    commit("seed")
  )

  pure def createRef(name: str, id: str): List[Request] =
    List(begin("write", "create"), create("create", name, id), commit("create"))

  pure def readback(name: str, hasParent: bool): List[Request] = List(
    close, open("existing"), begin("read", "readback"), readRef("readback", name, "tip"),
    request("txn_get_object", List("readback", "commit", "tip", "commitRecord")),
    request("object_decode", List("commitRecord", "commitView"))
  ).concat(if (hasParent) List(request("object_view_parent", List("commitView", "0", "parent"))) else List())
   .append(abort("readback"))

  pure def publish(name: str, parent: str, finish: str): List[Request] = List(
    begin("write", "publish"),
    encode(List("tree", "snapshot", "graph", "snapshot")),
    storeObject("publish", "tree", "snapshot", "snapshotTree"),
    encode(List("commit", "snapshotTree", parent, "snapshotCommit")),
    storeObject("publish", "commit", "snapshotCommit", "snapshotTip"),
    update("publish", name, "snapshotTip")
  ).concat(if (finish == "poison") List(update("publish", "missing", "snapshotTip")) else List())
   .append(if (finish == "abort") abort("publish") else commit("publish"))
   .concat(readback(name, true))

  pure val createA = createRef("main", "A")
  pure val createB = createRef("main", "B")
  pure val publishMain = publish("main", "B", "commit")

  // Both callers capture the starting tip before either attempts publication. Each
  // then reads the tip again in the same write transaction used to update or abort.
  // The callers' transaction aliases name their intended targets. These paths
  // attempt both orderings; the rules judge the actual comparisons.
  pure def contenders(first: str, second: str): List[Request] = createA.concat(List(
    begin("read", first), readRef(first, "main", "firstExpected"), abort(first),
    begin("read", second), readRef(second, "main", "secondExpected"), abort(second),
    begin("write", first), readRef(first, "main", "firstActual"),
    update(first, "main", first), commit(first),
    begin("write", second), readRef(second, "main", "secondActual"), abort(second)
  )).concat(readback("main", true))

  pure def withFixture(steps: List[Request]): List[Request] = fixture.concat(steps).append(close)

  pure val inspectAndPrune = List(
    begin("read", "empty"), heads("empty"), tracking("empty", "none"), abort("empty"),
    begin("write", "heads"), create("heads", "other", "A"), create("heads", "main", "A"),
    heads("heads"), commit("heads"),
    receive("origin2", "a"), receive("origin", "z"), receive("origin", "a"),
    begin("write", "inspect"), heads("inspect"), tracking("inspect", "none"),
    tracking("inspect", "origin"), tracking("inspect", "origin2"), tracking("inspect", "missing"),
    update("inspect", "main", "B"), create("inspect", "candidate-1", "C"),
    prune("inspect", "origin", "a", "B"), heads("inspect"), tracking("inspect", "none"),
    tracking("inspect", "bad/remote"), tracking("inspect", ""), abort("inspect"),
    begin("write", "nonpoison"), tracking("nonpoison", "bad/remote"),
    create("nonpoison", "candidate-1", "A"), commit("nonpoison"),
    begin("read", "restored"), heads("restored"), tracking("restored", "none"),
    prune("restored", "origin", "a", "B"), abort("restored")
  ).concat(List("mismatch", "missing", "remote", "name").foldl(List(), (out, problem) => out.concat(List(
    begin("write", "failed"), update("failed", "main", "B"),
    prune("failed", if (problem == "remote") "bad/remote" else "origin",
      if (problem == "name") "bad/name" else if (problem == "missing") "missing" else "a",
      if (problem == "mismatch") "A" else "B"), commit("failed"),
    begin("read", "unchanged"), heads("unchanged"), tracking("unchanged", "none"), abort("unchanged")
  )))).concat(List("abort", "commit").foldl(List(), (out, finish) => out.concat(List(
    begin("write", "gc"), prune("gc", "origin", "a", "B"), prune("gc", "origin", "z", "B"),
    request("txn_collect_garbage", List("gc")), tracking("gc", "none"),
    prune("gc", "origin2", "a", "B"), request("txn_collect_garbage", List("gc")), heads("gc"),
    if (finish == "abort") abort("gc") else commit("gc"),
    begin("read", "after"), tracking("after", "none"), heads("after"), abort("after")
  )))).concat(List(
    begin("read", "collected"), request("txn_get_object", List("collected", "commit", "B", "gone")),
    abort("collected")
  ))

  // The raw fixture is created externally before replay, never by a disguised
  // API request. It contains two zero-ID dangling refs and one wrong-width row.
  pure val missingId = "00000000000000000000000000000000"
  pure def damagedBegin(mode: str, txn: str): Request = request("txn_begin", List("ref-damage", mode, txn))
  pure val damagedInspection = List(
    request("repo_open", List("ref-damage", "existing")),
    damagedBegin("read", "read"), heads("read"), tracking("read", "origin"),
    tracking("read", "broken"), tracking("read", "none"), abort("read"),
    damagedBegin("write", "rollback"), tracking("rollback", "broken"),
    request("txn_ref_delete_expected", List("rollback", "dangling", missingId)),
    prune("rollback", "origin", "dangling", missingId), heads("rollback"), tracking("rollback", "origin"), abort("rollback"),
    damagedBegin("write", "poison"), request("txn_ref_delete_expected", List("poison", "dangling", missingId)),
    prune("poison", "broken", "short", missingId), commit("poison"),
    damagedBegin("read", "restored"), heads("restored"), tracking("restored", "origin"), abort("restored"),
    damagedBegin("write", "mismatch"), prune("mismatch", "origin", "dangling", "5b1650c450c489a88e01742a620fa44f"), commit("mismatch"),
    damagedBegin("write", "prune"), prune("prune", "origin", "dangling", missingId), commit("prune"),
    damagedBegin("read", "heads-retained"), heads("heads-retained"), tracking("heads-retained", "origin"), abort("heads-retained"),
    damagedBegin("write", "release"), request("txn_ref_delete_expected", List("release", "dangling", missingId)), commit("release"),
    damagedBegin("read", "released"), heads("released"), tracking("released", "origin"), abort("released"),
    request("repo_close", List("ref-damage"))
  )

  var histories: List[List[Request]]

  action init = histories' = List(
    withFixture(createA.concat(readback("main", false))),
    withFixture(createA.concat(createA).concat(readback("main", false))),
    withFixture(createA.concat(createB).concat(readback("main", false))),
    withFixture(createB.concat(publishMain)),
    withFixture(createB.concat(publish("main", "B", "abort")).concat(publishMain)),
    withFixture(createB.concat(publish("main", "B", "poison")).concat(publishMain)),
    withFixture(contenders("B", "C")),
    withFixture(contenders("C", "B")),
    withFixture(inspectAndPrune),
    damagedInspection
  )

  action changedInit = histories' = List(withFixture(
    createRef("candidate-1", "B")
      .concat(createRef("other", "A"))
      .concat(createRef("candidate-1", "A"))
      .concat(publish("other", "A", "commit"))
      .concat(readback("candidate-1", true))
  ))

  action step = histories' = histories
}
