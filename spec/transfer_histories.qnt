module transfer_histories {
  import transfer_fixture.* from "./transfer_fixture"

  type Request = { op: str, args: List[str] }
  pure def call(op: str, args: List[str]): Request = { op: op, args: args }
  pure def open(repo: str, mode: str): Request = call("repo_open", List(repo, mode))
  pure def close(repo: str): Request = call("repo_close", List(repo))
  pure def reopen(repo: str): List[Request] = List(close(repo), open(repo, "existing"))
  pure def begin(repo: str, mode: str, txn: str): Request = call("txn_begin", List(repo, mode, txn))
  pure def commit(txn: str): Request = call("txn_commit", List(txn))
  pure def abort(txn: str): Request = call("txn_abort", List(txn))
  pure def edit(op: str, txn: str, ref: str, id: str): Request = call(op, List(txn, ref, id))
  pure def create(txn: str, ref: str, id: str): Request = edit("txn_ref_create", txn, ref, id)
  pure def update(txn: str, ref: str, id: str): Request = edit("txn_ref_update", txn, ref, id)
  pure def release(txn: str, ref: str, id: str): Request = edit("txn_ref_delete_expected", txn, ref, id)
  pure def read(txn: str, ref: str, id: str): Request = call("txn_ref_get", List(txn, ref, id))
  pure def exportBundle(repo: str, id: str, alias: str): Request = call("repo_export_commit", List(repo, id, alias))
  pure def importBundle(repo: str, bundle: str, id: str): Request = call("repo_import_commit", List(repo, bundle, id))
  pure def exportRef(repo: str, ref: str, alias: str): Request = call("repo_export_ref", List(repo, ref, alias))
  pure def publish(bundle: str, ref: str, expected: str, id: str): Request =
    call("repo_import_commit_expected", List("dest", bundle, ref, expected, id))
  pure def receipt(bundle: str, ref: str, expected: str, operation: str, id: str): Request =
    call("repo_import_commit_expected_receipt", List("dest", bundle, ref, expected, operation, id))
  pure def lookupReceipt(operation: str, ref: str, expected: str, root: str, digest: str, id: str): Request =
    call("repo_lookup_push_receipt", List("dest", operation, ref, expected, root, digest, id))
  pure def receive(bundle: str, remote: str, ref: str, expected: str, id: str): Request =
    call("repo_import_commit_tracking", List("dest", bundle, remote, ref, expected, id))
  pure def readTracking(txn: str, remote: str, ref: str, id: str): Request =
    call("txn_tracking_ref_get", List(txn, remote, ref, id))
  pure def applyTracking(remote: str, tracked: str, selected: str, ref: str, expected: str): Request =
    call("repo_apply_tracking", List("dest", remote, tracked, selected, ref, expected))
  pure def collect(repo: str): List[Request] = List(begin(repo, "write", "collect"),
    call("txn_collect_garbage", List("collect")), commit("collect"))
  pure def fetch(txn: str, kind: str, id: str, packed: str): Request =
    call("txn_get_object", List(txn, kind, id, packed))
  pure def decode(packed: str, view: str): Request = call("object_decode", List(packed, view))
  pure def parent(view: str, index: str, id: str): Request = call("object_view_parent", List(view, index, id))
  pure def entry(view: str, index: str, id: str): Request = call("object_view_entry", List(view, index, id))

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
  pure val outbound = List(exportBundle("source", "root", "exported"), importBundle("dest", "exported", "imported"))
  pure val stage = List(begin("dest", "write", "stage"), create("stage", "incoming", "imported"), commit("stage"))

  pure def decodeCommit(txn: str, id: str, view: str): List[Request] = List(
    fetch(txn, "commit", id, "commitPacked"), decode("commitPacked", view))
  pure def treePath(txn: str, view: str): List[Request] = List(
    fetch(txn, "tree", view, "treePacked"), decode("treePacked", "treeView"), entry("treeView", "0", "pathDag"))
  pure def datumPath(txn: str, binding: str): List[Request] = List(
    call("txn_lookup_node", List(txn, "pathDag", binding, "pathNode")),
    fetch(txn, "node", "pathNode", "pathNodePacked"), decode("pathNodePacked", "literalView"),
    call("txn_get_datum", List(txn, "literalView", "valuePacked")), call("datum_decode", List("valuePacked")))
  pure def inputPath(txn: str, id: str): List[Request] = decodeCommit(txn, id, "inputView")
    .concat(treePath(txn, "inputView")).concat(datumPath(txn, "z-bound"))
  pure def snapshot(ref: str, readParents: bool): List[Request] = reopen("dest")
    .concat(List(begin("dest", "read", "snapshot"), read("snapshot", ref, "tip")))
    .concat(if (readParents) inputPath("snapshot", "tip")
      .concat(List(parent("inputView", "0", "firstParent"), parent("inputView", "1", "secondParent")))
      .concat(inputPath("snapshot", "firstParent")).concat(decodeCommit("snapshot", "secondParent", "secondView"))
      else decodeCommit("snapshot", "tip", "inputView").concat(treePath("snapshot", "inputView"))
        .append(call("txn_lookup_node", List("snapshot", "pathDag", "z-bound", "absentNode"))))
    .append(abort("snapshot"))
  pure def inspectLineage(repo: str, ref: str, id: str): List[Request] = reopen(repo)
    .append(begin(repo, "read", "lineage"))
    .concat(if (ref == "") List() else List(read("lineage", ref, id)))
    .concat(decodeCommit("lineage", id, "resultView"))
    .append(parent("resultView", "0", "lineageInput"))
    .concat(inputPath("lineage", "lineageInput"))
    .concat(treePath("lineage", "resultView")).concat(datumPath("lineage", "output"))
    .concat(datumPath("lineage", "implementation")).append(abort("lineage"))
  pure def writeLineage(names: List[str], target: str): List[Request] = List(begin("dest", "write", "result"))
    .concat(store("result", names)).append(create("result", "result-pin", target)).append(commit("result"))
  pure def integrity(repo: str): List[Request] = List(begin(repo, "read", "integrity"),
    call("txn_check_integrity", List("integrity")), abort("integrity"))

  pure val beforeReturn = integrity("dest").concat(stage).concat(integrity("dest"))
    .concat(snapshot("incoming", true))
    .concat(writeLineage(lineageOne, "resultA")).concat(inspectLineage("dest", "result-pin", "pinnedResult"))
    .concat(writeLineage(lineageTwo, "resultB")).concat(inspectLineage("dest", "result-pin", "pinnedResult"))
    .concat(List(begin("source", "read", "capture"), read("capture", "main", "originalMain"), abort("capture"),
      exportBundle("dest", "pinnedResult", "returnedBundle"), importBundle("source", "returnedBundle", "returned"),
      importBundle("source", "returnedBundle", "returnedAgain")))
  pure val returnResult = inspectLineage("source", "", "returned").concat(List(
    begin("source", "write", "stale"), read("stale", "main", "staleActual"), abort("stale"),
    begin("source", "write", "publish"), read("publish", "main", "publishActual"),
    update("publish", "main", "returned"), commit("publish")))
    .concat(inspectLineage("source", "main", "publishedResult"))
    .concat(List(begin("source", "read", "noPin"), read("noPin", "result-pin", "noPin"), abort("noPin")))
  pure val releaseStaging = List(
    begin("dest", "write", "release"), release("release", "incoming", "keep"), commit("release"),
    begin("dest", "write", "release"), release("release", "incoming", "imported"), abort("release"),
    begin("dest", "read", "stillStaged"), read("stillStaged", "incoming", "stillStaged"), abort("stillStaged"),
    begin("dest", "write", "release"), release("release", "incoming", "imported"), commit("release"),
    begin("dest", "write", "release"), release("release", "incoming", "imported"), commit("release"),
    begin("dest", "read", "noStage"), read("noStage", "incoming", "noStage"), abort("noStage"))
    .concat(inspectLineage("dest", "result-pin", "releasedResult"))
    .concat(inspectLineage("source", "main", "publishedResult"))
    .concat(integrity("dest")).concat(integrity("source"))

  pure val alternative = variants.select(v => v.name == "alternative").head().packed
  pure val badVariants = variants.select(v => v.status != "ok")
  pure val minimal = variants.select(v => v.name == "valid").head().packed
  pure val thin = variants.select(v => v.name == "thin").head().packed
  pure val conditionalPublication = seedBoth.concat(List(
    exportRef("source", "incoming", "missingRef"), exportRef("source", "bad/name", "invalidRef"),
    exportRef("source", "pinned", "candidate"), exportBundle("source", "root", "byId"),
    exportBundle("source", "oldHead", "prior"), exportRef("source", "main", "divergent"),
    begin("dest", "read", "busy"), exportRef("dest", "main", "busyExport"),
    publish("prior", "incoming", "none", "busyPush"), abort("busy"),
    publish("prior", "bad/name", "none", "invalidPushRef"), publish("prior", "incoming", "oldHead", "absent"),
    publish("prior", "incoming", "none", "created"), publish("prior", "incoming", "none", "staleSameTip"),
    publish(thin, "incoming", "oldHead", "thinSameTip"), publish("prior", "incoming", "oldHead", "sameTip"),
    publish("divergent", "incoming", "oldHead", "notFastForward"),
    publish("candidate", "incoming", "ancestor", "staleFastForward"),
    begin("source", "write", "move"), update("move", "pinned", "other"), commit("move")))
    .concat(collect("source"))
    .concat(List(exportBundle("source", "root", "collectedSourceTip"), exportRef("source", "pinned", "movedTip"),
      publish("candidate", "incoming", "oldHead", "fastForward"), importBundle("dest", "divergent", "dangling")))
    .concat(collect("dest")).concat(snapshot("incoming", true)).concat(snapshot("main", false)).concat(finish)

  pure val trackingPublication = seedBoth.concat(List(
    exportRef("source", "pinned", "candidate"), exportBundle("source", "oldHead", "prior"),
    begin("dest", "read", "busy"), readTracking("busy", "origin", "main", "noTracking"),
    readTracking("busy", "bad/name", "main", "badTrackingLookup"),
    receive("candidate", "origin", "main", "none", "busyFetch"), abort("busy"),
    receive("candidate", "bad/name", "main", "none", "invalidRemote"),
    receive("candidate", "origin", "bad/name", "none", "invalidTrackingName"),
    receive("candidate", "origin", "main", "none", "trackingCreated"),
    receive("candidate", "origin", "main", "root", "trackingSameTip"),
    receive(thin, "origin", "main", "root", "thinFetch"),
    receive("prior", "origin", "main", "oldHead", "staleRewind"),
    receive("prior", "origin", "main", "root", "rewound")))
    .concat(integrity("dest")).concat(collect("dest")).concat(reopen("dest"))
    .concat(List(begin("dest", "read", "tracking"), readTracking("tracking", "origin", "main", "fetchedTip"),
      read("tracking", "main", "unmovedHead")))
    .concat(decodeCommit("tracking", "fetchedTip", "fetchedView"))
    .concat(List(abort("tracking"))).concat(finish)

  pure val trackingApply = seedBoth.concat(List(
    exportRef("source", "pinned", "candidate"), exportBundle("source", "oldHead", "prior"),
    applyTracking("origin", "main", "oldHead", "incoming", "none"),
    applyTracking("bad/name", "main", "oldHead", "incoming", "none"),
    applyTracking("origin", "bad/name", "oldHead", "incoming", "none"),
    applyTracking("origin", "main", "oldHead", "bad/name", "none"),
    receive("prior", "origin", "main", "none", "oldTracking"),
    begin("dest", "read", "busy"), applyTracking("origin", "main", "oldHead", "incoming", "none"), abort("busy"),
    applyTracking("origin", "main", "oldHead", "incoming", "none"),
    receive("candidate", "origin", "main", "oldHead", "newTracking"),
    begin("dest", "read", "inspect"), readTracking("inspect", "origin", "main", "inspectedTracking"),
    read("inspect", "incoming", "inspectedHead"), abort("inspect"),
    // The head writer wins before apply, even though the two current tips are equal.
    begin("dest", "write", "competingHead"), update("competingHead", "incoming", "root"), commit("competingHead"),
    applyTracking("origin", "main", "inspectedTracking", "incoming", "inspectedHead"),
    begin("dest", "write", "restoreHead"), update("restoreHead", "incoming", "oldHead"), commit("restoreHead"),
    // The fetch writer also wins before apply and the two current tips again equal.
    receive("prior", "origin", "main", "root", "rewoundTracking"),
    applyTracking("origin", "main", "inspectedTracking", "incoming", "oldHead"),
    applyTracking("origin", "main", "oldHead", "incoming", "oldHead"),
    receive("candidate", "origin", "main", "oldHead", "fetchedAgain"),
    applyTracking("origin", "main", "root", "main", "keep"),
    applyTracking("origin", "main", "root", "incoming", "none"),
    applyTracking("origin", "main", "root", "pinned", "oldHead"),
    applyTracking("origin", "main", "root", "incoming", "oldHead"),
    applyTracking("origin", "main", "root", "incoming", "root"),
    receive("prior", "origin", "main", "root", "rewoundAgain"),
    applyTracking("origin", "main", "root", "incoming", "root"),
    applyTracking("origin", "main", "oldHead", "incoming", "root")))
    .concat(collect("dest")).concat(snapshot("incoming", true))
    .concat(List(begin("dest", "read", "afterApply"), readTracking("afterApply", "origin", "main", "stillTracking"),
      read("afterApply", "main", "oldMain"), abort("afterApply"))).concat(finish)

  pure val receiptPublication = seedBoth.concat(List(
    exportBundle("source", "root", "receiptCanonical"),
    publish(minimal, "incoming", "none", "legacy"),
    receipt(minimal, "incoming", "none", "unused", "noBackfill"),
    lookupReceipt("unused", "incoming", "none", "oldHead", sameTipSha256, "missingLegacy"),
    receipt(minimal, "incoming", "oldHead", "bad/name", "invalidOperation"),
    receipt(minimal, "incoming", "oldHead", "same-tip", "sameTipReceipt"),
    receipt(thin, "incoming", "oldHead", "push-A", "truncatedIntent"),
    lookupReceipt("push-A", "incoming", "oldHead", "root", receiptSha256, "notYetRecorded"),
    receipt(alternative, "incoming", "oldHead", "push-A", "firstReceipt"),
    lookupReceipt("push-A", "incoming", "oldHead", "root", receiptSha256, "immediateLookup"),
    lookupReceipt("push-A", "pinned", "oldHead", "root", receiptSha256, "lookupWrongHead"),
    lookupReceipt("push-A", "incoming", "root", "root", receiptSha256, "lookupWrongExpectedTip"),
    lookupReceipt("push-A", "incoming", "none", "root", receiptSha256, "lookupWrongExpectedTag"),
    lookupReceipt("push-A", "incoming", "oldHead", "oldHead", receiptSha256, "lookupWrongRoot"),
    lookupReceipt("push-A", "incoming", "oldHead", "root", sameTipSha256, "lookupWrongDigest"),
    begin("dest", "read", "lookupBusy"),
    lookupReceipt("push-A", "incoming", "oldHead", "root", receiptSha256, "busyLookup"), abort("lookupBusy"),
    receipt(alternative, "incoming", "oldHead", "push-A", "immediateRetry"),
    receipt(alternative, "incoming", "root", "push-A", "expectedCollision"),
    begin("dest", "write", "restoreGuards"), create("restoreGuards", "pinned", "oldHead"),
    update("restoreGuards", "incoming", "oldHead"), commit("restoreGuards"),
    receipt(alternative, "pinned", "oldHead", "push-A", "refCollision"),
    receipt(minimal, "incoming", "oldHead", "push-A", "selectedCollision"),
    receipt("receiptCanonical", "incoming", "oldHead", "push-A", "payloadCollision"),
    begin("dest", "write", "move"), release("move", "pinned", "oldHead"),
    update("move", "incoming", "keep"), commit("move")))
    .concat(collect("dest")).concat(reopen("dest")).concat(List(
      exportBundle("dest", "root", "collectedReceiptRoot"),
      exportBundle("dest", "oldHead", "collectedSameTipRoot"),
      lookupReceipt("push-A", "incoming", "oldHead", "root", receiptSha256, "lookupAfterCollection"),
      lookupReceipt("same-tip", "incoming", "oldHead", "oldHead", sameTipSha256, "lookupSameTipAfterCollection"),
      receipt(alternative, "incoming", "oldHead", "push-A", "retryAfterCollection"),
      receipt(minimal, "incoming", "oldHead", "same-tip", "sameTipRetryAfterCollection")))
    .concat(integrity("dest")).concat(List(
      receipt(minimal, "pinned", "none", "initial", "firstCreation"),
      lookupReceipt("initial", "pinned", "none", "oldHead", sameTipSha256, "lookupExpectedAbsent")))
    .concat(finish)

  var histories: List[List[Request]]
  action init = histories' = List(
    seedBoth.concat(outbound).concat(List(exportBundle("dest", "imported", "reexported"),
      exportBundle("source", "root", "repeated"), importBundle("dest", alternative, "alternative"),
      importBundle("dest", variants.select(v => v.name == "thin").head().packed, "thinOverExisting"))).concat(finish),
    seedBoth.concat(List(importBundle("dest", alternative, "alternative"),
      exportBundle("dest", "alternative", "altExport"), exportBundle("source", "root", "firstExport"))).concat(finish),
    seedBoth.concat(outbound).concat(snapshot("main", false))
      .concat(List(begin("dest", "read", "absent"), read("absent", "incoming", "absent"), abort("absent")))
      .concat(stage).concat(snapshot("incoming", true)).concat(snapshot("main", false))
      .concat(List(begin("dest", "write", "publish"), update("publish", "main", "imported"), commit("publish")))
      .concat(snapshot("main", true)).concat(finish),
    seedBoth.concat(outbound).concat(beforeReturn).concat(returnResult).concat(releaseStaging).concat(finish),
    seedDest.concat(List(begin("dest", "read", "busy"), importBundle("dest", minimal, "busyId"),
      exportBundle("dest", "keep", "busyBundle"), abort("busy"),
      exportBundle("dest", "ffffffffffffffffffffffffffffffff", "missingBundle")))
      .concat(badVariants.foldl(List(), (out, fixture) => out.append(importBundle("dest", fixture.packed, fixture.name))))
      .concat(List(importBundle("dest", minimal, "minimal"), importBundle("dest", minimal, "minimalAgain"), close("dest"))),
    conditionalPublication,
    trackingPublication,
    trackingApply,
    receiptPublication
  )
  action step = histories' = histories
}
