module incremental_native_histories {
  import transfer_histories as h from "./transfer_histories"
  pure def call(op: str, args: List[str]): h::Request = h::call(op, args)
  pure val digest = "857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e"
  pure val receive = "repo_import_incremental_file_expected_receipt"
  pure val inspect = "repo_lookup_incremental_file_push_receipt"
  pure def publish(wire: str, expected: str, operation: str, out: str): h::Request =
    call(receive, List("dest", wire, "scratch", "incoming", expected, operation, "false", "0", "0", out))
  pure def lookup(operation: str, expected: str, root: str, hash: str, out: str): h::Request =
    call(inspect, List("dest", operation, "incoming", expected, root, hash, "false", out))
  pure val requests = h::seedBoth.concat(List(
    h::begin("source", "read", "records"),
    call("txn_export_record_file", List("records", "datum", "first", "datum-frame")),
    call("txn_export_record_file", List("records", "node", "literal", "node-frame")),
    call("txn_export_record_file", List("records", "dag", "inner", "dag-frame")),
    call("txn_export_record_file", List("records", "tree", "mainTree", "tree-frame")),
    call("txn_export_record_file", List("records", "commit", "root", "commit-frame")),
    call("txn_export_record_file", List("records", "datum", "first", "datum-frame")),
    call("txn_export_record_file", List("records", "node", "first", "wrong-frame")), h::abort("records"),
    h::begin("source", "write", "not-read"), call("txn_export_record_file", List("not-read", "datum", "first", "write-frame")), h::commit("not-read"),
    lookup("unused", "none", "oldHead", digest, "missing"),
    publish(h::minimal, "none", "push-A", "accepted"), publish(h::minimal, "none", "push-A", "retried"),
    lookup("push-A", "none", "oldHead", digest, "looked"),
    lookup("push-A", "oldHead", "oldHead", digest, "changed-guard"),
    lookup("push-A", "none", "root", digest, "changed-root"),
    lookup("push-A", "none", "oldHead", "0000000000000000000000000000000000000000000000000000000000000000", "changed-hash"),
    publish(h::minimal, "oldHead", "push-A", "changed-intent"), publish(h::minimal, "none", "unused", "stale"),
    publish(h::minimal, "oldHead", "same-tip", "same"),
    h::begin("dest", "write", "release"), h::release("release", "incoming", "oldHead"), h::commit("release")
  )).concat(h::collect("dest")).concat(List(
    h::close("dest"), h::open("dest", "existing"),
    lookup("push-A", "none", "oldHead", digest, "historical"),
    publish(h::minimal, "none", "push-A", "historical-retry")
  )).concat(h::integrity("dest")).concat(List(
    // Opaque native metadata inspection and exact guarded pruning, one call/step.
    h::begin("dest", "write", "receipts"),
    call("txn_push_receipt_list", List("receipts")),
    call("txn_push_receipt_get", List("receipts", "push-A", "ack-A")),
    call("txn_push_receipt_get", List("receipts", "same-tip", "ack-same")),
    call("txn_push_receipt_get", List("receipts", "unused", "missing-ack")),
    call("txn_push_receipt_get", List("receipts", "bad/name", "bad-ack")), h::commit("receipts"),
    h::begin("dest", "write", "aborted-prune"),
    call("txn_push_receipt_delete_expected", List("aborted-prune", "push-A", "ack-A")),
    call("txn_push_receipt_get", List("aborted-prune", "push-A", "deleted-in-txn")), h::abort("aborted-prune"),
    h::begin("dest", "write", "poisoned-prune"),
    call("txn_push_receipt_delete_expected", List("poisoned-prune", "push-A", "ack-A")),
    call("txn_push_receipt_delete_expected", List("poisoned-prune", "same-tip", "ack-A")), h::commit("poisoned-prune"),
    h::begin("dest", "read", "restored"),
    call("txn_push_receipt_get", List("restored", "push-A", "restored-ack")),
    call("txn_push_receipt_delete_expected", List("restored", "push-A", "ack-A")), h::abort("restored"),
    h::begin("dest", "write", "invalid-guard"),
    call("txn_push_receipt_delete_expected", List("invalid-guard", "push-A", "00")), h::commit("invalid-guard"),
    h::begin("dest", "write", "prune"),
    call("txn_push_receipt_delete_expected", List("prune", "push-A", "ack-A")), h::commit("prune"),
    lookup("push-A", "none", "oldHead", digest, "deliberately-forgotten"),
    h::begin("dest", "write", "missing-prune"),
    call("txn_push_receipt_delete_expected", List("missing-prune", "push-A", "ack-A")), h::commit("missing-prune"),
    h::begin("dest", "write", "neighbor"),
    call("txn_push_receipt_get", List("neighbor", "same-tip", "surviving-ack")),
    call("txn_push_receipt_delete_expected", List("neighbor", "same-tip", "ack-same")), h::commit("neighbor"),
    h::begin("dest", "read", "empty-receipts"),
    call("txn_push_receipt_list", List("empty-receipts")), h::abort("empty-receipts")
  )).concat(h::integrity("dest")).concat(h::finish)
  var histories: List[List[h::Request]]
  action init = histories' = List(requests)
  action step = histories' = histories
}
