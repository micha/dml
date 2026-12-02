// Source-local ordering after fetch; no request/reply or transport state.
module recorded_tracked_scale_receipt_design {
  pure val absent = 0
  pure val oldMain = 1
  pure val nextMain = 2
  pure val oldPlan = 3
  pure val newPlan = 4
  pure val result = 5
  pure val wrongResult = 6
  pure val receiptRoot = 7

  // The actual tuple is (plan name, plan ID, remote, tracking name, result ID).
  // There is one live plan slot, one live tracking slot, and one optional
  // receipt slot. Each alternate name is modeled independently. A replacement
  // plan captures a new main for the same request and has a different exact ID.
  type Selection = { planName: int, plan: int, remote: int, head: int, id: int }
  pure val first: Selection = { planName: 0, plan: oldPlan, remote: 0, head: 0, id: result }
  pure val candidates = Set(first, { ...first, planName: 1 }, { ...first, plan: newPlan },
    { ...first, remote: 1 }, { ...first, head: 1 }, { ...first, id: wrongResult })
  pure val none: Selection = { ...first, plan: absent }
  pure val foreign: Selection = { ...first, plan: -1 }

  type Repo = { main: int, plan: int, tracking: int, key: Selection, objects: Set[int] }
  type Event = { before: Repo, wanted: Selection, useReceipt: bool, fault: bool,
                 validNames: bool, outcome: str }
  pure def closure(id: int): Set[int] =
    if (id == absent) Set() else if (id == oldPlan) Set(id, oldMain)
    else if (id == newPlan) Set(id, nextMain) else Set(id)
  pure def reachable(repo: Repo): Set[int] = closure(repo.main).union(closure(repo.plan))
    .union(closure(repo.tracking)).union(if (repo.key == none) Set() else Set(receiptRoot))
  pure val initial: Repo = { main: oldMain, plan: oldPlan, tracking: result, key: none,
    objects: Set(oldMain, oldPlan, result) }
  pure val noEvent: Event = { before: initial, wanted: none, useReceipt: false,
    fault: false, validNames: true, outcome: "" }

  var repo: Repo
  var event: Event
  // Ghost witness: what this trusted repo committed under the retained key.
  var witnessed: Selection
  var lostReply: bool

  action init = {
    nondet existing = Set(none, foreign).oneOf()
    val seeded = { ...initial, key: existing }
    all { repo' = { ...seeded, objects: reachable(seeded) }, event' = noEvent,
      witnessed' = none, lostReply' = false }
  }
  action environment(changed: Repo): bool = all {
    repo' = changed, event' = noEvent, witnessed' = witnessed, lostReply' = lostReply,
  }
  action publish(wanted: Selection, useReceipt: bool, fault: bool, validNames: bool, dropReply: bool): bool = {
    val existing = useReceipt and repo.key != none
    val atLiveNames = wanted.planName == 0 and wanted.remote == 0 and wanted.head == 0
    val validResult = wanted.id == result // wrongResult belongs to a different request.
    val capturedMain = if (wanted.plan == oldPlan) oldMain else nextMain
    val guards = atLiveNames and validResult and repo.main == capturedMain and
      repo.plan == wanted.plan and repo.tracking == wanted.id
    val outcome = if (not(validNames)) "reject"
      else if (existing) (if (repo.key == wanted) "retry" else "reject")
      else if (guards and not(fault)) "publish" else "reject"
    val writes = outcome == "publish"
    val records = writes and useReceipt
    all {
      repo' = if (writes) { ...repo, main: wanted.id, plan: absent,
        key: if (records) wanted else repo.key,
        objects: if (records) repo.objects.union(Set(receiptRoot)) else repo.objects } else repo,
      event' = { before: repo, wanted: wanted, useReceipt: useReceipt, fault: fault,
        validNames: validNames, outcome: outcome },
      witnessed' = if (records) wanted else witnessed,
      lostReply' = if (records) dropReply else lostReply,
    }
  }
  // Competing writes happen only between atomic transactions. Reinstallation
  // may restore exact state; collection removes objects not rooted by a ref.
  action step = if (event.outcome != "") environment(repo) else any {
    nondet key = candidates.oneOf()
    nondet mode = Set("bare", "receipt", "failed", "lost-reply", "alias").oneOf()
    publish(key, mode != "bare", mode == "failed", mode != "alias", mode == "lost-reply"),
    nondet main = Set(oldMain, result, nextMain).oneOf()
    environment({ ...repo, main: main, objects: repo.objects.union(closure(main)) }),
    nondet plan = Set(absent, oldPlan, newPlan).oneOf()
    environment({ ...repo, plan: plan, objects: repo.objects.union(closure(plan)) }),
    nondet tracking = Set(result, wrongResult).oneOf()
    environment({ ...repo, tracking: tracking, objects: repo.objects.union(closure(tracking)) }),
    environment({ ...repo, objects: reachable(repo) }),
  }

  val before = event.before
  val wanted = event.wanted
  // Independent oracle: enumerate the accepted name/ID tuples and exact
  // live tuples instead of calling the operation guard.
  val ready = before.tracking == result and
    ((wanted == first and (before.plan, before.main) == (oldPlan, oldMain)) or
     (wanted == { ...first, plan: newPlan } and (before.plan, before.main) == (newPlan, nextMain)))
  val isReceiptRetry = event.validNames and event.useReceipt and before.key == wanted
  val canPublish = event.validNames and ready and not(event.fault) and
    (not(event.useReceipt) or before.key == none)
  invariant exactDecision = event.outcome == "" or
    event.outcome == (if (isReceiptRetry) "retry" else if (canPublish) "publish" else "reject")
  invariant firstPublicationIsAtomic = event.outcome != "publish" or repo == {
    ...before, main: wanted.id, plan: absent,
    key: if (event.useReceipt) wanted else before.key,
    objects: if (event.useReceipt) before.objects.union(Set(receiptRoot)) else before.objects }
  invariant noWritesOnRetryOrRejection = not(Set("retry", "reject").contains(event.outcome)) or repo == before
  invariant witnessedFirstPublication = if (repo.key == foreign) witnessed == none else repo.key == witnessed
  invariant liveRootsSurvive = reachable(repo).subseteq(repo.objects)

  observation firstWithReceipt = event.outcome == "publish" and event.useReceipt
  observation firstWithoutReceipt = event.outcome == "publish" and not(event.useReceipt)
  observation matchingRetryAfterLostReply = event.outcome == "retry" and lostReply and before.main == result
  observation matchedWithAllOriginalGuardsRestored = event.outcome == "retry" and ready
  observation retryAfterReclamation = event.outcome == "retry" and lostReply and wanted == first and
    before.main == nextMain and before.plan == newPlan and before.tracking == wrongResult and
    not(before.objects.contains(oldMain)) and not(before.objects.contains(oldPlan)) and
    not(before.objects.contains(result))
  val rejected = event.outcome == "reject" and event.useReceipt and event.validNames and not(event.fault)
  observation differentExactPlanRejectedDespiteReady = rejected and ready and before.key == first and
    wanted.plan == newPlan
  observation readyButForeignOccupantRejected = rejected and ready and before.key == foreign
  observation matchingMainWithNoReceiptRejected = rejected and before.key == none and before.main == result and
    before.plan == oldPlan and before.tracking == result and wanted == first
  observation abortRollsBackAllEffects = event.outcome == "reject" and ready and before.key == none and event.fault
}
