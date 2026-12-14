// Packed application observations, independently specified from fixture inputs.
// A catalog retains whole packs; receipts retain none. Shallow audit is not a
// full closure verdict, and routine publication never HEAD-preflights old packs.
module cas_tags_rules {
  type Attempt = { label: str, status: str, headsPreserved: bool, tagsPreserved: bool,
    receiptsPreserved: bool, metadataPreserved: bool, immutablePreserved: bool,
    oldBytesPreserved: bool, sourcePreserved: bool, heads: List[str], tags: List[str],
    receipts: List[str], puts: int, cas: int, deletes: int, resultKind: str, reportTags: int,
    nativeHeads: int, nativeTags: int, nativeMatches: int, nativeRecords: int, nativeTracking: str }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("old-layout", "head-create", "tag-create", "same-tip-tag", "nonabsent-tag",
    "kind-collision", "typed-inspection", "tag-receipt-prune", "warm-indexes", "missing-pack-no-repair",
    "missing-tag-gc", "tag-only-gc-inspect", "tag-only-gc-collect", "all-parent-native-readback",
    "historical-tag-create", "receipt-only-payload-free", "receipt-only-gc-inspect", "receipt-only-gc-collect",
    "typed-historical-recovery", "historical-prune", "released-history-gc", "post-preflight-writer",
    "wrong-raw-tag", "descriptor-bounds", "receipt-missing-kind", "receipt-nonabsent", "receipt-foreign-target",
    "receipt-invalid-id", "receipt-payload-mode", "default-membership-not-closure", "missing-parent-native-reject")
  pure val publications = Set("head-create", "tag-create", "warm-indexes", "missing-pack-no-repair", "historical-tag-create")
  pure val freshPacks = Set("head-create", "tag-create", "historical-tag-create")
  pure val prunes = Set("tag-receipt-prune", "historical-prune")
  pure val damaged = Set("missing-tag-gc", "wrong-raw-tag", "descriptor-bounds", "receipt-missing-kind",
    "receipt-nonabsent", "receipt-foreign-target", "receipt-invalid-id", "receipt-payload-mode", "missing-parent-native-reject")
  pure def status(label: str): str =
    if (label == "old-layout") "unsupported_profile"
    else if (Set("same-tip-tag", "kind-collision").contains(label)) "invalid_state"
    else if (label == "nonabsent-tag") "invalid_argument"
    else if (label == "post-preflight-writer") "conflict"
    else if (damaged.contains(label)) "integrity_error" else "ok"
  pure def verdict(a: Attempt): str = {
    val publication = publications.contains(a.label)
    val prune = prunes.contains(a.label)
    val released = a.label == "receipt-only-gc-collect"
    val readback = a.label == "all-parent-native-readback"
    val report = Set("tag-only-gc-inspect", "receipt-only-gc-inspect").contains(a.label)
    if (all {
      a.status == status(a.label), a.sourcePreserved,
      a.headsPreserved == not(Set("head-create", "warm-indexes", "missing-pack-no-repair").contains(a.label)),
      a.tagsPreserved == not(Set("tag-create", "historical-tag-create").contains(a.label)),
      a.receiptsPreserved == not(publication or prune),
      a.metadataPreserved == not(publication or prune),
      a.immutablePreserved == not(freshPacks.contains(a.label) or released),
      a.oldBytesPreserved == not(released),
      a.cas == (if (publication or prune or a.label == "post-preflight-writer") 1 else 0),
      a.puts == (if (freshPacks.contains(a.label)) 1 else 0),
      a.deletes == (if (released) 1 else 0),
      a.resultKind == (if (a.label == "typed-inspection") "tag" else ""),
      a.reportTags == (if (report) 1 else if (a.label == "default-membership-not-closure") 2 else -1),
      a.nativeHeads == (if (readback) 0 else -1), a.nativeTags == (if (readback) 0 else -1),
      a.nativeMatches == (if (readback) 20 else -1), a.nativeRecords == (if (readback) 20 else -1),
      a.nativeTracking == (if (readback) "tag-merge" else ""),
      if (Set("head-create", "tag-create", "same-tip-tag").contains(a.label)) a.heads == List("review:base") else true,
      if (Set("tag-create", "same-tip-tag", "released-history-gc").contains(a.label)) a.tags == List("review:tag-merge") else true,
      if (a.label == "post-preflight-writer") all {
        a.heads == List("cache:base", "review:base", "warm:base"),
        a.tags == List("review:tag-merge", "rival:side"), a.receipts == List("cache", "head", "rival", "warm")
      } else true,
    }) "pass" else "packed-cas-tag-contract"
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
    verdictAccepted(verdict(good)), not(verdictAccepted(verdict({ ...good, status: "ok" }))),
    not(verdictAccepted(verdict({ ...good, cas: 1 }))), not(verdictAccepted(verdict({ ...good, puts: 1 }))),
    not(verdictAccepted(verdict({ ...good, tagsPreserved: false }))),
    not(verdictAccepted(verdict({ ...good, sourcePreserved: false }))),
    not(verdictAccepted(verdict({ ...good, label: "missing-pack-no-repair", status: "integrity_error" }))),
    not(verdictAccepted(verdict({ ...good, label: "receipt-only-gc-collect", status: "ok", deletes: 0 }))),
    not(verdictAccepted(verdict({ ...good, label: "missing-parent-native-reject", status: "ok" }))),
    not(verdictAccepted(verdict({ ...good, label: "all-parent-native-readback", status: "ok",
      nativeHeads: 0, nativeTags: 0, nativeRecords: 20, nativeMatches: 19, nativeTracking: "tag-merge" }))),
  }
}
