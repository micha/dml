// Workflow replay against real executable CAS sessions, separate from core API.
// Expected status, exact rows and I/O ordering derive only from scenario inputs.
module remote_head_delete_cas_rules {
  type Attempt = { label: str, status: str, heads: List[str], receipts: List[str],
    receiptValuesChanged: List[str], profilePreserved: bool, immutablePreserved: bool,
    immutableBefore: List[str], immutableAfter: List[str], operations: List[str], reaped: bool }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("missing", "mismatch", "success", "last", "deleted-receipt-pin", "deleted-released-pin",
    "surviving-head-pin", "cas-concurrent-receipt",
    "cas-concurrent-prune", "cas-concurrent-head", "cas-concurrent-delete-head",
    "cas-conflict", "crash-before-publish", "crash-after-publish", "bad-publish-reply",
    "publish-transport-error", "publish-protocol-error", "write-rejected",
    "publish-rejected-close-nonzero", "close-noise", "close-nonzero", "close-error",
    "conflict-close-nonzero", "invalid-null", "invalid-absent", "invalid-uppercase", "invalid-short")
  pure val invalid = Set("invalid-null", "invalid-absent", "invalid-uppercase", "invalid-short")
  pure val conflict = Set("cas-concurrent-receipt", "cas-concurrent-prune", "cas-conflict")
  pure val lost = Set("crash-before-publish", "crash-after-publish", "bad-publish-reply",
    "publish-transport-error", "publish-protocol-error", "publish-rejected-close-nonzero",
    "close-noise", "close-nonzero", "close-error", "conflict-close-nonzero")
  pure val removed = Set("success", "last", "deleted-receipt-pin", "deleted-released-pin", "surviving-head-pin", "crash-after-publish", "bad-publish-reply",
    "publish-transport-error", "publish-protocol-error", "close-noise", "close-nonzero", "close-error")
  pure def status(label: str): str =
    if (invalid.contains(label)) "invalid_argument"
    else if (Set("missing", "cas-concurrent-delete-head").contains(label)) "not_found"
    else if (label == "surviving-head-pin") "integrity_error"
    else if (Set("mismatch", "cas-concurrent-head").contains(label)) "invalid_state"
    else if (conflict.contains(label)) "conflict"
    else if (lost.contains(label)) "outcome_unknown"
    else if (label == "write-rejected") "write_rejected" else "ok"
  pure def heads(label: str): List[str] =
    if (Set("last", "deleted-receipt-pin", "deleted-released-pin").contains(label)) List()
    else if (removed.contains(label) or Set("missing", "cas-concurrent-delete-head").contains(label)) List("other:other")
    else List("other:other", if (label == "cas-concurrent-head") "review:new" else "review:old")
  pure def operations(label: str): List[str] =
    if (invalid.contains(label)) List("capabilities", "close")
    else if (Set("missing", "mismatch").contains(label)) List("capabilities", "get_metadata", "close")
    else List("capabilities", "get_metadata", "cas_metadata")
      .concat(if (conflict.contains(label) or Set("cas-concurrent-head", "cas-concurrent-delete-head", "conflict-close-nonzero", "deleted-receipt-pin", "deleted-released-pin", "surviving-head-pin").contains(label)) List("get_metadata") else List())
      .concat(if (Set("crash-before-publish", "crash-after-publish", "bad-publish-reply", "publish-transport-error", "publish-protocol-error").contains(label)) List() else List("close"))
  pure val sentinel = List("sentinel:97e99d0af4a5861a99215f69f276557ddbcff245a4799986a6531454f5c3ae4a")
  pure def verdict(row: Attempt): str = if (all {
    row.status == status(row.label), row.heads == heads(row.label),
    row.receipts == (if (row.label == "cas-concurrent-receipt") List("concurrent", "first", "neighbor")
      else if (row.label == "cas-concurrent-prune") List("neighbor")
      else if (Set("deleted-released-pin", "surviving-head-pin").contains(row.label)) List() else List("first", "neighbor")),
    row.receiptValuesChanged == List(), row.profilePreserved, row.immutablePreserved,
    row.immutableBefore == sentinel, row.immutableAfter == sentinel,
    row.operations == operations(row.label), row.reaped,
  }) "pass" else "head_delete_cas_contract"
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append(row.label)) == labels
  pure val control: Attempt = { label: "success", status: "ok", heads: List("other:other"),
    receipts: List("first", "neighbor"), receiptValuesChanged: List(), profilePreserved: true,
    immutablePreserved: true, immutableBefore: sentinel, immutableAfter: sentinel,
    operations: List("capabilities", "get_metadata", "cas_metadata", "close"), reaped: true }
  // Receipts retain nothing. A remaining uncatalogued live head is integrity
  // damage, but an historical receipt alone requires no body or index GET.
  pure val pinControl: Attempt = { ...control, label: "deleted-receipt-pin", status: "ok", heads: List(),
    operations: List("capabilities", "get_metadata", "cas_metadata", "get_metadata", "close") }
  pure val controlsPass = all {
    verdict(control) == "pass",
    verdict(pinControl) == "pass",
    verdict({ ...pinControl, status: "integrity_error" }) != "pass",
    verdict({ ...pinControl, operations: List("capabilities", "get_metadata", "cas_metadata", "close") }) != "pass",
    verdict({ ...pinControl, label: "surviving-head-pin", receipts: List(), heads: List("other:other"), status: "integrity_error" }) == "pass",
    verdict({ ...pinControl, label: "surviving-head-pin", receipts: List(), heads: List("other:other"), status: "ok" }) != "pass",
    verdict({ ...control, heads: List() }) != "pass",
    verdict({ ...control, receipts: List("neighbor") }) != "pass",
    verdict({ ...control, receiptValuesChanged: List("first") }) != "pass",
    verdict({ ...control, immutablePreserved: false }) != "pass",
    verdict({ ...control, immutableBefore: List(), immutableAfter: List() }) != "pass",
    verdict({ ...control, immutableAfter: List() }) != "pass",
    verdict({ ...control, immutableAfter: List("sentinel:changed") }) != "pass",
    verdict({ ...control, immutableAfter: sentinel.append("unexpected:extra") }) != "pass",
    verdict({ ...control, operations: List("capabilities", "get_metadata", "cas_metadata", "get_metadata", "cas_metadata", "close") }) != "pass",
    verdict({ ...control, label: "close-nonzero" }) != "pass",
    verdict({ ...control, reaped: false }) != "pass",
  }
}
