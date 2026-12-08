// Finite preimplementation design, not implementation replay or a concurrency proof.
// Bounds: all 64 acyclic parent graphs on four topologically ordered commits,
// all 16 ordered tip pairs, ff_only, a stale-head bit and a publication-fault
// bit. Independently, all 27 three-way cases for one Tree name (absence/two DAG
// IDs) use a divergent unique-base graph. Each merge is one serialized
// storage transaction: guard before inspection; no partial publication on fault.
// Cycles, native codecs, resource limits, ABA, process crashes and liveness are
// outside this model and require separate implementation checks.
module porcelain_merge_design {
  pure val commits = Set(0, 1, 2, 3)
  pure val edges = Set((1, 0), (2, 0), (2, 1), (3, 0), (3, 1), (3, 2))
  pure def parents(g, c) = g.filter(e => e._1 == c).map(e => e._2)
  pure def ancestors(g, c) = List(0, 1, 2).foldl(Set(c), (seen, _) =>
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
  pure def topology(g, o, t, ff) =
    if (ancestors(g, o).contains(t)) "noop"
    else if (ancestors(g, t).contains(o)) "ff"
    else if (ff or frontier(g, o, t).size() != 1) "conflict"
    else "merge"
  pure def treeConflict(b, o, t) = o != t and o != b and t != b
  pure def merged(b, o, t) = if (o == t or t == b) o else t

  var checked: bool
  var graph: Set[(int, int)]
  var ours: int
  var theirs: int
  var baseTree: int
  var ourTree: int
  var theirTree: int
  var ffOnly: bool
  var stale: bool
  var fault: bool
  var outcome: str
  var tip: int
  var tree: int
  var parentOrder: List[int]
  action init = all {
    checked' = false, graph' = Set(), ours' = 0, theirs' = 0,
    baseTree' = 0, ourTree' = 0, theirTree' = 0,
    ffOnly' = false, stale' = false, fault' = false,
    outcome' = "init", tip' = 0, tree' = 0, parentOrder' = List(),
  }
  action choose(badGuard: bool, badTree: bool, badPublish: bool): bool = {
    nondet scenario = Set("graph", "tree").oneOf()
    nondet g = (if (scenario == "graph") edges.powerset() else Set(Set((1, 0), (2, 0)))).oneOf()
    nondet o = (if (scenario == "graph") commits else Set(1)).oneOf()
    nondet t = (if (scenario == "graph") commits else Set(2)).oneOf()
    nondet b = (if (scenario == "tree") Set(0, 1, 2) else Set(0)).oneOf()
    nondet ov = (if (scenario == "tree") Set(0, 1, 2) else Set(0)).oneOf()
    nondet tv = (if (scenario == "tree") Set(0, 1, 2) else Set(0)).oneOf()
    nondet ff = (if (scenario == "graph") Set(false, true) else Set(false)).oneOf()
    nondet moved = Set(false, true).oneOf()
    nondet failed = Set(false, true).oneOf()
    val mode = topology(g, o, t, ff)
    val rejected = (moved and not(badGuard)) or mode == "conflict" or
      (mode == "merge" and treeConflict(b, ov, tv) and not(badTree))
    val success = not(rejected) and (not(failed) or badPublish)
    all {
      checked' = true, graph' = g, ours' = o, theirs' = t,
      baseTree' = b, ourTree' = ov, theirTree' = tv,
      ffOnly' = ff, stale' = moved, fault' = failed,
      outcome' = if (success) mode else "reject",
      tip' = if (success and mode == "merge") 4 else if (success and mode == "ff") t else o,
      tree' = if (success and mode == "merge") (if (badTree) tv else merged(b, ov, tv))
        else if (success and mode == "ff") tv else ov,
      parentOrder' = if (success and mode == "merge") List(o, t) else List(),
    }
  }
  action step = all { not(checked), choose(false, false, false) }
  val genuineLca = not(checked) or frontier(graph, ours, theirs) == oracle(graph, ours, theirs)
  val guarded = not(checked) or not(stale) or outcome == "reject"
  val atomic = not(checked) or not(fault) or
    (outcome == "reject" and tip == ours and tree == ourTree and parentOrder == List())
  val rejectedUnchanged = outcome != "reject" or
    (tip == ours and tree == ourTree and parentOrder == List())
  val orderedParents = outcome != "merge" or parentOrder == List(ours, theirs)
  val exactTree = outcome != "merge" or
    (not(treeConflict(baseTree, ourTree, theirTree)) and
      (if (ourTree == baseTree) tree == theirTree else tree == ourTree))
  val ffPolicy = outcome != "ff" or ancestors(graph, theirs).contains(ours)
  val safety = genuineLca and guarded and atomic and rejectedUnchanged and orderedParents and exactTree and ffPolicy
  action badLostGuard = all { not(checked), choose(true, false, false) }
  action badTreeOverwrite = all { not(checked), choose(false, true, false) }
  action badPartialPublish = all { not(checked), choose(false, false, true) }
  // A negative control of a mathematical equivalence must assert the wrong
  // equivalence as an invariant, not filter it out of the transition relation.
  val badAllCommonAreLowest = not(checked) or common(graph, ours, theirs) == oracle(graph, ours, theirs)
}
