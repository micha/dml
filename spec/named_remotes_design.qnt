// Finite ordering design: two names, two endpoints, two tips per endpoint.
// Named fetches resolve the endpoint from the definition; low-level explicit-label
// imports remain outside this workflow. orphanFetch models a pre-existing label.
// One tracking name per remote is enough to expose the namespace guards. Writers
// are serialized; prune/delete/create is one atomic transition with injected faults.
module named_remotes_design {
  pure val names = Set("origin", "origin2")
  pure val endpoints = Set(1, 2)
  pure val tips = Set(1, 2, 3, 4)
  pure def endpoint(tip: int): int = if (tip <= 2) 1 else 2
  type Repo = { remotes: str -> int, tracking: str -> int, objects: Set[int] }
  type Event = { op: str, name: str, before: Repo, success: bool }
  pure val empty: Repo = { remotes: Map("origin" -> 0, "origin2" -> 0),
    tracking: Map("origin" -> 0, "origin2" -> 0), objects: Set() }
  var repo: Repo
  var event: Event
  action init = all { repo' = empty, event' = { op: "init", name: "origin", before: empty, success: true } }
  action record(op: str, name: str, success: bool, updated: Repo): bool = all {
    repo' = updated, event' = { op: op, name: name, before: repo, success: success },
  }
  action remote_create(name: str, target: int): bool = {
    val ok = repo.remotes.get(name) == 0 and repo.tracking.get(name) == 0
    record("create", name, ok, if (ok) { ...repo, remotes: repo.remotes.set(name, target) } else repo)
  }
  action remote_delete_expected(name: str, expected: int): bool = {
    val ok = repo.remotes.get(name) == expected and repo.tracking.get(name) == 0
    record("delete", name, ok, if (ok) { ...repo, remotes: repo.remotes.set(name, 0) } else repo)
  }
  action fetch(name: str, tip: int): bool = all {
    repo.remotes.get(name) == endpoint(tip),
    record("fetch", name, true, { ...repo, tracking: repo.tracking.set(name, tip), objects: repo.objects.union(Set(tip)) }),
  }
  action orphanFetch(name: str, tip: int): bool = all {
    repo.remotes.get(name) == 0,
    record("orphan", name, true, { ...repo, tracking: repo.tracking.set(name, tip), objects: repo.objects.union(Set(tip)) }),
  }
  action tracking_ref_delete_expected(name: str, expected: int): bool = {
    val ok = repo.tracking.get(name) == expected
    record("prune", name, ok, if (ok) { ...repo, tracking: repo.tracking.set(name, 0) } else repo)
  }
  action atomicPruneRetarget(name: str, expected: int, expectedTip: int, target: int, fault: bool): bool = {
    val ok = repo.remotes.get(name) == expected and repo.tracking.get(name) == expectedTip and not(fault)
    record("retarget", name, ok, if (ok) { ...repo,
      tracking: repo.tracking.set(name, 0), remotes: repo.remotes.set(name, target) } else repo)
  }
  action gc = record("gc", "origin", true, { ...repo,
    objects: names.map(name => repo.tracking.get(name)).exclude(Set(0)) })
  action step = any {
    nondet name = names.oneOf()
    nondet target = endpoints.oneOf()
    nondet tip = tips.oneOf()
    nondet expectedTip = tips.union(Set(0)).oneOf()
    nondet fault = Set(false, true).oneOf()
    any { remote_create(name, target), remote_delete_expected(name, target), fetch(name, tip),
      orphanFetch(name, tip), tracking_ref_delete_expected(name, tip),
      atomicPruneRetarget(name, target, expectedTip, 3 - target, fault), gc },
  }
  val selected = event.name
  val before = event.before
  val noMixedTrackingHistory = names.forall(name => repo.remotes.get(name) == 0 or
    repo.tracking.get(name) == 0 or endpoint(repo.tracking.get(name)) == repo.remotes.get(name))
  val noDeleteWithTracking = event.op != "delete" or not(event.success) or before.tracking.get(selected) == 0
  val noCreateOverOrphanTracking = event.op != "create" or not(event.success) or before.tracking.get(selected) == 0
  val remoteNeverRetainsObjects = event.op != "gc" or repo.objects ==
    names.map(name => before.tracking.get(name)).exclude(Set(0))
  val atomicRetargetOrRollback = event.op != "retarget" or
    (if (event.success) repo.tracking.get(selected) == 0 and repo.remotes.get(selected) != before.remotes.get(selected)
     else repo == before)
  val safety = noMixedTrackingHistory and noDeleteWithTracking and noCreateOverOrphanTracking and
    remoteNeverRetainsObjects and atomicRetargetOrRollback

  // Each bad transition is an independently runnable negative control.
  action badCreate = record("create", "origin", true,
    { ...repo, remotes: repo.remotes.set("origin", 2), tracking: repo.tracking.set("origin", 1) })
  action badDelete = record("delete", "origin", true, { ...repo, remotes: repo.remotes.set("origin", 0) })
  action badGc = record("gc", "origin", true, { ...repo, objects: repo.objects.union(Set(4)) })
  action badRetarget = record("retarget", "origin", false, { ...repo, remotes: repo.remotes.set("origin", 2) })
  action controlInit = all {
    repo' = { ...empty, remotes: empty.remotes.set("origin", 1),
      tracking: empty.tracking.set("origin", 1), objects: Set(1) },
    event' = { op: "init", name: "origin", before: empty, success: true },
  }
}
