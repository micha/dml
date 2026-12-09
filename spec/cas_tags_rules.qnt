// Application-level shared CAS observations; no core replay step hides IO.
// Requests/fixture identities, not observed outcomes, choose every verdict.
module cas_tags_rules {
  type Attempt = { label: str, status: str, headsPreserved: bool, tagsPreserved: bool,
    receiptsPreserved: bool, metadataPreserved: bool, immutablePreserved: bool,
    oldBytesPreserved: bool, sourcePreserved: bool, heads: List[str], tags: List[str],
    receipts: List[str], puts: int, cas: int, deletes: int, resultKind: str, reportTags: int,
    nativeHeads: int, nativeTags: int, nativeMatches: int, nativeRecords: int, nativeTracking: str }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("old-layout", "head-create", "tag-create", "same-tip-tag", "nonabsent-tag",
    "kind-collision", "typed-inspection", "tag-receipt-prune", "missing-tag-preflight", "missing-tag-gc",
    "tag-only-gc-inspect", "tag-only-gc-collect", "all-parent-native-readback", "historical-tag-create",
    "receipt-only-missing-preflight", "receipt-only-missing-gc", "receipt-only-gc-inspect", "receipt-only-gc-collect",
    "typed-historical-recovery", "historical-prune", "released-history-gc", "post-preflight-writer",
    "wrong-pointer-kind", "dedup-kind-alias-preflight", "dedup-kind-alias-gc", "receipt-missing-kind",
    "receipt-nonabsent", "receipt-foreign-target", "receipt-invalid-id", "pointer-missing-kind", "missing-parent-native-reject")
  pure val publications = Set("head-create", "tag-create", "historical-tag-create")
  pure val prunes = Set("tag-receipt-prune", "historical-prune")
  pure val inspections = Set("tag-only-gc-inspect", "receipt-only-gc-inspect")
  pure val damaged = Set("missing-tag-preflight", "missing-tag-gc", "receipt-only-missing-preflight",
    "receipt-only-missing-gc", "wrong-pointer-kind", "dedup-kind-alias-preflight", "dedup-kind-alias-gc",
    "missing-parent-native-reject", "receipt-missing-kind", "receipt-nonabsent", "receipt-foreign-target", "receipt-invalid-id", "pointer-missing-kind")
  pure def status(label: str): str =
    if (label == "old-layout") "unsupported_profile"
    else if (Set("same-tip-tag", "kind-collision").contains(label)) "invalid_state"
    else if (label == "nonabsent-tag") "invalid_argument"
    else if (label == "post-preflight-writer") "conflict"
    else if (label == "missing-parent-native-reject") "invalid_payload"
    else if (damaged.contains(label)) "integrity_error" else "ok"
  pure def verdict(a: Attempt): str = {
    val publication = publications.contains(a.label)
    val prune = prunes.contains(a.label)
    val released = a.label == "released-history-gc"
    if (all {
      a.status == status(a.label), a.sourcePreserved,
      a.headsPreserved == (a.label != "head-create"),
      a.tagsPreserved == not(Set("tag-create", "historical-tag-create").contains(a.label)),
      a.receiptsPreserved == not(publication or prune),
      a.metadataPreserved == not(publication or prune),
      a.immutablePreserved == not(publication or released),
      a.oldBytesPreserved == not(released),
      a.cas == (if (publication or prune or a.label == "post-preflight-writer") 1 else 0),
      a.puts == (if (a.label == "head-create" or a.label == "historical-tag-create") 6
                 else if (a.label == "tag-create") 16 else 0),
      a.deletes == (if (released) 6 else 0),
      a.resultKind == (if (a.label == "typed-inspection") "tag" else ""),
      a.reportTags == (if (inspections.contains(a.label)) 1 else -1),
      a.nativeHeads == (if (a.label == "all-parent-native-readback") 0 else -1),
      a.nativeTags == (if (a.label == "all-parent-native-readback") 0 else -1),
      a.nativeMatches == (if (a.label == "all-parent-native-readback") 20 else -1),
      a.nativeRecords == (if (a.label == "all-parent-native-readback") 20 else -1),
      a.nativeTracking == (if (a.label == "all-parent-native-readback") "tag-merge" else ""),
      if (a.label == "head-create" or a.label == "tag-create" or a.label == "same-tip-tag")
        a.heads == List("review:base") else true,
      if (a.label == "tag-create" or a.label == "same-tip-tag" or a.label == "released-history-gc")
        a.tags == List("review:tag-merge") else true,
      if (a.label == "post-preflight-writer")
        a.heads == List("review:base") and a.tags == List("review:tag-merge", "rival:side") and
          a.receipts == List("head", "rival") else true,
    }) "pass" else "typed-cas-contract"
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, row) => out.append(verdict(row)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.foldl(List(), (out, row) => out.append(row.label)) == labels
  pure val good: Attempt = { label: "same-tip-tag", status: "invalid_state", headsPreserved: true,
    tagsPreserved: true, receiptsPreserved: true, metadataPreserved: true, immutablePreserved: true,
    oldBytesPreserved: true, sourcePreserved: true, heads: List("review:base"), tags: List("review:tag-merge"),
    receipts: List("head", "tag"), puts: 0, cas: 0, deletes: 0, resultKind: "", reportTags: -1,
    nativeHeads: -1, nativeTags: -1, nativeMatches: -1, nativeRecords: -1, nativeTracking: "" }
  pure val controlsPass = all {
    verdictAccepted(verdict(good)),
    not(verdictAccepted(verdict({ ...good, status: "ok" }))),
    not(verdictAccepted(verdict({ ...good, cas: 1 }))),
    not(verdictAccepted(verdict({ ...good, puts: 1 }))),
    not(verdictAccepted(verdict({ ...good, tagsPreserved: false }))),
    not(verdictAccepted(verdict({ ...good, headsPreserved: false }))),
    not(verdictAccepted(verdict({ ...good, receiptsPreserved: false }))),
    not(verdictAccepted(verdict({ ...good, sourcePreserved: false }))),
    not(verdictAccepted(verdict({ ...good, immutablePreserved: false }))),
    not(verdictAccepted(verdict({ ...good, label: "typed-inspection", status: "ok", resultKind: "head" }))),
    not(verdictAccepted(verdict({ ...good, label: "all-parent-native-readback", status: "ok",
      nativeHeads: 0, nativeTags: 0, nativeRecords: 20, nativeMatches: 19, nativeTracking: "tag-merge" }))),
  }
}
