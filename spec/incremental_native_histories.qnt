module incremental_native_histories {
  import transfer_histories as h from "./transfer_histories"
  pure def call(op: str, args: List[str]): h::Request = h::call(op, args)
  pure val digest = "857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e"
  pure def publish(op: str, expected: str, operation: str, out: str): h::Request =
    call(op, List("dest", "wire", "scratch", "incoming", expected, operation, out))
  pure def lookup(op: str, operation: str, expected: str, out: str): h::Request =
    call(op, List("dest", operation, "incoming", expected, "oldHead", digest, out))
  pure val receive = "repo_import_incremental_file_expected_receipt"
  pure val inspect = "repo_lookup_incremental_file_push_receipt"
  pure val requests = h::seedBoth.concat(List(
    h::begin("source", "read", "records"),
    call("txn_export_record_file", List("records", "datum", "first", "datum-frame")),
    call("txn_export_record_file", List("records", "node", "literal", "node-frame")),
    call("txn_export_record_file", List("records", "dag", "inner", "dag-frame")),
    call("txn_export_record_file", List("records", "tree", "mainTree", "tree-frame")),
    call("txn_export_record_file", List("records", "commit", "root", "commit-frame")),
    call("txn_export_record_file", List("records", "datum", "first", "datum-frame")),
    call("txn_export_record_file", List("records", "node", "first", "wrong-frame")),
    h::abort("records"),
    h::begin("source", "write", "not-read"),
    call("txn_export_record_file", List("not-read", "datum", "first", "write-frame")),
    h::commit("not-read"),
    call("repo_export_commit_file", List("source", "oldHead", "wire", "scratch-export", "selected")),
    publish(receive, "none", "push-A", "accepted"),
    publish(receive, "none", "push-A", "retried"),
    lookup(inspect, "push-A", "none", "looked"),
    lookup("repo_lookup_file_push_receipt", "push-A", "none", "wrong-profile"),
    publish("repo_import_file_expected_receipt", "none", "push-A", "wrong-import-profile"),
    publish(receive, "oldHead", "push-A", "changed-intent"),
    publish(receive, "none", "unused", "stale"),
    publish(receive, "oldHead", "same-tip", "same"),
    lookup(inspect, "unused", "none", "missing"),
    publish("repo_import_file_expected_receipt", "oldHead", "initial", "m1-same"),
    lookup(inspect, "initial", "oldHead", "m1-collision"),
    h::begin("dest", "write", "release"), h::release("release", "incoming", "oldHead"), h::commit("release")
  )).concat(h::collect("dest")).concat(List(
    lookup(inspect, "push-A", "none", "historical"),
    publish(receive, "none", "push-A", "historical-retry")
  )).concat(h::integrity("dest")).concat(h::finish)
  var histories: List[List[h::Request]]
  action init = histories' = List(requests)
  action step = histories' = histories
}
