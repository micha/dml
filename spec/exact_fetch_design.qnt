// Exact fetch by named head over a filesystem path or an authenticated SSH
// session. Two intact commits and an absent source are enough to model source
// movement. One caller reads the tip, captures one source snapshot, then
// receives locally. Competing writers can change either ref between steps.
// Core bundle validation and transactional tracking receive are assumptions;
// transport errors are abstract and no progress or fairness is assumed.
module exact_fetch_design {
  pure val absent = 0
  pure val first = 1
  pure val other = 2
  pure val tips = Set(absent, first, other)
  pure val privateHead = 3
  type State = { phase: str, source: int, tracking: int, head: int,
    selected: int, expected: int, captured: int, beforeReceive: int,
    complete: bool, result: str }
  var state: State

  action init = state' = { phase: "idle", source: first, tracking: absent,
    head: privateHead, selected: absent, expected: absent, captured: absent,
    beforeReceive: absent, complete: false, result: "pending" }
  action selectTip = all {
    state.phase == "idle",
    state.source != absent,
    state' = { ...state, phase: "selected", selected: state.source, expected: state.tracking }
  }
  action capture = all {
    state.phase == "selected",
    state' = { ...state, phase: "captured", captured: state.source }
  }
  action receive(complete: bool): bool = {
    val result = if (not(complete)) "transport-error"
      else if (state.captured == absent) "missing-source"
      else if (state.captured != state.selected) "stale-source"
      else if (state.tracking != state.expected) "stale-destination"
      else "accepted"
    all {
      state.phase == "captured",
      state' = { ...state, phase: "done", complete: complete, result: result,
        beforeReceive: state.tracking, tracking: if (result == "accepted") state.captured else state.tracking }
    }
  }
  action step = any {
    selectTip,
    capture,
    nondet complete = Set(true, false).oneOf()
    receive(complete),
    nondet tip = tips.oneOf()
    all { state.phase != "done", state' = { ...state, source: tip } },
    nondet tip = tips.oneOf()
    all { state.phase != "done", state' = { ...state, tracking: tip } },
    state' = state,
  }

  val done = state.phase == "done"
  val guarded = state.beforeReceive == state.expected
  invariant exactSourceAndDestination = not(done) or (state.result == "accepted") == all {
    state.complete, state.captured == state.selected, state.selected != absent, guarded
  }
  invariant onlyTrackingOnSuccess = state.head == privateHead and (not(done) or
    state.tracking == (if (state.result == "accepted") state.selected else state.beforeReceive))

  observation staleSourceBeforeCapture = state.result == "stale-source" and guarded
  observation sourceMovesAfterCapture = state.result == "accepted" and state.source != state.selected
  observation staleDestination = state.result == "stale-destination"
  observation missingSource = state.result == "missing-source" and guarded
  observation incompleteReply = state.result == "transport-error" and state.captured == state.selected and guarded
}
