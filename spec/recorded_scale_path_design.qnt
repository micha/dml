// Bounded filesystem result fetch: one immutable export snapshot, two result
// IDs, one receiving tracking slot, and a distinct same-named local head.
// Source moves and tracking edits can interleave before guarded import. The
// portable request closure and offline publication/receipt have separate
// checks. Storage format, corruption and process failures other than an
// aborted import are outside this model.
module recorded_scale_path_design {
  pure val absent = 0
  pure val resultA = 1
  pure val resultB = 2
  pure val results = Set(resultA, resultB)
  pure val tips = results.union(Set(absent))
  pure val localHead = 3
  pure val privateMain = 4
  pure def closure(tip: int): Set[int] = if (tip == absent) Set() else Set(tip, tip + 10, 20)

  type Repo = { exists: bool, tracking: int, head: int, main: int, objects: Set[int] }
  type Choice = { selected: int, expected: int, abort: bool }
  type Attempt = { snapshot: int, before: Repo, opened: bool, phase: str }
  var workerHead: int
  var repo: Repo
  var choice: Choice
  var attempt: Attempt

  action init = {
    nondet worker = tips.oneOf()
    nondet present = Set(true, false).oneOf()
    nondet tracking = tips.oneOf()
    nondet selected = results.oneOf()
    nondet expected = tips.oneOf()
    nondet abort = Set(true, false).oneOf()
    val initial = { exists: present, tracking: if (present) tracking else absent,
      head: if (present) localHead else absent, main: if (present) privateMain else absent,
      objects: if (present) Set(localHead, privateMain).union(closure(tracking)) else Set() }
    all {
      workerHead' = worker,
      repo' = initial,
      choice' = { selected: selected, expected: expected, abort: abort },
      attempt' = { snapshot: absent, before: initial, opened: false, phase: "ready" },
    }
  }

  action update(worker: int, dest: Repo, nextAttempt: Attempt): bool = all {
    workerHead' = worker, repo' = dest, choice' = choice, attempt' = nextAttempt,
  }
  action exportSnapshot = all {
    attempt.phase == "ready",
    update(workerHead, repo, { ...attempt, snapshot: workerHead, before: repo,
      phase: if (workerHead == absent) "missing-source"
        else if (workerHead != choice.selected) "wrong-result" else "matched" }),
  }
  action receive = {
    val incoming = attempt.snapshot
    val decision = if (not(repo.exists)) "missing-destination"
      else if (repo.tracking != choice.expected) "stale-tracking"
      else if (repo.tracking == incoming) "same-tip"
      else if (choice.abort) "rollback" else "published"
    val dest = if (decision == "published")
      { ...repo, tracking: incoming, objects: repo.objects.union(closure(incoming)) } else repo
    all {
      attempt.phase == "matched",
      update(workerHead, dest, { ...attempt, before: repo, opened: true, phase: decision }),
    }
  }
  action step = any {
    exportSnapshot,
    receive,
    all {
      Set("ready", "matched").contains(attempt.phase),
      nondet tip = tips.oneOf()
      update(tip, repo, attempt),
    },
    all {
      Set("ready", "matched").contains(attempt.phase) and repo.exists,
      nondet tip = tips.oneOf()
      update(workerHead, { ...repo, tracking: tip, objects: repo.objects.union(closure(tip)) }, attempt),
    },
    all {
      not(Set("ready", "matched").contains(attempt.phase)),
      update(workerHead, repo, attempt),
    },
  }

  val before = attempt.before
  val incoming = attempt.snapshot
  val phase = attempt.phase
  val exact = incoming == choice.selected
  val admitted = exact and before.exists and before.tracking == choice.expected
  invariant exactBeforeOpen = not(attempt.opened) or exact
  invariant sourceRejection = phase == "ready" or
    (if (exact) not(Set("wrong-result", "missing-source").contains(phase))
     else not(attempt.opened) and repo == before and
       phase == (if (incoming == absent) "missing-source" else "wrong-result"))
  invariant guardedDecision = not(attempt.opened) or all {
    (phase == "missing-destination") == not(before.exists),
    (phase == "stale-tracking") == (before.exists and before.tracking != choice.expected),
    (phase == "same-tip") == (admitted and before.tracking == incoming),
    (phase == "rollback") == (admitted and before.tracking != incoming and choice.abort),
    (phase == "published") == (admitted and before.tracking != incoming and not(choice.abort)),
  }
  invariant atomicTracking = not(attempt.opened) or (if (phase == "published")
    repo == { ...before, tracking: choice.selected, objects: before.objects.union(closure(choice.selected)) }
    else repo == before)

  observation wrongResultWithFreshExpectation = phase == "wrong-result" and before.exists and
    before.tracking == choice.expected and not(before.objects.contains(incoming))
  observation wrongResultWithMissingDestination = phase == "wrong-result" and not(before.exists)
  observation staleSameTip = phase == "stale-tracking" and before.tracking == incoming
  observation overwrite = phase == "published" and results.contains(before.tracking)
  observation publishAfterSourceMove = phase == "published" and workerHead != incoming
  observation failedImportLeavesNoResidue = phase == "rollback"
}
