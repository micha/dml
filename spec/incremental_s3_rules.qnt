// Native packed workflow observations. Expectations derive from fixture inputs,
// not observed verdicts. This is separate from one-C-call core replay.
module incremental_s3_rules {
  type Attempt = { mode: str, setup: List[str], status: str, root: str, head: str,
    initialReceipt: bool, changedReceipt: bool, racerReceipt: bool, historicalReceipt: bool,
    other: bool, fresh: bool, racer: bool, metadataChanged: bool, oldUnchanged: bool, oldSize: int, oldTail: int,
    packPutBytes: int, packGetBytes: int, uploadSize: int, uploaded: List[str],
    goldenBase: List[str], goldenMerge: List[str], packPuts: int, metadataPuts: int,
    metadataGets: int, rangeGets: int, fullGets: int, heads: int, postPutGets: int,
    nested: str, lookup: str, lookupPayload: int, lookupMetadata: int,
    tracking: str, nativeUnchanged: bool, localObjects: int, injected: bool }
  type Observation = { attempts: List[Attempt] }
  pure def mapList(xs: List[a], f: a => b): List[b] = xs.foldl(List(), (out, x) => out.append(f(x)))
  pure def filterList(xs: List[a], f: a => bool): List[a] = xs.foldl(List(), (out, x) => if (f(x)) out.append(x) else out)
  pure val modes = List("changed-shared", "same-tip", "cold-index", "missing-old-hot", "corrupt-old-hot",
    "missing-other-head-hot", "historical-unretained", "missing-old-cold", "corrupt-index-cold",
    "wrong-index-hash-cold", "stale", "created-false", "created-false-corrupt-body",
    "created-false-missing-body", "created-false-wrong-head-hash",
    "created-false-missing-head-checksum", "created-false-wrong-head-size",
    "created-true-no-readback", "old-missing-after-new", "old-corrupt-after-new",
    "immutable-timeout", "metadata-race", "lost-ack", "fetch-warm", "fetch-cold",
    "fetch-missing-source", "fetch-corrupt-source", "fetch-complete-local", "fetch-complete-local-missing")
  pure val completeLocal = Set("fetch-complete-local", "fetch-complete-local-missing")
  pure val fetchModes = Set("fetch-warm", "fetch-cold", "fetch-missing-source", "fetch-corrupt-source").union(completeLocal)
  pure val cold = Set("cold-index", "missing-old-cold", "corrupt-index-cold", "wrong-index-hash-cold", "fetch-cold")
  pure val coldDamage = Set("missing-old-cold", "corrupt-index-cold", "wrong-index-hash-cold")
  pure val existing = Set("created-false", "created-false-corrupt-body", "created-false-missing-body",
    "created-false-wrong-head-hash", "created-false-missing-head-checksum", "created-false-wrong-head-size")
  pure val existingDamage = existing.exclude(Set("created-false"))
  pure val fetchDamage = Set("fetch-missing-source", "fetch-corrupt-source")
  pure val lateOldDamage = Set("old-missing-after-new", "old-corrupt-after-new")
  pure def verdict(a: Attempt): str = {
    val fetching = fetchModes.contains(a.mode)
    val early = coldDamage.contains(a.mode) or a.mode == "stale"
    val damage = coldDamage.contains(a.mode) or existingDamage.contains(a.mode) or fetchDamage.contains(a.mode)
    val failed = early or damage or Set("immutable-timeout", "metadata-race", "lost-ack").contains(a.mode)
    val wrote = not(fetching or early or a.mode == "same-tip")
    val committed = not(fetching or early or existingDamage.contains(a.mode) or Set("immutable-timeout", "metadata-race").contains(a.mode))
    val expectedStatus = if (damage) "integrity_error" else if (a.mode == "stale") "invalid_state"
      else if (Set("immutable-timeout", "lost-ack").contains(a.mode)) "outcome_unknown"
      else if (a.mode == "metadata-race") "conflict" else "ok"
    if (not(modes.indices().exists(i => modes[i] == a.mode))) "unknown-mode"
    else if (a.setup != List("ok", "ok", "ok") or a.goldenBase.length() != 5 or a.goldenMerge.length() != 15 or
      a.goldenBase.indices().exists(i => not(a.goldenMerge.indices().exists(j => a.goldenBase[i] == a.goldenMerge[j]))) or
      a.oldSize <= a.oldTail or a.oldTail <= 32) "fixture"
    else if (a.status != expectedStatus or a.root != (if (failed) "" else if (fetching or a.mode == "same-tip") "base" else "merge")) "outcome"
    else if (a.head != (if (committed and not(Set("same-tip", "missing-other-head-hot").contains(a.mode))) "merge" else "base")) "head-atomicity"
    else if (not(a.initialReceipt and a.other) or a.changedReceipt != committed or
      a.racerReceipt != (a.mode == "metadata-race") or a.racer != (a.mode == "metadata-race") or
      a.fresh != (a.mode == "missing-other-head-hot") or
      a.historicalReceipt != (a.mode == "historical-unretained")) "receipts-or-unrelated-ref"
    else if (a.metadataChanged != (committed or a.mode == "metadata-race")) "metadata-atomicity"
    else if (a.oldUnchanged != not(lateOldDamage.contains(a.mode))) "old-history-repaired-or-damaged"
    else if (a.packPuts != (if (wrote) 1 else 0) or
      a.metadataPuts != (if (fetching or early or existingDamage.contains(a.mode) or a.mode == "immutable-timeout") 0
        else if (a.mode == "metadata-race") 2 else 1)) "write-or-retry-budget"
    else if (a.metadataGets != (if (fetching) 1 else if (a.mode == "metadata-race") 5 else 2)) "metadata-read-budget"
    else if (a.heads != (if (existing.contains(a.mode)) 1 else 0)) "conditional-create-head-budget"
    else if (a.rangeGets != (if (cold.contains(a.mode)) 1 else 0) or
      a.fullGets != (if (fetching and not(completeLocal.contains(a.mode))) 1 else 0)) "pack-get-budget"
    else if (a.packGetBytes != (if (a.mode == "missing-old-cold" or a.mode == "fetch-missing-source") 0
      else (if (cold.contains(a.mode)) a.oldTail else 0) + (if (fetching and not(completeLocal.contains(a.mode))) a.oldSize else 0))) "payload-read-budget"
    else if (a.postPutGets != 0) "forbidden-readback"
    else if (a.packPutBytes != a.uploadSize or (a.uploadSize > 0) != wrote or
      a.uploaded != (if (wrote) a.goldenMerge.filterList(key => not(a.goldenBase.indices().exists(i => a.goldenBase[i] == key))) else List())) "wrong-native-delta-or-upload-bytes"
    else if (a.injected != (existing.contains(a.mode) or lateOldDamage.contains(a.mode))) "fault-not-exercised"
    else if (a.nested != (if (a.mode == "metadata-race") "ok" else "")) "second-writer"
    else if (a.lookup != (if (a.mode == "lost-ack") "ok" else "") or a.lookupPayload != 0 or
      a.lookupMetadata != (if (a.mode == "lost-ack") 1 else 0)) "historical-payload-access"
    else if (a.nativeUnchanged != not(fetching and not(fetchDamage.contains(a.mode))) or
      a.localObjects != (if (fetching and not(fetchDamage.contains(a.mode))) 5 else 0) or
      a.tracking != (if (fetchDamage.contains(a.mode)) "not_found" else if (fetching) "base" else "unobserved")) "receive-atomicity"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.mapList(verdict)
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = e.length() == 1 and v.length() == 1 and
    e[0].attempts.mapList(a => a.mode) == modes and v[0].length() == modes.length()
  pure val base = List("a", "b", "c", "d", "e")
  pure val delta = List("f", "g", "h", "i", "j", "k", "l", "m", "n", "o")
  pure val sample: Attempt = { mode: "changed-shared", setup: List("ok", "ok", "ok"), status: "ok", root: "merge", head: "merge",
    initialReceipt: true, changedReceipt: true, racerReceipt: false, historicalReceipt: false, other: true, fresh: false, racer: false,
    metadataChanged: true, oldUnchanged: true, oldSize: 100, oldTail: 50,
    packPutBytes: 200, packGetBytes: 0, uploadSize: 200, uploaded: delta, goldenBase: base, goldenMerge: base.concat(delta),
    packPuts: 1, metadataPuts: 1, metadataGets: 2, rangeGets: 0, fullGets: 0, heads: 0, postPutGets: 0,
    nested: "", lookup: "", lookupPayload: 0, lookupMetadata: 0, tracking: "unobserved", nativeUnchanged: true, localObjects: 0, injected: false }
  pure val existingControl: Attempt = { ...sample, mode: "created-false", heads: 1, injected: true }
  pure val absent: Attempt = { ...sample, mode: "missing-old-cold", status: "integrity_error", root: "", head: "base",
    changedReceipt: false, metadataChanged: false, packPutBytes: 0, uploadSize: 0, uploaded: List(), packPuts: 0, metadataPuts: 0, rangeGets: 1 }
  pure val fetched: Attempt = { ...sample, mode: "fetch-warm", root: "base", head: "base", changedReceipt: false, metadataChanged: false,
    packPutBytes: 0, uploadSize: 0, uploaded: List(), packPuts: 0, metadataPuts: 0, metadataGets: 1, fullGets: 1,
    packGetBytes: 100, nativeUnchanged: false, tracking: "base", localObjects: 5 }
  pure val controlsPass = all {
    verdict(sample) == "pass", verdict(existingControl) == "pass", verdict(absent) == "pass", verdict(fetched) == "pass",
    verdict({ ...fetched, mode: "fetch-complete-local", fullGets: 0, packGetBytes: 0 }) == "pass",
    verdict({ ...fetched, mode: "fetch-complete-local-missing", fullGets: 0, packGetBytes: 0 }) == "pass",
    verdict({ ...fetched, mode: "fetch-complete-local-missing" }) != "pass",
    verdict({ ...sample, fullGets: 1 }) != "pass", verdict({ ...sample, postPutGets: 1 }) != "pass",
    verdict({ ...sample, heads: 1 }) != "pass", verdict({ ...existingControl, heads: 0 }) != "pass",
    verdict({ ...existingControl, heads: 2 }) != "pass", verdict({ ...sample, metadataPuts: 2 }) != "pass",
    verdict({ ...sample, packPutBytes: 201 }) != "pass", verdict({ ...sample, uploaded: base.concat(delta) }) != "pass",
    verdict({ ...sample, uploaded: List() }) != "pass", verdict({ ...sample, oldUnchanged: false }) != "pass",
    verdict({ ...absent, status: "not_found" }) != "pass", verdict({ ...absent, metadataPuts: 1 }) != "pass",
    verdict({ ...fetched, fullGets: 0, packGetBytes: 0 }) != "pass",
    verdict({ ...fetched, nativeUnchanged: true }) != "pass", verdict({ ...fetched, tracking: "not_found" }) != "pass",
    verdict({ ...sample, lookupPayload: 1 }) != "pass",
  }
}
