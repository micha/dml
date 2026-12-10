// Finite preimplementation design, not implementation replay or a concurrency proof.
// Bounds: all 64 acyclic parent graphs on four topologically ordered commits,
// all 16 ordered tip pairs, ff_only, strict, stale-head and publication-fault
// bits. Independently, all 64 unique-base and 16 unrelated one-name Tree cases
// (absence/three exact DAG IDs), and all 256 two-base criss-cross Tree cases
// use fixed divergent graphs. Each merge is one serialized storage transaction:
// guard before inspection; no partial publication on fault. Cycles, native
// codecs, resource limits, ABA, process crashes and liveness are outside this
// model and require separate implementation checks. Zero denotes name absence.
module porcelain_merge_design {
  pure val commits = Set(0, 1, 2, 3)
  pure val values = Set(0, 1, 2, 3)
  pure val edges = Set((1, 0), (2, 0), (2, 1), (3, 0), (3, 1), (3, 2))
  pure val crossed = Set((1, 0), (2, 0), (3, 1), (3, 2), (4, 1), (4, 2))
  pure def parents(g, c) = g.filter(e => e._1 == c).map(e => e._2)
  pure def ancestors(g, c) = List(0, 1, 2, 3).foldl(Set(c), (seen, _) =>
    seen.union(seen.fold(Set(), (result, v) => result.union(parents(g, v)))))
  pure def common(g, o, t) = ancestors(g, o).intersect(ancestors(g, t))
  pure def frontier(g, o, t) = {
    val shared = common(g, o, t)
    shared.exclude(shared.fold(Set(), (result, v) => result.union(parents(g, v))))
  }
  // Independent definition: a common ancestor is lowest iff no different
  // common ancestor reaches it by any path (not shortest-path distance).
  pure def oracle(g, o, t) = common(g, o, t).filter(c =>
    common(g, o, t).forall(d => c == d or not(ancestors(g, d).contains(c))))
  pure def topology(g, o, t, ff, strict) =
    if (ancestors(g, o).contains(t)) "noop"
    else if (ancestors(g, t).contains(o)) "ff"
    else if (ff or (strict and frontier(g, o, t).size() != 1)) "conflict"
    else "merge"
  pure def treeConflict(b, o, t) = o != t and o != b and t != b
  pure def merged(bs, o, t) =
    if (bs == Set()) (if (o == 0) t else o)
    else if (bs.forall(b => b == o)) t else o

  var checked: bool
  var graph: Set[(int, int)]
  var ours: int
  var theirs: int
  var baseTrees: Set[int]
  var ourTree: int
  var theirTree: int
  var ffOnly: bool
  var strict: bool
  var stale: bool
  var fault: bool
  var outcome: str
  var tip: int
  var tree: int
  var parentOrder: List[int]
  action init = all {
    checked' = false, graph' = Set(), ours' = 0, theirs' = 0,
    baseTrees' = Set(), ourTree' = 0, theirTree' = 0,
    ffOnly' = false, strict' = false, stale' = false, fault' = false,
    outcome' = "init", tip' = 0, tree' = 0, parentOrder' = List(),
  }
  action choose(badGuard: bool, badWinner: bool, badCross: bool, badPublish: bool): bool = {
    nondet scenario = Set("graph", "tree", "unrelated", "crossed").oneOf()
    nondet g = (if (scenario == "graph") edges.powerset()
      else if (scenario == "tree") Set(Set((1, 0), (2, 0)))
      else if (scenario == "crossed") Set(crossed) else Set(Set())).oneOf()
    nondet o = (if (scenario == "graph") commits else if (scenario == "crossed") Set(3) else Set(1)).oneOf()
    nondet t = (if (scenario == "graph") commits else if (scenario == "crossed") Set(4) else Set(2)).oneOf()
    nondet b = (if (scenario == "tree" or scenario == "crossed") values else Set(0)).oneOf()
    nondet b2 = (if (scenario == "crossed") values else Set(0)).oneOf()
    nondet ov = (if (scenario != "graph") values else Set(0)).oneOf()
    nondet tv = (if (scenario != "graph") values else Set(0)).oneOf()
    nondet ff = (if (scenario == "graph") Set(false, true) else Set(false)).oneOf()
    nondet strictMode = Set(false, true).oneOf()
    nondet moved = Set(false, true).oneOf()
    nondet failed = Set(false, true).oneOf()
    val bases = frontier(g, o, t)
    val bs = bases.map(c => if (c == 2) b2 else b)
    val mode = topology(g, o, t, ff, strictMode)
    val conflict = strictMode and bases.size() == 1 and treeConflict(b, ov, tv)
    val rejected = (moved and not(badGuard)) or mode == "conflict" or
      (mode == "merge" and conflict)
    val success = not(rejected) and (not(failed) or badPublish)
    val selected = if (badWinner and not(strictMode) and treeConflict(b, ov, tv)) tv
      else if (badCross and bases.size() > 1 and bs.forall(v => v == ov)) ov
      else merged(bs, ov, tv)
    all {
      checked' = true, graph' = g, ours' = o, theirs' = t,
      baseTrees' = bs, ourTree' = ov, theirTree' = tv,
      ffOnly' = ff, strict' = strictMode, stale' = moved, fault' = failed,
      outcome' = if (success) mode else "reject",
      tip' = if (success and mode == "merge") 5 else if (success and mode == "ff") t else o,
      tree' = if (success and mode == "merge") selected
        else if (success and mode == "ff") tv else ov,
      parentOrder' = if (success and mode == "merge") List(o, t) else List(),
    }
  }
  action step = all { not(checked), choose(false, false, false, false) }
  val genuineLca = not(checked) or frontier(graph, ours, theirs) == oracle(graph, ours, theirs)
  val guarded = not(checked) or not(stale) or outcome == "reject"
  val atomic = not(checked) or not(fault) or
    (outcome == "reject" and tip == ours and tree == ourTree and parentOrder == List())
  val rejectedUnchanged = outcome != "reject" or
    (tip == ours and tree == ourTree and parentOrder == List())
  val orderedParents = outcome != "merge" or parentOrder == List(ours, theirs)
  // Expected choice is stated separately from the transition's merged helper.
  val exactTree = outcome != "merge" or
    (if (baseTrees == Set()) tree == (if (ourTree != 0) ourTree else theirTree)
     else if (baseTrees.exists(b => b != ourTree)) tree == ourTree
     else tree == theirTree)
  val strictPolicy = outcome != "merge" or not(strict) or
    (oracle(graph, ours, theirs).size() == 1 and
      baseTrees.forall(b => not(treeConflict(b, ourTree, theirTree))))
  val conflictFree = not(checked) or strict or ffOnly or stale or fault or outcome != "reject"
  val ffPolicy = (outcome != "ff" or ancestors(graph, theirs).contains(ours)) and
    (not(ffOnly) or outcome != "merge")
  val safety = genuineLca and guarded and atomic and rejectedUnchanged and orderedParents and
    exactTree and strictPolicy and conflictFree and ffPolicy
  action badLostGuard = all { not(checked), choose(true, false, false, false) }
  action badConflictWinner = all { not(checked), choose(false, true, false, false) }
  action badDroppedUntouchedTheirs = all { not(checked), choose(false, false, true, false) }
  action badPartialPublish = all { not(checked), choose(false, false, false, true) }
  // A negative control of a mathematical equivalence must assert the wrong
  // equivalence as an invariant, not filter it out of the transition relation.
  val badAllCommonAreLowest = not(checked) or common(graph, ours, theirs) == oracle(graph, ours, theirs)
}
