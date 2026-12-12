// Finite refinement of atomic_multi_ref_design's local ACK contract.
// Two distinct typed rows, one definition, one caller-owned serialized writer.
// Booleans abstract complete operand/shape/guard/target validation; faults cover
// each of the two row writes, the definition write and commit. No transport,
// crash recovery, ABA/generation detection, codec or unbounded-array proof.
module guarded_refs_design {
  type State = { phase: int, args: bool, shape: bool, definition: bool,
    firstGuard: bool, lastGuard: bool, targets: bool, fault: int,
    pending: List[int], visible: List[int], status: str }
  var s: State
  pure val before = List(1, 2, 1)
  pure val after = List(2, 1, 2)
  pure def expected(x: State): str = if (not(x.args)) "invalid_argument"
    else if (not(x.shape)) "integrity_error"
    else if (not(x.definition and x.firstGuard and x.lastGuard)) "invalid_state"
    else if (not(x.targets)) "not_found"
    else if (x.fault > 0) "storage_error" else "ok"
  action init = {
    nondet args = Set(false, true).oneOf()
    nondet shape = Set(false, true).oneOf()
    nondet definition = Set(false, true).oneOf()
    nondet firstGuard = Set(false, true).oneOf()
    nondet lastGuard = Set(false, true).oneOf()
    nondet targets = Set(false, true).oneOf()
    nondet fault = Set(0, 1, 2, 3, 4).oneOf()
    s' = { phase: 0, args: args, shape: shape, definition: definition,
      firstGuard: firstGuard, lastGuard: lastGuard, targets: targets, fault: fault,
      pending: before, visible: before, status: "pending" }
  }
  action reject(code: str): bool = s' = { ...s, phase: 9, pending: before, status: code }
  action advanceStage = s' = { ...s, phase: s.phase + 1 }
  action step = any {
    all { s.phase == 0, if (s.args) advanceStage else reject("invalid_argument") },
    all { s.phase == 1, if (s.shape) advanceStage else reject("integrity_error") },
    all { s.phase == 2, if (s.definition and s.firstGuard and s.lastGuard) advanceStage else reject("invalid_state") },
    all { s.phase == 3, if (s.targets) advanceStage else reject("not_found") },
    all { s.phase == 4, if (s.fault == 1) reject("storage_error") else
      s' = { ...s, phase: 5, pending: s.pending.replaceAt(0, 2) } },
    all { s.phase == 5, if (s.fault == 2) reject("storage_error") else
      s' = { ...s, phase: 6, pending: s.pending.replaceAt(1, 1) } },
    all { s.phase == 6, if (s.fault == 3) reject("storage_error") else
      s' = { ...s, phase: 7, pending: s.pending.replaceAt(2, 2) } },
    all { s.phase == 7, if (s.fault == 4) reject("storage_error") else
      s' = { ...s, phase: 9, visible: s.pending, status: "ok" } },
    all { s.phase == 9, s' = s }
  }
  val atomicVisibility = s.visible == before or s.visible == after
  val callerCommitOnly = s.phase != 9 implies s.visible == before
  val precedence = s.phase == 9 implies s.status == expected(s)
  val rollback = (s.phase == 9 and s.status != "ok") implies (s.visible == before and s.pending == before)
  val completeSuccess = s.status == "ok" implies s.visible == after
  val safety = atomicVisibility and callerCommitOnly and precedence and rollback and completeSuccess
}
