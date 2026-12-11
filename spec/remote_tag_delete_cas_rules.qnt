// Exact state and operation order for real CAS sessions, independent of output.
module remote_tag_delete_cas_rules {
  type Attempt = { label: str, status: str, tags: List[str], headsPreserved: bool, receipts: List[str],
    receiptValuesChanged: List[str], profilePreserved: bool, immutableBefore: List[str],
    immutableAfter: List[str], operations: List[str], reaped: bool }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("missing", "mismatch", "success", "last", "cas-concurrent-receipt", "cas-concurrent-prune",
    "cas-concurrent-tag", "cas-concurrent-delete-tag", "cas-conflict", "crash-before-publish",
    "crash-after-publish", "bad-publish-reply", "publish-transport-error", "publish-protocol-error",
    "write-rejected", "publish-rejected-close-nonzero", "close-noise", "close-nonzero", "close-error",
    "conflict-close-nonzero", "invalid-null", "invalid-absent", "invalid-uppercase", "invalid-short")
  pure val invalid = Set("invalid-null", "invalid-absent", "invalid-uppercase", "invalid-short")
  pure val conflict = Set("cas-concurrent-receipt", "cas-concurrent-prune", "cas-conflict")
  pure val lost = Set("crash-before-publish", "crash-after-publish", "bad-publish-reply", "publish-transport-error",
    "publish-protocol-error", "publish-rejected-close-nonzero", "close-noise", "close-nonzero", "close-error", "conflict-close-nonzero")
  pure val removed = Set("success", "last", "crash-after-publish", "bad-publish-reply", "publish-transport-error",
    "publish-protocol-error", "close-noise", "close-nonzero", "close-error")
  pure def status(label: str): str = if (invalid.contains(label)) "invalid_argument"
    else if (Set("missing", "cas-concurrent-delete-tag").contains(label)) "not_found"
    else if (Set("mismatch", "cas-concurrent-tag").contains(label)) "invalid_state"
    else if (conflict.contains(label)) "conflict"
    else if (lost.contains(label)) "outcome_unknown"
    else if (label == "write-rejected") "write_rejected" else "ok"
  pure def tags(label: str): List[str] = if (label == "last") List()
    else if (removed.contains(label) or Set("missing", "cas-concurrent-delete-tag").contains(label)) List("other:other")
    else List("other:other", if (label == "cas-concurrent-tag") "review:new" else "review:old")
  pure def operations(label: str): List[str] = if (invalid.contains(label)) List("capabilities", "close")
    else if (Set("missing", "mismatch").contains(label)) List("capabilities", "get_metadata", "close")
    else List("capabilities", "get_metadata", "cas_metadata")
      .concat(if (conflict.contains(label) or Set("cas-concurrent-tag", "cas-concurrent-delete-tag", "conflict-close-nonzero").contains(label)) List("get_metadata") else List())
      .concat(if (Set("crash-before-publish", "crash-after-publish", "bad-publish-reply", "publish-transport-error", "publish-protocol-error").contains(label)) List() else List("close"))
  // The sentinel digest is a fixed fixture input, not a value learned from replay.
  pure val sentinel = List("sentinel:f4367f5358a82c1c7cf1ff83e668d75bb7c0282ecf225d8896cf7c7e113d1fc8")
  pure def verdict(row: Attempt): str = if (all {
    row.status == status(row.label), row.tags == tags(row.label), row.headsPreserved,
    row.receipts == (if (row.label == "cas-concurrent-receipt") List("concurrent", "first", "neighbor")
      else if (row.label == "cas-concurrent-prune") List("neighbor") else List("first", "neighbor")),
    row.receiptValuesChanged == List(), row.profilePreserved,
    row.immutableBefore == sentinel, row.immutableAfter == sentinel,
    row.operations == operations(row.label), row.reaped,
  }) "pass" else "tag_delete_cas_contract"
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.foldl(List(), (out, row) => out.append(row.label)) == labels
  pure val control: Attempt = { label: "success", status: "ok", tags: List("other:other"), headsPreserved: true,
    receipts: List("first", "neighbor"), receiptValuesChanged: List(), profilePreserved: true,
    immutableBefore: sentinel, immutableAfter: sentinel,
    operations: List("capabilities", "get_metadata", "cas_metadata", "close"), reaped: true }
  pure val controlsPass = all {
    verdict(control) == "pass", verdict({ ...control, headsPreserved: false }) != "pass",
    verdict({ ...control, tags: List() }) != "pass",
    verdict({ ...control, receipts: List("neighbor") }) != "pass",
    verdict({ ...control, receiptValuesChanged: List("first") }) != "pass",
    verdict({ ...control, immutableAfter: List() }) != "pass",
    verdict({ ...control, immutableBefore: List(), immutableAfter: List() }) != "pass",
    verdict({ ...control, immutableAfter: List("sentinel:changed") }) != "pass",
    verdict({ ...control, operations: List("capabilities", "get_metadata", "cas_metadata", "get_metadata", "cas_metadata", "close") }) != "pass",
    verdict({ ...control, label: "close-nonzero" }) != "pass",
    verdict({ ...control, profilePreserved: false }) != "pass",
    verdict({ ...control, reaped: false }) != "pass",
  }
}
