// M6 sequential design supplement. One sealed push, target A, selected ID 2,
// original tracking absence, one rival definition/tracking change, one restart,
// one explicit recovery. Each action is a distinct protocol/local boundary.
// A clean authoritative receipt/close is abstracted, never inferred from a lost
// reply. Native atomicity, honest endpoint, trusted state, OS durability and
// value-based identity are assumptions. No crash durability/codec/ABA/liveness proof.
module porcelain_sync_lifecycle_design {
  var phase: str
  var definition: int
  var tracking: int
  var stateExists: bool
  var attempted: bool
  var ackDisk: bool
  var ackMemory: bool
  var remotePublished: bool
  var uncertain: bool
  var restarted: bool
  var recovered: bool
  var rivalChanged: bool
  var publishedLocal: bool
  var localSnapshotDefinition: int
  var localSnapshotTracking: int
  var usedGuard: int
  var usedTarget: int
  var badCleanupSeen: bool
  var badLookupSeen: bool
  action init = all { phase' = "prepared", definition' = 1, tracking' = 0,
    stateExists' = true, attempted' = false, ackDisk' = false, ackMemory' = false,
    remotePublished' = false, uncertain' = false, restarted' = false, recovered' = false,
    rivalChanged' = false, publishedLocal' = false, localSnapshotDefinition' = 1,
    localSnapshotTracking' = 0, usedGuard' = 0, usedTarget' = 1,
    badCleanupSeen' = false, badLookupSeen' = false }
  action change(nextPhase: str, nextDefinition: int, nextTracking: int,
                nextState: bool, nextAttempt: bool, diskAck: bool, memoryAck: bool,
                remoteDone: bool, unknown: bool, didRestart: bool, didRecover: bool,
                rival: bool, localDone: bool, snapshotDef: int, snapshotTip: int,
                guard: int, target: int, badCleanup: bool, badLookup: bool): bool = all {
    phase' = nextPhase, definition' = nextDefinition, tracking' = nextTracking,
    stateExists' = nextState, attempted' = nextAttempt, ackDisk' = diskAck,
    ackMemory' = memoryAck, remotePublished' = remoteDone, uncertain' = unknown,
    restarted' = didRestart, recovered' = didRecover, rivalChanged' = rival,
    publishedLocal' = localDone, localSnapshotDefinition' = snapshotDef,
    localSnapshotTracking' = snapshotTip, usedGuard' = guard, usedTarget' = target,
    badCleanupSeen' = badCleanup, badLookupSeen' = badLookup }
  action transition(p: str, st: bool, attempt: bool, disk: bool, mem: bool,
                    done: bool, unknown: bool, restart: bool, recovery: bool): bool =
    change(p, definition, tracking, st, attempt, disk, mem, done, unknown,
      restart, recovery, rivalChanged, publishedLocal, localSnapshotDefinition,
      localSnapshotTracking, usedGuard, usedTarget, badCleanupSeen, badLookupSeen)
  action beginAttempt = all { phase == "prepared",
    transition("io", stateExists, true, ackDisk, ackMemory, remotePublished, false, restarted, recovered) }
  action cleanClose = all { phase == "io",
    transition("ack", stateExists, attempted, ackDisk, true, true, false, restarted, recovered) }
  action loseReply = {
    nondet didCommit = Set(false, true).oneOf()
    all { phase == "io", transition("unknown", stateExists, attempted, ackDisk, false,
      didCommit, true, restarted, recovered) }
  }
  action saveAck = all { phase == "ack",
    transition("local", stateExists, attempted, true, ackMemory, remotePublished, false, restarted, recovered) }
  action rivalWrite = {
    nondet rivalDefinition = Set(0, 1, 2).oneOf()
    nondet tip = Set(0, 1, 2).oneOf()
    all { not(rivalChanged), phase != "finished",
      change(phase, rivalDefinition, tip, stateExists, attempted, ackDisk, ackMemory,
        remotePublished, uncertain, restarted, recovered, true, publishedLocal,
        localSnapshotDefinition, localSnapshotTracking, usedGuard, usedTarget,
        badCleanupSeen, badLookupSeen) }
  }
  action localCAS(lostGuard: bool, lostDefinition: bool): bool = {
    val allowed = (definition == 1 or lostDefinition) and (tracking == 0 or lostGuard)
    all { phase == "local", ackMemory,
      change(if (allowed) "success" else "local-failed", definition,
        if (allowed) 2 else tracking, stateExists, attempted, ackDisk, ackMemory,
        remotePublished, uncertain, restarted, recovered, rivalChanged, allowed,
        definition, tracking, if (lostGuard) tracking else 0, 1,
        badCleanupSeen, badLookupSeen) }
  }
  action cleanup(unsafe: bool): bool = all {
    Set("success", "local-failed", "unknown").contains(phase),
    change("finished", definition, tracking, if (phase == "success" or unsafe) false else stateExists,
      attempted, ackDisk, ackMemory, remotePublished, uncertain, restarted, recovered,
      rivalChanged, publishedLocal, localSnapshotDefinition, localSnapshotTracking,
      usedGuard, usedTarget, (badCleanupSeen or unsafe and phase != "success"), badLookupSeen) }
  action offlineLoad(dropAttempt: bool, dropAck: bool): bool = all {
    Set("unknown", "local-failed", "ack", "local").contains(phase), not(restarted), stateExists,
    transition("loaded", stateExists, if (dropAttempt) false else attempted,
      ackDisk, if (dropAck) false else ackDisk, remotePublished, uncertain, true, recovered) }
  action lookup(publish: bool): bool = all {
    phase == "loaded", remotePublished,
    change("looked-up", definition, if (publish) 2 else tracking, stateExists,
      attempted, ackDisk, true, remotePublished, false, restarted, recovered,
      rivalChanged, publishedLocal, localSnapshotDefinition, localSnapshotTracking,
      usedGuard, usedTarget, badCleanupSeen, (badLookupSeen or publish)) }
  action explicitResume(refresh: bool): bool = all {
    Set("loaded", "looked-up").contains(phase), not(recovered),
    change(if (definition != 1) "resume-rejected" else "io", definition, tracking,
      stateExists, attempted, ackDisk, ackMemory, remotePublished, uncertain,
      restarted, true, rivalChanged, publishedLocal, localSnapshotDefinition,
      localSnapshotTracking, if (refresh) tracking else 0,
      if (refresh) definition else 1, badCleanupSeen, badLookupSeen) }
  action rejectLocalPrecheck = all { phase == "resume-rejected",
    // Prior attempted/unknown state is retained even though THIS retry did no IO.
    transition("finished", stateExists, attempted, ackDisk, ackMemory,
      remotePublished, uncertain, restarted, recovered) }
  action step = any { beginAttempt, cleanClose, loseReply, saveAck, rivalWrite,
    localCAS(false, false), cleanup(false), offlineLoad(false, false),
    lookup(false), explicitResume(false), rejectLocalPrecheck }
  action badEarlyPublication = any { step, all { phase == "unknown",
    change("local", definition, tracking, stateExists, attempted, ackDisk, true,
      remotePublished, uncertain, restarted, recovered, rivalChanged, publishedLocal,
      localSnapshotDefinition, localSnapshotTracking, usedGuard, usedTarget,
      badCleanupSeen, badLookupSeen) } }
  action badLostGuard = any { step, localCAS(true, false) }
  action badLostDefinition = any { step, localCAS(false, true) }
  action badCleanup = any { step, cleanup(true) }
  action badForgetAttempt = any { step, offlineLoad(true, false) }
  action badForgetAck = any { step, offlineLoad(false, true) }
  action badLookupPublication = any { step, lookup(true) }
  action badResumeRefresh = any { step, explicitResume(true) }
  val safety = all {
    not(ackMemory) or (remotePublished and not(uncertain)),
    not(publishedLocal) or (ackMemory and localSnapshotDefinition == 1 and localSnapshotTracking == 0),
    not(restarted) or attempted,
    not(ackDisk) or phase != "loaded" or ackMemory,
    usedGuard == 0, usedTarget == 1,
    not(badCleanupSeen), not(badLookupSeen),
    not(uncertain) or stateExists }
}
