module tag_transport_histories {
  import transfer_histories as h from "./transfer_histories"
  import transfer_fixture as f from "./transfer_fixture"
  pure def call(op: str, args: List[str]): h::Request = h::call(op, args)
  pure val digest = "857eae0495acd04ecec1dc3a2714f057fd82ec6f738b5179cfbb8e2bdc7c500e"
  pure val receive = "repo_import_incremental_file_tag_receipt"
  pure val inspect = "repo_lookup_incremental_file_tag_push_receipt"
  pure val track = "repo_import_file_tracking_tag"
  pure def push(wire: str, operation: str, out: str): h::Request =
    call(receive, List("dest", wire, "scratch", "incoming", operation, "0", "0", out))
  pure def lookup(operation: str, root: str, hash: str, out: str): h::Request =
    call(inspect, List("dest", operation, "incoming", root, hash, out))
  pure def fetch(wire: str, expected: str, out: str): h::Request =
    call(track, List("dest", wire, "scratch", "origin", "main", expected, out))
  pure val requests = h::seedBoth.concat(f::variants.select(v => v.status != "ok").foldl(List(),
    (out, row) => out.concat(List(push(row.packed, "unused", "invalid-tag-stream"),
      fetch(row.packed, "none", "invalid-tracking-tag-stream"))))).concat(List(
    // Same name head/tag are distinct; receipt operation IDs are NOT distinct.
    call("repo_import_incremental_file_expected_receipt", List("dest", h::minimal, "scratch", "incoming", "none", "same-tip", "false", "0", "0", "head")),
    lookup("unused", "oldHead", digest, "absent"),
    push(h::minimal, "push-A", "accepted"),
    push(h::minimal, "push-A", "retry"),
    push(h::thin, "push-A", "invalid-stream-even-for-retry"),
    push(h::minimal, "unused", "same-tip-new-op-rejected"),
    push(h::alternative, "unused", "overwrite-rejected"),
    push(h::minimal, "bad/name", "invalid-operation"),
    lookup("push-A", "oldHead", digest, "historical"),
    lookup("push-A", "root", digest, "wrong-root"),
    lookup("push-A", "oldHead", "0000000000000000000000000000000000000000000000000000000000000000", "wrong-digest"),
    call("repo_lookup_incremental_file_push_receipt", List("dest", "push-A", "incoming", "none", "oldHead", digest, "false", "wrong-kind")),
    call("repo_import_incremental_file_expected_receipt", List("dest", h::minimal, "scratch", "incoming", "oldHead", "push-A", "false", "0", "0", "head-collision")),
    push(h::minimal, "same-tip", "tag-collision"),
    lookup("same-tip", "oldHead", digest, "head-receipt-cannot-ack-tag"),
    h::receive(h::minimal, "origin", "main", "none", "tracking-head"),
    fetch(h::alternative, "none", "tag-fetched"),
    fetch(h::alternative, "root", "same-tracking-tip"),
    fetch(h::minimal, "root", "rewound"),
    fetch(h::alternative, "root", "stale"),
    h::begin("dest", "read", "inspect"),
    call("txn_ref_get", List("inspect", "incoming", "head-unchanged")),
    call("txn_tag_get", List("inspect", "incoming", "tag-tip")),
    call("txn_tracking_ref_get", List("inspect", "origin", "main", "tracking-head-unchanged")),
    call("txn_tracking_tag_get", List("inspect", "origin", "main", "tracking-tag")),
    call("txn_push_receipt_get", List("inspect", "push-A", "tag-ack")), h::abort("inspect"),
    h::begin("dest", "write", "release"),
    call("txn_tag_delete_expected", List("release", "incoming", "oldHead")),
    h::release("release", "incoming", "oldHead"), h::commit("release"),
    // Receipt survives local-tag deletion. Retry never recreates the tag.
    lookup("push-A", "oldHead", digest, "released-historical"),
    push(h::minimal, "push-A", "released-retry"),
    h::begin("dest", "read", "missing-tag"),
    call("txn_tag_get", List("missing-tag", "incoming", "still-absent")), h::abort("missing-tag"),
    h::close("dest"), h::open("dest", "existing"),
    lookup("push-A", "oldHead", digest, "reopened-historical")
  )).concat(h::integrity("dest")).concat(h::finish)
  var histories: List[List[h::Request]]
  action init = histories' = List(requests)
  action step = histories' = histories
}
