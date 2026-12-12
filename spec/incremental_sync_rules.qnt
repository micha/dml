// Application-only observations: native inventory, actual transfer-body counts,
// complete changed snapshots, process restart, offline apply and receipts.
module incremental_sync_rules {
  type Attempt = { label: str, code: int, output: str, status: str, changed: bool,
    remoteMain: str, remoteOther: str, review: str, nextReview: str,
    localMain: str, tracking: str, nextTracking: str,
    sentPieces: int, receivedPieces: int, sentBytes: int, receivedBytes: int,
    fetchPieces: int, nextFetchPieces: int }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("prepare", "paused", "resumed", "next-prepare", "next-paused", "next-resumed",
    "fetch", "next-fetch", "same-prepare", "same-tip", "stale-prepare", "stale-push", "inspect", "apply",
    "historical-lookup", "historical-retry", "changed-intent")
  pure def verdict(a: Attempt, i: int): str = {
    val reject = Set("paused", "next-paused", "stale-push", "changed-intent").contains(a.label)
    val historical = i >= 14
    val expectedReview = if (i < 2) "not_found" else if (historical) "base" else "merge"
    val nextReview = if (i < 5 or historical) "not_found" else "next2"
    val output = if (reject) "" else if (a.label == "inspect")
      "tracking merge|head base|parent side|parent base"
      else if (Set("next-prepare", "next-resumed", "next-fetch").contains(a.label)) "next2" else "merge"
    val sent = if (a.label == "paused") 2 else if (a.label == "resumed") 8
      else if (Set("next-paused", "next-resumed").contains(a.label)) 1 else 0
    val received = if (a.label == "fetch") 10 else if (a.label == "next-fetch") 2 else 0
    val changed = Set("resumed", "next-resumed", "fetch", "next-fetch", "same-tip", "apply").contains(a.label)
    if (a.label != labels[i]) "wrong-request"
    else if (a.code != (if (reject) 1 else 0)) "code"
    else if (a.status != (if (Set("paused", "next-paused").contains(a.label)) "paused"
      else if (a.label == "changed-intent") "integrity_error"
      else if (reject) "invalid_state" else "")) "status"
    else if (a.output != output) "output"
    else if (a.changed != changed) "atomicity"
    else if (a.remoteMain != "base" or a.remoteOther != "base") "unrelated-ref"
    else if (a.review != expectedReview or a.nextReview != nextReview) "early-or-wrong-publication"
    else if (a.localMain != (if (i >= 13) "merge" else "base")) "fetch-moved-head"
    else if (a.tracking != (if (i >= 6) "merge" else "not_found") or
      a.nextTracking != (if (i >= 7) "next2" else "not_found")) "tracking"
    else if (a.sentPieces != sent or a.receivedPieces != received) "native-reuse-payload-count"
    else if ((sent == 0 and a.sentBytes != 0) or (sent > 0 and a.sentBytes <= 0)) "sent-body"
    else if (Set("next-paused", "next-resumed").contains(a.label) and a.sentBytes != 80) "shared-push-body"
    else if (a.receivedBytes != (if (a.label == "fetch") 712 else if (a.label == "next-fetch") 160 else 0)) "shared-fetch-body"
    else if (a.nextFetchPieces != (if (i >= 7) 17 else 0)) "complete-next-capture"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != labels.length()) List("missing-history")
    else if (o.attempts[1].sentBytes + o.attempts[2].sentBytes != 712) List("initial-missing-body")
    else range(0, labels.length()).foldl(List(), (out, i) => out.append(verdict(o.attempts[i], i)))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == labels.length()
  pure val controlsPass = {
    val a: Attempt = { label: "next-fetch", code: 0, output: "next2", status: "", changed: true,
      remoteMain: "base", remoteOther: "base", review: "merge", nextReview: "next2", localMain: "base",
      tracking: "merge", nextTracking: "next2", sentPieces: 0, receivedPieces: 2, sentBytes: 0,
      receivedBytes: 160, fetchPieces: 0, nextFetchPieces: 17 }
    verdict(a, 7) == "pass" and
      verdict({ ...a, receivedPieces: 17, receivedBytes: 1212 }, 7) != "pass" and
      verdict({ ...a, localMain: "next2" }, 7) != "pass" and
      verdict({ ...a, nextFetchPieces: 2 }, 7) != "pass"
  }
}
