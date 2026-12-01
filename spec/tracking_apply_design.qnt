// Finite ordering model, not a storage or wire specification.
module tracking_apply_design {
  pure val absent = 0
  pure val base = 1
  pure val left = 2
  pure val right = 3
  pure val joined = 4 // Ordered parents [left, right].
  pure val commits = Set(base, left, right, joined)
  pure val tips = commits.union(Set(absent))
  pure val parents = Map(base -> Set(), left -> Set(base), right -> Set(base), joined -> Set(left, right))
  // The longest path has two edges. Objects are immutable and already stored;
  // read/validation and commit errors are abstract nondeterministic faults.
  pure def reaches(tip: int, old: int): bool = {
    val direct = parents.get(tip)
    direct.contains(old) or direct.exists(parent => parents.get(parent).contains(old))
  }

  type Repo = { head: int, tracking: int, otherHead: int, otherTracking: int, objects: Set[int] }
  type Request = { head: int, tracking: int }
  type Attempt = { phase: str, atLock: Repo, fault: str, result: str }
  var repo: Repo
  var request: Request
  var attempt: Attempt
  var headRace: bool
  var trackingRace: bool

  action init = {
    nondet localTip = tips.oneOf()
    nondet tracking = tips.oneOf()
    val initial = { head: localTip, tracking: tracking, otherHead: base, otherTracking: left, objects: commits }
    all {
      repo' = initial,
      request' = { head: absent, tracking: absent },
      attempt' = { phase: "waiting", atLock: initial, fault: "", result: "" },
      headRace' = false,
      trackingRace' = false,
    }
  }

  // Inspect pins the values from one snapshot. The missing-row case models
  // a caller supplying an ID for a tracking name that was never fetched.
  action inspect(localTip: int, tracking: int): bool = all {
    attempt.phase == "waiting",
    request' = { head: localTip, tracking: tracking },
    attempt' = { ...attempt, phase: "ready" },
    repo' = repo,
    headRace' = headRace,
    trackingRace' = trackingRace,
  }

  // The competing fetch writer may rewind or diverge after inspection of an
  // existing tracking row. It cannot delete the row.
  action fetch(tip: int): bool = all {
    attempt.phase == "ready",
    attempt.atLock.tracking != absent,
    tip != repo.tracking,
    repo' = { ...repo, tracking: tip },
    request' = request,
    attempt' = attempt,
    headRace' = headRace,
    trackingRace' = true,
  }
  action editHead(tip: int): bool = all {
    attempt.phase == "ready",
    tip != repo.head,
    repo' = { ...repo, head: tip },
    request' = request,
    attempt' = attempt,
    headRace' = true,
    trackingRace' = trackingRace,
  }
  // Only beginApply/finishApply hold the single writer lock. Neither competing
  // writer commits between these actions; readers can still see the old state.
  action beginApply(fault: str): bool = {
    val result = if (repo.tracking != request.tracking or repo.head != request.head or fault == "read") "reject"
      else if (repo.head == repo.tracking) "same-tip"
      else if ((repo.head == absent or reaches(repo.tracking, repo.head)) and fault == "none") "publish"
      else "reject"
    all {
      attempt.phase == "ready",
      attempt' = { phase: "locked", atLock: repo, fault: fault, result: result },
      repo' = repo,
      request' = request,
      headRace' = headRace,
      trackingRace' = trackingRace,
    }
  }
  action finishApply = all {
    attempt.phase == "locked",
    attempt' = { ...attempt, phase: "done" },
    repo' = if (attempt.result == "publish") { ...repo, head: request.tracking } else repo,
    request' = request,
    headRace' = headRace,
    trackingRace' = trackingRace,
  }

  action step = any {
    all { repo.tracking != absent, inspect(repo.head, repo.tracking) },
    nondet tip = commits.oneOf()
    all { repo.tracking == absent, inspect(repo.head, tip) },
    nondet tip = commits.oneOf()
    fetch(tip),
    nondet tip = tips.oneOf()
    editHead(tip),
    nondet fault = Set("none", "read", "commit").oneOf()
    beginApply(fault),
    finishApply,
  }

  val evaluated = Set("locked", "done").contains(attempt.phase)
  val old = attempt.atLock.head
  val selected = request.tracking
  val matchedHead = request.head == old
  val matchedTracking = selected == attempt.atLock.tracking
  // Enumerate allowed old/new pairs independently of reaches().
  val canAdvance = old == absent or (old == base and selected != base) or
    (Set(left, right).contains(old) and selected == joined)
  val expectedResult = if (not(matchedHead and matchedTracking) or attempt.fault == "read") "reject"
    else if (old == selected) "same-tip"
    else if (canAdvance and attempt.fault == "none") "publish" else "reject"
  invariant decision = not(evaluated) or attempt.result == expectedResult
  invariant isolated = attempt.phase != "locked" or repo == attempt.atLock
  invariant noResidue = attempt.phase != "done" or attempt.result == "publish" or repo == attempt.atLock
  invariant onlyHeadAdvances = attempt.phase != "done" or attempt.result != "publish" or
    repo == { ...attempt.atLock, head: selected }
  invariant immutableObjectsAndOtherRefs = repo.objects == commits and repo.otherHead == base and repo.otherTracking == left

  val done = attempt.phase == "done" and attempt.fault == "none"
  observation createExplicitly = done and old == absent and attempt.result == "publish"
  observation secondParent = done and old == right and selected == joined and attempt.result == "publish"
  observation sameTip = done and attempt.result == "same-tip"
  observation staleHeadAtSameTip = done and headRace and not(matchedHead) and matchedTracking and old == selected and attempt.result == "reject"
  observation staleTrackingAtSameTip = done and trackingRace and matchedHead and not(matchedTracking) and old == selected and attempt.result == "reject"
  observation bothWritersRace = done and headRace and trackingRace and not(matchedHead or matchedTracking) and attempt.result == "reject"
  observation missingTracking = done and attempt.atLock.tracking == absent and attempt.result == "reject"
  observation rewind = done and matchedHead and matchedTracking and old == joined and selected == base and attempt.result == "reject"
  observation divergent = done and matchedHead and matchedTracking and old == left and selected == right and attempt.result == "reject"
  observation valueBasedABA = done and headRace and trackingRace and attempt.result == "publish"
  observation readFailure = attempt.phase == "done" and attempt.fault == "read" and matchedHead and matchedTracking and canAdvance and attempt.result == "reject"
  observation commitFailure = attempt.phase == "done" and attempt.fault == "commit" and matchedHead and matchedTracking and canAdvance and attempt.result == "reject"
}
