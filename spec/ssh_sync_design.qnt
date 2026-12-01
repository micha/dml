// Network-specific supplement to remote_push_fetch_design: one push, one
// later readback, and at most one independent writer. The source tip is fixed
// and commits are represented by their closures. The authenticated channel
// may fail in either direction but does not forge a response; invalid input
// and malformed or incomplete replies are modeled as categories, not bytes.
module ssh_sync_design {
  pure val base = 1
  pure val candidate = 2
  pure val later = 3
  pure val initial = { tip: base, objects: Set(base, 10), unrelated: 4 }
  pure def advancingObjects(tip: int): Set[int] =
    if (tip == candidate) Set(base, 10, candidate, 20) else Set(base, 10, candidate, 20, later, 30)

  type Repo = { tip: int, objects: Set[int], unrelated: int }
  type State = { phase: str, framing: str, reply: str, published: bool,
    externalTip: int, repo: Repo, before: Repo, outcome: str, observed: int }
  var state: State

  action init = state' = { phase: "idle", framing: "", reply: "", published: false,
    externalTip: 0, repo: initial, before: initial, outcome: "pending", observed: 0 }
  action submit = all {
    state.phase == "idle",
    state' = { ...state, phase: "sending" }
  }
  action finishRequest(framing: str): bool = all {
    state.phase == "sending",
    state' = { ...state, phase: "request-eof", framing: framing }
  }
  action decide = {
    val before = state.repo
    val publish = state.framing == "complete" and before.tip == base
    all {
      state.phase == "request-eof",
      state' = { ...state, phase: "replying", published: publish, before: before,
        reply: if (publish) "accepted" else "rejected",
        repo: if (publish) { ...before, tip: candidate, objects: advancingObjects(candidate) } else before }
    }
  }
  action finishReply(delivery: str): bool = all {
    state.phase == "replying",
    state' = { ...state, phase: "answered",
      outcome: if (delivery == "complete") state.reply else "unknown" }
  }
  action alternateWriter(tip: int): bool = all {
    state.externalTip == 0,
    state.repo.tip < tip,
    state' = { ...state, externalTip: tip,
      repo: { ...state.repo, tip: tip, objects: advancingObjects(tip) } }
  }
  action readback = all {
    state.phase == "answered",
    state' = { ...state, phase: "observed", observed: state.repo.tip }
  }

  action step = any {
    submit,
    nondet framing = Set("complete", "truncated", "trailing").oneOf()
    finishRequest(framing),
    decide,
    nondet delivery = Set("complete", "lost-or-invalid").oneOf()
    finishReply(delivery),
    nondet tip = Set(candidate, later).oneOf()
    alternateWriter(tip),
    readback,
    state' = state,
  }

  val decided = Set("replying", "answered", "observed").contains(state.phase)
  invariant completeBeforePublish = not(state.published) or (decided and state.framing == "complete")
  invariant exactCAS = not(decided) or (state.published == (state.framing == "complete" and state.before == initial))
  val committedTip = if (state.externalTip != 0) state.externalTip else if (state.published) candidate else base
  invariant exactTipAndClosure = all {
    state.repo.tip == committedTip,
    state.repo.objects == (if (committedTip == base) Set(1, 10)
      else if (committedTip == candidate) Set(1, 2, 10, 20) else Set(1, 2, 3, 10, 20, 30))
  }
  invariant unrelatedRefUnchanged = state.repo.unrelated == initial.unrelated
  invariant definiteReplies = all {
    state.outcome != "accepted" or state.published,
    state.outcome != "rejected" or (decided and not(state.published))
  }

  observation completedPush = state.outcome == "accepted"
  observation truncatedNoWrite = state.framing == "truncated" and state.outcome == "unknown" and state.repo == initial
  observation trailingNoWrite = state.framing == "trailing" and state.outcome == "rejected" and state.repo == initial
  observation staleNoWrite = state.framing == "complete" and state.outcome == "rejected" and state.externalTip != 0
  observation committedReplyLost = state.outcome == "unknown" and state.published and state.repo.tip == candidate
  observation sameObservedTipPushDidNotCommit = state.outcome == "unknown" and state.observed == candidate and not(state.published)
  observation sameObservedTipPushCommitted = state.outcome == "unknown" and state.observed == candidate and state.published
  observation advancedAfterUnknown = state.outcome == "unknown" and state.observed == later and state.published
}
