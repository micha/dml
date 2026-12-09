// M6 finite preimplementation ordering design. One named definition (absent/A/B),
// one selected typed ref and the opposite-kind sentinel, absent/two commit IDs,
// one original sealed guard, and one rival writer between IO and local publication.
// Each transition is a complete bounded trace: validate/load -> original-target IO
// -> clean close/ACK -> atomic definition+tracking CAS -> state cleanup. Resume
// uses only the sealed intent; lookup is metadata-only and never publishes locally.
// Native closure/codec correctness, endpoint honesty, OS durability, authentication,
// thread ownership, ABA, unbounded concurrency and liveness are abstract assumptions.
module porcelain_sync_design {
  type Local = { tracking: int, opposite: int, heads: int, tags: int, objects: int }
  pure val initial: Local = { tracking: 0, opposite: 7, heads: 8, tags: 9, objects: 0 }
  var checked: bool
  var actual: Local
  var expected: Local
  var kept: bool
  var expectedKept: bool
  var usedTarget: int
  var usedGuard: int
  var targetPin: int
  var originalGuard: int
  var remoteAck: bool
  var expectedAck: bool
  action init = all { checked' = false, actual' = initial, expected' = initial,
    kept' = true, expectedKept' = true, usedTarget' = 1, usedGuard' = 0,
    targetPin' = 1, originalGuard' = 0, remoteAck' = false, expectedAck' = false }
  action trace(earlyAck: bool, blindCAS: bool, refreshTarget: bool, partial: bool,
               discard: bool, refreshResume: bool, publishLookup: bool,
               suppressCAS: bool): bool = {
    nondet op = Set("push", "fetch", "resume", "lookup").oneOf()
    nondet guard = Set(0, 1, 2).oneOf()
    nondet tracking = Set(0, 1, 2).oneOf()
    nondet definition = Set(0, 1, 2).oneOf()
    nondet selected = Set(1, 2).oneOf()
    nondet outcome = Set("clean", "unknown", "paused", "premutation").oneOf()
    nondet owned = Set(false, true).oneOf()
    nondet validSeal = Set(false, true).oneOf()
    nondet commitFault = Set(false, true).oneOf()
    val before = { ...initial, tracking: tracking }
    val recovering = op == "resume"
    val inspecting = op == "lookup"
    val fetching = op == "fetch"
    // A successful historical receipt is as authoritative as a fresh clean ACK,
    // but is not a current remote tip or permission to refresh any local guard.
    val confirmed = validSeal and outcome == "clean"
    val acknowledged = confirmed and not(fetching)
    val pinned = definition == 1
    val matches = tracking == guard
    val accepted = confirmed and not(inspecting) and pinned and matches and not(commitFault)
    val after = { ...before, tracking: selected, objects: if (fetching) selected else 0 }
    val expectedLocal = if (accepted) after else before
    val adoptedGuard = if (refreshResume and recovering) tracking else guard
    val claimAck = validSeal and (outcome == "clean" or earlyAck and outcome == "unknown")
    val actualMatch = blindCAS or tracking == adoptedGuard
    val actualPin = refreshTarget or pinned
    val actualPublish = claimAck and (not(inspecting) or publishLookup) and actualPin and
      (actualMatch or suppressCAS) and not(commitFault)
    val actualLocal = if (actualPublish) after else if (partial and fetching and confirmed and
      actualPin and actualMatch and commitFault) { ...before, objects: selected } else before
    val definiteSuccess = accepted or inspecting and confirmed
    val definitePremutation = not(validSeal) or outcome == "premutation"
    val retain = not(owned and (definiteSuccess or definitePremutation))
    all { not(checked), checked' = true, actual' = actualLocal, expected' = expectedLocal,
      kept' = if (discard and owned) false else retain, expectedKept' = retain,
      usedTarget' = if (refreshTarget) definition else 1, targetPin' = 1,
      usedGuard' = adoptedGuard, originalGuard' = guard,
      remoteAck' = (claimAck and not(fetching)), expectedAck' = acknowledged }
  }
  action step = trace(false, false, false, false, false, false, false, false)
  action badEarlyTracking = trace(true, false, false, false, false, false, false, false)
  action badLostGuard = trace(false, true, false, false, false, false, false, false)
  action badDefinitionRefresh = trace(false, false, true, false, false, false, false, false)
  action badPartialImport = trace(false, false, false, true, false, false, false, false)
  action badStateCleanup = trace(false, false, false, false, true, false, false, false)
  action badResumeRefresh = trace(false, false, false, false, false, true, false, false)
  action badLookupPublication = trace(false, false, false, false, false, false, true, false)
  action badSuppressCAS = trace(false, false, false, false, false, false, false, true)
  val safety = not(checked) or (actual == expected and kept == expectedKept and
    usedTarget == targetPin and usedGuard == originalGuard and remoteAck == expectedAck)
}
