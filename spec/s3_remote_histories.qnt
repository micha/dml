module s3_remote_histories {
  type Request = { op: str, args: List[str] }
  type Step = { call: Request, label: str, status: str, result: str, inner: str, source: str, destination: str,
    head: List[str], receipt: List[str], staged: str, metadataChanged: bool, check: str, requests: List[str],
    lineage: List[List[str]] }
  pure def request(label: str, op: str, args: List[str]): Step = { call: { op: op, args: args }, label: label,
    status: "ok", result: "", inner: "", source: "same", destination: "same", head: List(), receipt: List(),
    staged: "", metadataChanged: false, check: "all", requests: List(), lineage: List() }
  pure def seed(role: str, alias: str, value: str, parents: List[str]): Step = {
    ...request("ok", "seed", List(role, alias, alias, value).concat(parents)),
    source: if (role == "sender") "changed" else "same", destination: if (role == "sender") "same" else "changed",
  }
  pure val a = seed("sender", "A", "10", List())
  pure val b = seed("sender", "B", "11", List("A"))
  pure val c = seed("sender", "C", "12", List("A"))
  pure val m = seed("sender", "M", "13", List("B", "C"))
  pure val n = seed("sender", "N", "14", List("M"))
  pure val local = seed("receiver", "local", "99", List())
  pure val meta = List("meta_get")
  pure val readHead = meta.append("blob_get")
  pure val upload = List("blob_put_create", "blob_get")
  pure val createWrite = "meta_put_create"
  pure val matchWrite = "meta_put_match"
  pure def writeTrace(expected: str): List[str] = if (expected == "absent") meta.concat(upload).append(createWrite)
    else readHead.concat(upload).append(matchWrite)
  pure def push(ref: str, selected: str, expected: str): Step = {
    ...request("ok", "push", List(ref, selected, expected)), result: selected, head: List(ref, selected),
    staged: selected, metadataChanged: true, requests: writeTrace(expected),
  }
  pure def receive(ref: str, selected: str, expected: str, id: str, mode: str): Step = {
    ...request("ok", "receive", List(ref, selected, expected, id, mode)), result: selected, head: List(ref, selected),
    receipt: List(id, ref, expected, selected), staged: selected, metadataChanged: true, requests: writeTrace(expected),
  }
  pure def reject(s: Step, label: str, status: str, calls: List[str]): Step = {
    ...request(label, s.call.op, s.call.args), status: status, requests: calls,
  }
  pure def receipt(id: str, ref: str, expected: str, selected: str, result: str): Step = {
    ...request("ok", "receipt", List(ref, selected, expected, id)), result: result, requests: meta,
  }
  pure def tip(ref: str, selected: str): Step = {
    ...request("ok", "tip", List(ref)), result: selected, requests: readHead,
  }
  pure def fetch(selected: str, expected: str): Step = {
    ...request("ok", "fetch", List("main", selected, "upstream", expected)), result: selected,
    destination: "changed", requests: readHead,
  }
  pure val first = { ...receive("main", "M", "C", "first", "lost_ack"),
    label: "ambiguous_commit", status: "outcome_unknown", result: "" }
  pure val loaded = List(List("N", "14", "M"), List("M", "13", "B", "C"), List("B", "11", "A"),
    List("C", "12", "A"), List("A", "10"))
  pure val transfer = List(a, b, c, m, n, local,
    reject(tip("main", ""), "empty_prefix", "not_found", meta), push("main", "C", "absent"),
    reject(push("main", "A", "C"), "not_fast_forward", "invalid_state", readHead),
    reject(fetch("B", "absent"), "wrong_source", "invalid_state", meta), fetch("C", "absent"),
    first, push("main", "N", "M"),
    { ...receipt("first", "main", "C", "M", "M"), label: "historical_receipt" },
    { ...request("historical_retry", "receive", List("main", "M", "C", "first", "plain")), result: "M", requests: meta },
    { ...request("sender_retired", "retire", List()), source: "changed" },
    reject(fetch("N", "absent"), "stale_tracking", "invalid_state", readHead),
    { ...fetch("N", "C"), label: "fetch_second_parent_closure" },
    { ...request("independent_tracking", "inspect", List("main", "upstream")), result: "N", lineage: loaded },
    { ...request("local_head_unchanged", "inspect", List("local", "")), result: "local", lineage: List(List("local", "99")) },
    { ...request("local_head_not_created", "inspect", List("main", "")), status: "not_found" },
    tip("main", "N"))

  pure val same = List(a, b,
    request("alternate_verified", "alternate", List("B-alt", "B")), push("main", "B", "absent"),
    { ...request("same_tip_plain", "push", List("main", "B-alt", "B")), result: "B", requests: readHead },
    { ...receive("main", "B-alt", "B", "same", "plain"), label: "same_tip_receipt", head: List() },
    reject(receive("main", "B", "B", "same", "plain"), "same_root_other_bytes", "invalid_state", meta),
    reject(receive("main", "B", "absent", "new", "plain"), "stale_remote_guard", "invalid_state", meta),
    reject(receive("main", "B", "B", "new", "wrong_digest"), "intent_digest_mismatch", "invalid_argument", List()),
    reject(receive("main", "B", "B", "new", "wrong_root"), "intent_root_mismatch", "invalid_argument", List()),
    reject(receive("main", "B", "B", "new", "bad_bundle"), "truncated_candidate", "invalid_bounds", readHead),
    tip("main", "B"))

  pure def race(label: str, ref: str, selected: str, expected: str, id: str,
      winningRef: str, winner: str, winningId: str, status: str, result: str): Step = {
    ...request(label, "race", List(ref, selected, expected, id, winningRef, winner, winningId)), status: status,
    result: result, inner: winner, head: List(winningRef, winner), receipt: List(winningId, winningRef, expected, winner),
    staged: selected, metadataChanged: true, requests: writeTrace(expected).concat(meta).concat(writeTrace(expected)).concat(meta),
  }
  pure val disjoint = List(a, b, c,
    race("disjoint_conflict_and_absent_in_flight", "main", "B", "absent", "first", "other", "C", "second", "conflict", ""),
    { ...receipt("first", "main", "absent", "B", ""), label: "loser_not_recorded" },
    { ...receive("main", "B", "absent", "first", "plain"), label: "explicit_retry_preserves_winner",
      requests: meta.concat(upload).append(matchWrite) }, tip("other", "C"), tip("main", "B"))
  pure val sameRef = List(a, b, c, push("main", "A", "absent"),
    race("same_ref_conflict", "main", "B", "A", "first", "main", "C", "second", "invalid_state", ""),
    tip("main", "C"), receipt("first", "main", "A", "B", ""))
  pure val sameIntent = List(a, b, push("main", "A", "absent"),
    race("exact_match_wins_race", "main", "B", "A", "first", "main", "B", "first", "ok", "B"),
    receipt("first", "main", "A", "B", "B"))
  pure val collision = List(a, b, c,
    race("global_id_collision", "main", "B", "absent", "first", "other", "C", "first", "invalid_state", ""),
    reject(receipt("first", "main", "absent", "B", ""), "lookup_collision", "invalid_state", meta),
    receipt("first", "other", "absent", "C", "C"))
  pure val abort = List(a, b, c, m, push("main", "A", "absent"),
    { ...reject(receive("main", "B", "A", "first", "abort"), "unpublished_staged_orphan", "outcome_unknown", writeTrace("A")),
      staged: "B" }, receipt("first", "main", "A", "B", ""), tip("main", "A"),
    { ...reject(receive("main", "C", "A", "first", "conditional_conflict"), "definite_409", "conflict", writeTrace("A").concat(meta)),
      staged: "C" }, receipt("first", "main", "A", "C", ""), tip("main", "A"),
    { ...reject(receive("main", "M", "A", "first", "lost_upload"), "lost_upload", "transport_error",
      readHead.append("blob_put_create")), staged: "M" }, receipt("first", "main", "A", "M", ""), tip("main", "A"))

  pure def damaged(mode: str, alias: str, label: str, status: str, check: str, calls: List[str]): List[Step] =
    List(a, b, local, push("other", "A", "absent"),
      { ...receive("main", "B", "absent", "first", "plain"), requests: meta.concat(upload).append(matchWrite) },
      { ...request("ok", "fault", List(mode, alias)), check: check,
        metadataChanged: Set("root", "native", "duplicate", "oversize").contains(mode) },
      { ...reject(tip("main", "B"), label, status, calls), check: check },
      { ...reject(fetch("B", "absent"), "damaged_fetch", status, calls), check: check },
      { ...reject(receive("main", "B", "B", "new", "plain"), "corrupt_head_cannot_be_repaired_by_push", status, calls),
        check: check },
      if (Set("drop", "digest", "short", "root", "native").contains(mode))
        { ...receipt("first", "main", "absent", "B", "B"), label: "receipt_without_bundle", check: check }
      else { ...reject(receipt("first", "main", "absent", "B", "B"), "damaged_receipt", status, calls), check: check })
  pure def inaccessible(mode: str, label: str): List[Step] = List(a,
    request("ok", "fault", List(mode, "")), reject(push("main", "A", "absent"), label, "transport_error", meta))
  pure val scenarios = List(transfer, same, disjoint, sameRef, sameIntent, collision, abort,
    damaged("drop", "B", "missing_bundle", "integrity_error", "meta", readHead),
    damaged("digest", "B", "wrong_digest", "integrity_error", "meta", readHead),
    damaged("short", "B", "truncated_download", "integrity_error", "all", readHead),
    damaged("root", "A", "wrong_bundle_root", "integrity_error", "blobs", readHead),
    damaged("native", "B", "native_bundle_corrupt", "integrity_error", "changed", readHead),
    damaged("duplicate", "", "duplicate_metadata", "integrity_error", "blobs", meta),
    damaged("oversize", "", "metadata_capacity_check", "invalid_bounds", "blobs", meta),
    inaccessible("denied", "forbidden_not_absent"), inaccessible("generic_404", "generic_404_not_absent"),
    inaccessible("missing_bucket", "missing_bucket_not_absent"))
  var histories: List[List[Request]]
  action init = histories' = scenarios.foldl(List(), (out, scene) =>
    out.append(scene.foldl(List(), (calls, row) => calls.append(row.call))))
  action step = histories' = histories
}
