// Bounded publication ordering after fetch. Network/transfer checks already
// have their own models; IDs here stand for validated immutable content.
module recorded_scale_ssh_design {
  pure val absent = 0
  pure val oldMain = 1
  pure val newMain = 2
  pure val resultV1 = 3
  pure val resultV2 = 4
  pure val plans = Set(1, 2, 3)
  pure val results = Set(resultV1, resultV2)
  // Plans 1 and 2 pin the SAME request, but save different main expectations.
  pure val planRequest = Map(1 -> 1, 2 -> 1, 3 -> 2)
  pure val savedMain = Map(1 -> absent, 2 -> oldMain, 3 -> oldMain)
  pure val resultRequest = Map(resultV1 -> 1, resultV2 -> 2)

  type Repo = { main: int, plan: int, tracking: int, unrelated: int, objects: Set[int] }
  type Selection = { plan: int, result: int }
  type Attempt = { atLock: Repo, phase: str, abort: bool, accepted: bool }
  var repo: Repo
  var selection: Selection
  var publication: Attempt
  var online: bool

  action init = {
    nondet plan = plans.oneOf()
    nondet tracking = results.oneOf()
    val initial = { main: savedMain.get(plan), plan: plan, tracking: tracking,
                    unrelated: oldMain, objects: Set(oldMain, newMain, resultV1, resultV2) }
    all {
      repo' = initial,
      selection' = { plan: plan, result: tracking },
      publication' = { atLock: initial, phase: "ready", abort: false, accepted: false },
      online' = true,
    }
  }

  // Competing edits before the writer lock, including plan abandonment and
  // tracking rewind. Inspection supplies IDs and does not hold the writer lock.
  action edit(modified: Repo): bool = all {
    publication.phase == "ready", modified != repo,
    repo' = modified, selection' = selection, publication' = publication, online' = online,
  }
  action disconnect = all {
    publication.phase == "ready", online,
    online' = false, repo' = repo, selection' = selection, publication' = publication,
  }
  action lock(abort: bool): bool = {
    val guards = repo.plan == selection.plan and repo.tracking == selection.result and
      planRequest.get(selection.plan) == resultRequest.get(selection.result) and
      repo.main == savedMain.get(selection.plan)
    all {
      publication.phase == "ready",
      publication' = { atLock: repo, phase: "locked", abort: abort, accepted: guards and not(abort) },
      repo' = repo, selection' = selection, online' = online,
    }
  }
  action finish = all {
    publication.phase == "locked",
    publication' = { ...publication, phase: "done" },
    repo' = if (publication.accepted) { ...repo, main: selection.result, plan: absent } else repo,
    selection' = selection, online' = online,
  }
  action step = any {
    nondet main = Set(absent, oldMain, newMain).oneOf()
    edit({ ...repo, main: main }),
    nondet plan = plans.union(Set(absent)).oneOf()
    edit({ ...repo, plan: plan }),
    nondet tracking = results.oneOf()
    edit({ ...repo, tracking: tracking }),
    disconnect,
    nondet abort = Set(false, true).oneOf()
    lock(abort),
    finish,
  }

  val before = publication.atLock
  val done = publication.phase == "done"
  val exactPlan = before.plan == selection.plan
  val exactTracking = before.tracking == selection.result
  // Independent enumeration of the only acceptable (plan, result, main) triples.
  val permitted = Set((1, resultV1, absent), (2, resultV1, oldMain), (3, resultV2, oldMain))
    .contains((selection.plan, selection.result, before.main))
  invariant decision = publication.phase == "ready" or
    publication.accepted == (exactPlan and exactTracking and permitted and not(publication.abort))
  invariant noPartialPublication = publication.phase != "locked" or repo == before
  invariant rollback = not(done) or publication.accepted or repo == before
  invariant onlyMainAndPlanChange = not(done and publication.accepted) or
    repo == { ...before, main: selection.result, plan: absent }

  observation offlinePublish = done and publication.accepted and not(online)
  observation absentMainPublish = done and publication.accepted and before.main == absent
  observation wrongRequest = done and exactPlan and exactTracking and not(publication.abort) and
    before.main == savedMain.get(selection.plan) and not(permitted)
  observation staleMain = done and exactPlan and exactTracking and not(publication.abort) and
    before.main == newMain and planRequest.get(selection.plan) == resultRequest.get(selection.result)
  observation staleTracking = done and exactPlan and not(exactTracking) and permitted and not(publication.abort)
  observation changedPlanSameRequest = done and selection.plan == 1 and before.plan == 2 and
    exactTracking and permitted and not(publication.abort)
  observation abandonedPlan = done and before.plan == absent and exactTracking and permitted
  observation abortAfterGuards = done and exactPlan and exactTracking and permitted and publication.abort
}
