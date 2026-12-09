// MODEL FIRST: three finite semantic checkpoints, two idle ticks per watchdog,
// one checker, one possible descendant, three independent tests on two shards.
// Checkpoints represent completed/validated work, NEVER timer heartbeats. Each
// reset consumes one finite checkpoint. The separate session, worker, Meson and
// hosted-job deadlines are unchanged and abstracted here. Direct-child exit,
// reaping, HANDLE-reference release and delayed kernel accounting are separate;
// accounting settles only AFTER reference release; only a LIVE descendant
// is a leak. Permission denial is ignorable only after independent proof of
// no live root/descendant. Bounded cleanup failure is terminal, never success.
// Scheduler steps eventually execute. No real-time clock or Win32 API proof.
// Shards use an audited disjoint partition, not omitted/retried tests. Each test
// owns its own temporary state; dependencies are immutable built inputs.
module ci_reliability_design {
  type State = { phase: str, idle: int, progress: int, descendant: bool,
    spawned: bool, killed: bool, reaped: bool, closed: bool, result: str,
    timedOut: bool, shard: int, executed: Set[int], rootExited: bool,
    permissionDenied: bool, accountingSettled: bool, refsReleased: bool, liveAtExit: bool }
  pure val inventory = Set(0, 1, 2)
  pure def shardTests(shard: int): Set[int] =
    if (shard == 0) Set(0, 2) else Set(1)
  var s: State
  action init = all {
    nondet shard = Set(0, 1).oneOf()
    nondet permission = Set(false, true).oneOf()
    s' = { phase: "running", idle: 0, progress: 0, descendant: false,
      spawned: false, killed: false, reaped: false, closed: false,
      result: "pending", timedOut: false, shard: shard, executed: Set(),
      rootExited: false, permissionDenied: permission, accountingSettled: false,
      refsReleased: false, liveAtExit: false }
  }
  action checkpoint = all {
    s.phase == "running", s.idle < 2, s.progress < 3,
    s' = { ...s, idle: 0, progress: s.progress + 1 }
  }
  action tick = all {
    s.phase == "running",
    s' = if (s.idle == 1) { ...s, idle: 2, phase: "cleaning",
      timedOut: true, result: "timeout" } else { ...s, idle: s.idle + 1 }
  }
  action spawn = all {
    s.phase == "running", not(s.spawned),
    s' = { ...s, descendant: true, spawned: true }
  }
  action exit = all {
    s.phase == "running",
    s' = { ...s, phase: "cleaning", rootExited: true, liveAtExit: s.descendant,
      result: if (s.descendant) "descendant-leak"
        else if (s.executed == shardTests(s.shard)) "completed" else "failed" }
  }
  action kill = all {
    s.phase == "cleaning", not(s.killed),
    not(s.permissionDenied) or (s.rootExited and not(s.descendant)),
    s' = { ...s, killed: true, descendant: false, rootExited: true }
  }
  action reap = all {
    s.phase == "cleaning", s.killed, not(s.reaped),
    s' = { ...s, reaped: true }
  }
  action releaseRefs = all {
    s.phase == "cleaning", s.rootExited, s.reaped, not(s.refsReleased),
    s' = { ...s, refsReleased: true }
  }
  action settleAccounting = all {
    s.phase == "cleaning", s.rootExited, not(s.descendant), s.refsReleased,
    not(s.accountingSettled),
    s' = { ...s, accountingSettled: true }
  }
  action close = all {
    s.phase == "cleaning", s.reaped, s.accountingSettled,
    s' = { ...s, closed: true, phase: "done" }
  }
  action cleanupFailure = all {
    s.phase == "cleaning",
    s' = { ...s, phase: "done", result: "cleanup-failed", closed: true }
  }
  action execute = all {
    s.phase == "running",
    nondet test = shardTests(s.shard).exclude(s.executed).oneOf()
    s' = { ...s, executed: s.executed.union(Set(test)) }
  }
  action step = any {
    checkpoint, tick, spawn, exit, kill, reap, releaseRefs, settleAccounting,
    close, cleanupFailure, execute,
    all { s.phase == "done", s' = s }
  }
  val exactPartition = shardTests(0).union(shardTests(1)) == inventory and
    shardTests(0).intersect(shardTests(1)) == Set()
  val noLostOrExtraTest = s.executed.subseteq(shardTests(s.shard)) and
    (s.result != "completed" or s.executed == shardTests(s.shard))
  val boundedResets = s.progress <= 3 and s.idle <= 2
  val noFalseSuccess = not(s.timedOut) or Set("timeout", "cleanup-failed").contains(s.result)
  val released = s.phase != "done" or s.result == "cleanup-failed" or
    (s.killed and s.reaped and s.closed and not(s.descendant) and s.rootExited and
      s.accountingSettled and s.refsReleased)
  val noFalseOrphan = s.result != "descendant-leak" or s.liveAtExit
  val safety = exactPartition and noLostOrExtraTest and boundedResets and
    noFalseSuccess and released and noFalseOrphan
  temporal terminates = step.weakFair(s).implies(eventually(s.phase == "done"))
  val slowButProgressing = s.progress == 3 and s.idle == 1
  val watchdogReaps = s.phase == "done" and s.result == "timeout"
  val descendantRejected = s.phase == "done" and s.result == "descendant-leak"
  action badUnlimitedHeartbeat = s' = { ...s, progress: 4 }
  action badOrphanSuccess = s' = { ...s, phase: "done", result: "completed",
    descendant: true, killed: false, reaped: true, closed: true }
  action badTimeoutSuccess = s' = { ...s, timedOut: true, result: "completed" }
  action badShardOverlap = s' = { ...s, shard: 1, executed: Set(0) }
  action badMissingTest = s' = { ...s, result: "completed", executed: Set() }
  action badStaleAccounting = s' = { ...s, rootExited: true, accountingSettled: false,
    descendant: false, liveAtExit: false, result: "descendant-leak" }
  action badPermissionBypass = s' = { ...s, permissionDenied: true,
    phase: "done", result: "failed", descendant: true, reaped: true,
    closed: true, killed: true, rootExited: true, accountingSettled: true }
  action badHoldingReferences = s' = { ...s, phase: "done", result: "failed",
    killed: true, reaped: true, closed: true, rootExited: true, descendant: false,
    accountingSettled: true, refsReleased: false }
}
