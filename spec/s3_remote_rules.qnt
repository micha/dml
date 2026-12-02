module s3_remote_rules {
  import s3_remote_histories as h from "./s3_remote_histories"

  type Attempt = { op: str, args: List[str], result: List[str], nested: List[str], rows: List[List[str]],
    sample: List[str], source: str, destination: str, metadataChanged: bool, table: str, heads: List[List[str]],
    receipts: List[List[str]], blobs: List[List[str]], requests: List[str] }
  type Observation = { scenario: int, attempts: List[Attempt] }
  type State = { ids: str -> str, digests: str -> str, heads: str -> List[str], receipts: str -> List[str],
    staged: Set[str], exists: bool, verdicts: List[str] }
  pure val blank: State = { ids: Map("" -> "", "absent" -> ""), digests: Map(), heads: Map(), receipts: Map(),
    staged: Set(), exists: false, verdicts: List() }
  pure def rows(seen: List[List[str]]): Set[List[str]] = seen.indices().map(i => seen[i])
  pure def exactRows(seen: List[List[str]], expected: Set[List[str]]): bool =
    seen.length() == expected.size() and rows(seen) == expected
  pure def remember(s: State, alias: str, sample: List[str]): State = if (sample.length() != 2) s else {
    ...s, ids: s.ids.put(alias, sample[0]), digests: s.digests.put(alias, sample[1]),
  }
  pure def input(s: State, wanted: h::Step, seen: Attempt): State = {
    val args = wanted.call.args
    if (wanted.call.op == "seed") remember(s, args[2], seen.sample)
    else if (wanted.call.op == "alternate") remember(s, args[0], seen.sample)
    else s
  }
  pure def expectedState(s: State, wanted: h::Step): State = {
    val hs = wanted.head
    val rec = wanted.receipt
    val heads = if (hs.length() == 0) s.heads else s.heads.put(hs[0],
      List(hs[0], s.ids.get(hs[1]), s.digests.get(hs[1]), "root:sha256"))
    val receipts = if (rec.length() == 0) s.receipts else s.receipts.put(rec[0],
      List(rec[0], "dml-s3-guarded-dmlb-v1", rec[1], if (rec[2] == "absent") "null" else s.ids.get(rec[2]),
        s.ids.get(rec[3]), s.digests.get(rec[3]),
        "expected:profile:ref:root:sha256"))
    val staged = if (wanted.staged == "") s.staged else s.staged.union(Set(s.digests.get(wanted.staged)))
    { ...s, heads: heads, receipts: receipts, exists: s.exists or hs.length() > 0 or rec.length() > 0,
      staged: if (wanted.inner == "") staged else staged.union(Set(s.digests.get(wanted.inner))) }
  }
  pure def lineage(s: State, expected: List[List[str]]): List[List[str]] = expected.foldl(List(), (out, row) => {
    val parents = row.slice(2, row.length()).foldl(List(), (ids, parent) => ids.append(s.ids.get(parent)))
    out.append(List(s.ids.get(row[0]), "1", "736e617073686f74", row[1]).concat(parents))
  })
  pure def check(s: State, wanted: h::Step, seen: Attempt): str = {
    val newSeed = wanted.call.op == "seed" or wanted.call.op == "alternate"
    val wireCheck = wanted.requests == seen.requests
    val nested = if (wanted.inner == "") List() else List("ok", "", "ok", s.ids.get(wanted.inner))
    val metadata = not(Set("all", "meta").contains(wanted.check)) or all {
      seen.table == (if (s.exists) "1" else "missing"),
      exactRows(seen.heads, s.heads.keys().map(ref => s.heads.get(ref))),
      exactRows(seen.receipts, s.receipts.keys().map(id => s.receipts.get(id))),
    }
    val blobs = not(Set("all", "blobs").contains(wanted.check)) or
      exactRows(seen.blobs, s.staged.map(sha => List(sha, sha)))
    if (seen.op != wanted.call.op or seen.args != wanted.call.args) "wrong_request"
    else if (seen.sample.length() != (if (newSeed) 2 else 0)) "bad_fixture"
    else if (wanted.call.op == "alternate" and (s.ids.get(wanted.call.args[0]) != s.ids.get(wanted.call.args[1]) or
        s.digests.get(wanted.call.args[0]) == s.digests.get(wanted.call.args[1]))) "not_alternate"
    else if (seen.result != List(wanted.status, s.ids.get(wanted.result)) or seen.nested != nested) "wrong_result"
    else if (seen.rows != lineage(s, wanted.lineage)) "wrong_lineage"
    else if (seen.source != wanted.source or seen.destination != wanted.destination) "wrong_local_state"
    else if (not(wireCheck)) "wrong_requests"
    else if (not(metadata) or seen.metadataChanged != wanted.metadataChanged) "wrong_metadata"
    else if (not(blobs)) "wrong_blobs"
    else wanted.label
  }

  pure def historyVerdicts(observed: Observation): List[str] = {
    if (not(h::scenarios.indices().contains(observed.scenario))) List("missing_history")
    else {
      val expected = h::scenarios[observed.scenario]
      if (observed.attempts.length() != expected.length()) List("wrong_step_count")
      else range(0, expected.length()).foldl(blank, (state, i) => {
        val wanted = expected[i]
        val seen = observed.attempts[i]
        val s = expectedState(input(state, wanted, seen), wanted)
        { ...s, verdicts: s.verdicts.append(check(s, wanted, seen)) }
      }).verdicts
    }
  }
  pure val required = Set("empty_prefix", "not_fast_forward", "wrong_source", "ambiguous_commit", "historical_receipt",
    "historical_retry", "sender_retired", "stale_tracking", "fetch_second_parent_closure", "independent_tracking",
    "local_head_unchanged", "local_head_not_created", "alternate_verified", "same_tip_plain", "same_tip_receipt",
    "same_root_other_bytes", "stale_remote_guard", "intent_digest_mismatch", "intent_root_mismatch", "truncated_candidate",
    "disjoint_conflict_and_absent_in_flight", "loser_not_recorded", "explicit_retry_preserves_winner", "same_ref_conflict",
    "exact_match_wins_race", "global_id_collision", "lookup_collision", "unpublished_staged_orphan", "definite_409",
    "missing_bundle", "wrong_digest", "truncated_download", "wrong_bundle_root", "native_bundle_corrupt", "duplicate_metadata",
    "metadata_capacity_check", "forbidden_not_absent", "generic_404_not_absent", "missing_bucket_not_absent",
    "damaged_fetch", "corrupt_head_cannot_be_repaired_by_push", "receipt_without_bundle", "damaged_receipt", "lost_upload")
  pure def verdictAccepted(verdict: str): bool = verdict == "ok" or required.contains(verdict)
  pure def coveragePass(evidence: List[Observation], verdicts: List[List[str]]): bool = all {
    evidence.length() == h::scenarios.length(),
    evidence.indices().forall(i => evidence[i].scenario == i),
    required.subseteq(verdicts.indices().fold(Set(), (acc, i) => acc.union(verdicts[i].indices().map(j => verdicts[i][j])))),
  }

  pure val aa = "11111111111111111111111111111111"
  pure val dd = "2222222222222222222222222222222222222222222222222222222222222222"
  pure val expected = h::receive("main", "A", "absent", "new", "plain")
  pure val example = expectedState(remember(blank, "A", List(aa, dd)), expected)
  pure val seen: Attempt = { op: "receive", args: expected.call.args, result: List("ok", aa), nested: List(),
    rows: List(), sample: List(), source: "same", destination: "same", metadataChanged: true, table: "1",
    heads: List(example.heads.get("main")), receipts: List(example.receipts.get("new")),
    blobs: List(List(dd, dd)), requests: expected.requests }
  pure val controlsPass = all {
    check(example, expected, seen) == "ok",
    check(example, expected, { ...seen, receipts: List() }) == "wrong_metadata",
    check(example, expected, { ...seen, blobs: List() }) == "wrong_blobs",
    check(example, expected, { ...seen, requests: seen.requests.append("meta_put_match") }) == "wrong_requests",
    check(example, expected, { ...seen, destination: "changed" }) == "wrong_local_state",
  }
}
