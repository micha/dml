// Application replay only: process CLI, durable staging/resume, tracking-only
// fetch, explicit offline apply, and historical receipt lookup. Core typed
// closure and rollback are checked separately by file_transfer_rules.
module full_sync_rules {
  type Attempt = { label: str, code: int, output: str, status: str, changed: bool, snapshotReview: str,
    remoteMain: str, remoteOther: str, review: str, nextReview: str, localMain: str, localOther: str,
    tracking: str, pieces: int, nextPieces: int, sharedPieces: int, reusedNext: int }
  type Observation = { attempts: List[Attempt] }
  pure val labels = List("prepare", "paused", "resumed", "next-prepare", "next-paused", "next-resumed", "fetch", "inspect", "stale-apply",
    "apply", "historical-lookup", "historical-resume", "changed-intent")
  pure def verdict(a: Attempt): str = {
    val invariantRefs = a.remoteMain == "base" and a.remoteOther == "base" and a.localOther == "base"
    val afterFetch = Set("fetch", "inspect", "stale-apply", "apply", "historical-lookup", "historical-resume", "changed-intent").contains(a.label)
    val afterApply = Set("apply", "historical-lookup", "historical-resume", "changed-intent").contains(a.label)
    val historical = Set("historical-lookup", "historical-resume", "changed-intent").contains(a.label)
    val expectedReview = if (Set("prepare", "paused").contains(a.label)) "not_found"
      else if (historical) "base" else "merge"
    val nextStarted = Set("next-resumed", "fetch", "inspect", "stale-apply", "apply").contains(a.label)
    val beforeNext = Set("prepare", "paused", "resumed", "next-prepare").contains(a.label)
    val reject = Set("paused", "next-paused", "stale-apply", "changed-intent").contains(a.label)
    val expectedStatus = if (Set("paused", "next-paused").contains(a.label)) "paused"
      else if (reject) "invalid_state" else ""
    val expectedOutput = if (reject) "" else if (a.label == "inspect")
      "tracking merge|head base|parent side|parent base"
      else if (Set("next-prepare", "next-resumed").contains(a.label)) "next" else "merge"
    val changed = Set("resumed", "next-resumed", "fetch", "apply").contains(a.label)
    if (not(invariantRefs)) "unrelated-ref"
    else if (a.snapshotReview != (if (a.label == "resumed") "not_found" else "unobserved")) "snapshot-isolation"
    else if (a.review != expectedReview or a.nextReview != (if (nextStarted) "next" else "not_found")) "early-or-wrong-publication"
    else if (a.localMain != (if (afterApply) "merge" else "base")) "head-isolation"
    else if (a.tracking != (if (afterFetch) "merge" else "not_found")) "tracking"
    else if (a.code != (if (reject) 1 else 0) or a.status != expectedStatus) "outcome"
    else if (a.output != expectedOutput) "output"
    else if (a.changed != changed) "atomicity"
    else if (a.pieces != (if (a.label == "prepare") 0 else if (a.label == "paused") 2 else 15)) "piece-resume"
    else if (a.nextPieces != (if (beforeNext) 0 else if (a.label == "next-paused") 2 else 16)) "stream-namespace"
    else if (a.sharedPieces != (if (beforeNext) 0 else if (a.label == "next-paused") 2 else 15)) "cross-snapshot-skip"
    else if (a.reusedNext != (if (a.label == "next-resumed") 2 else 0)) "same-stream-retransmitted"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != labels.length()) List("missing-history")
    else range(0, labels.length()).foldl(List(), (out, i) =>
      out.append(if (o.attempts[i].label != labels[i]) "wrong-request" else verdict(o.attempts[i])))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == labels.length()
  pure val controlsPass = {
    val bad: Attempt = { label: "paused", code: 1, output: "", status: "paused", changed: false, snapshotReview: "unobserved",
      remoteMain: "base", remoteOther: "base", review: "merge", nextReview: "not_found", localMain: "base",
      localOther: "base", tracking: "not_found", pieces: 2, nextPieces: 0, sharedPieces: 0, reusedNext: 0 }
    not(verdictAccepted(verdict(bad))) and
      not(verdictAccepted(verdict({ ...bad, review: "not_found", localMain: "merge" }))) and
      not(verdictAccepted(verdict({ ...bad, label: "next-paused", pieces: 15, nextPieces: 2, sharedPieces: 0 })))
  }
}
