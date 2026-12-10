// Finite preimplementation lifecycle design, not implementation replay.
// Bounds: one builder, one user binding, three distinct writes (each anonymous
// or named, permitting overwrite), one base Tree with another DAG, one rival
// head update and one external index deletion/move. A context can be entered
// once; any active snapshot can crash. GC interleaves at every boundary, even
// after crash. Each write/publication is one serialized atomic transaction.
// Nodes 1..3 are user writes, 4 is an error root; WIP wrappers are 10..14;
// head 100 is base, 101 rival and 102 final. Zero denotes ref/binding absence.
// Assumes native immutable closure validation, atomic LMDB commit/rollback,
// durable completed transactions and unique run IDs. Codecs, concurrent reader
// snapshot lifetimes, capacity details, ABA, thread safety and liveness are out
// of scope. Storage failure abstracts an unavailable write, not a partial txn.
// Each bad* action introduces one genuine mechanism defect; safety must fail.
module porcelain_dag_lifecycle_design {
  type State = {
    life: str, entered: bool, exited: bool, writes: int, head: int,
    index: int, expected: int, rivalIndex: bool,
    binding: int, pins: Set[int], nodes: Set[int], wrappers: Set[int],
    wipParent: int, wipTree: Set[int], wipError: bool,
    published: bool, terminal: str, finalRoot: int, finalError: bool,
    finalEnvelope: bool, finalParent: int, finalTree: Set[int],
    publicationHead: int, publicationIndex: int,
    exitReason: str, exitFailed: bool, exitHadIndex: bool, exitWritable: bool,
    exitStale: bool, gcDone: bool
  }
  var s: State
  pure def named(n) = if (n == 0) Set() else Set(n)
  pure def issued(n) = Set(1, 2, 3).filter(i => i <= n)
  // Actual collector walks the envelope and user binding, never Python memory.
  pure def indexReachable(st: State): Set[int] = if (st.index == st.expected)
    st.pins.union(named(st.binding)) else Set()
  pure def finalReachable(st: State): Set[int] = if (st.published)
    named(st.finalRoot).union(named(st.binding)) else Set()
  pure def wrapperRoots(st: State): Set[int] = named(st.index)
  action init = s' = {
    life: "new", entered: false, exited: false, writes: 0, head: 100,
    index: 0, expected: 0, rivalIndex: false,
    binding: 0, pins: Set(), nodes: Set(), wrappers: Set(),
    wipParent: 100, wipTree: Set(), wipError: false,
    published: false, terminal: "none", finalRoot: 0, finalError: false,
    finalEnvelope: false, finalParent: 0, finalTree: Set(),
    publicationHead: 0, publicationIndex: 0,
    exitReason: "none", exitFailed: false, exitHadIndex: false,
    exitWritable: false, exitStale: false, gcDone: false
  }
  // Tree entry 1 is the builder's DAG; entry 2 is the unchanged base sibling.
  action start(dropBaseTree: bool): bool = all { s.life == "new",
    s' = s.with("life", "active").with("index", 10).with("expected", 10)
      .with("wrappers", Set(10))
      .with("wipTree", if (dropBaseTree) Set(1) else Set(1, 2))
      .with("gcDone", false) }
  action enter = all { s.life == "active", not(s.entered),
    s' = s.with("entered", true) }
  action write(missingPin: bool): bool = {
    nondet bind = Set(false, true).oneOf()
    val id = s.writes + 1
    val snapshotId = 10 + id
    all { s.life == "active", s.writes < 3,
      s' = if (s.index != s.expected) s else
        s.with("writes", id).with("binding", if (bind) id else s.binding)
          .with("pins", if (missingPin) s.pins else s.pins.union(Set(id)))
          .with("nodes", s.nodes.union(Set(id))).with("index", snapshotId)
          .with("expected", snapshotId).with("wrappers", s.wrappers.union(Set(snapshotId)))
          .with("wipTree", Set(1, 2)).with("gcDone", false) }
  }
  action rivalHead = all { s.life != "new", s.head == 100, not(s.published),
    s' = s.with("head", 101) }
  action externalIndex = {
    nondet target = Set(0, 20).oneOf()
    all { s.life != "new", not(s.rivalIndex), s.index != 0,
      s' = s.with("index", target).with("rivalIndex", true)
        .with("wrappers", s.wrappers.union(named(target))).with("gcDone", false) }
  }
  action crash = all { s.life == "active", s' = s.with("life", "crashed") }
  action gc = all { s.life != "new",
    s' = s.with("nodes", s.nodes.intersect(indexReachable(s).union(finalReachable(s))))
      .with("wrappers", s.wrappers.intersect(wrapperRoots(s))).with("gcDone", true) }
  // fail() and automatic exit publish a control-flow error; commit(error-node)
  // must reject before mutating the durable snapshot or sealing the builder.
  action finish(op: str, errorRoot: bool, allowError: bool,
                  leakEnvelope: bool): bool = {
    nondet fault = Set(false, true).oneOf()
    nondet root = Set(1, 2, 3).oneOf()
    val rootAvailable = issued(s.writes).contains(root)
    val invalidRoot = op == "commit" and errorRoot and not(allowError)
    val allowed = s.index == s.expected and
      (op == "abort" or s.head == 100) and not(fault) and not(invalidRoot)
    val result = if (op == "fail" or errorRoot) 4 else root
    all { s.life == "active", op != "commit" or errorRoot or rootAvailable,
      s' = if (not(allowed)) s
        else if (op == "abort") s.with("life", "sealed").with("terminal", op)
          .with("index", 0).with("gcDone", false)
        else s.with("life", "sealed").with("terminal", op).with("head", 102)
          .with("index", 0).with("published", true).with("finalRoot", result)
          .with("finalError", op == "fail" or errorRoot)
          .with("finalEnvelope", leakEnvelope).with("finalParent", 100)
          .with("finalTree", Set(1, 2)).with("publicationHead", s.head)
          .with("publicationIndex", s.index).with("nodes", s.nodes.union(Set(result)))
          .with("gcDone", false) }
  }
  action exit(dropStaleIndex: bool): bool = {
    nondet reason = Set("Exception", "KeyboardInterrupt", "SystemExit", "missing-commit").oneOf()
    nondet writable = Set(false, true).oneOf()
    val sameIndex = s.index == s.expected
    val stale = s.head != 100
    val success = sameIndex and not(stale) and writable
    val saveError = sameIndex and stale and writable
    val exitState = s.with("life", "sealed").with("exited", true)
      .with("terminal", "exit").with("exitReason", reason)
      .with("exitFailed", not(success)).with("exitHadIndex", sameIndex)
      .with("exitWritable", writable).with("exitStale", stale)
    all { s.life == "active", s.entered,
      s' = if (success) exitState.with("head", 102).with("index", 0)
        .with("published", true).with("finalRoot", 4).with("finalError", true)
        .with("finalParent", 100).with("finalTree", Set(1, 2))
        .with("publicationHead", s.head).with("publicationIndex", s.index)
        .with("nodes", s.nodes.union(Set(4))).with("gcDone", false)
      else if (saveError) exitState.with("index", if (dropStaleIndex) 0 else 14)
        .with("expected", 14).with("wipTree", Set(1, 2)).with("wipError", true)
        .with("pins", s.pins.union(Set(4))).with("nodes", s.nodes.union(Set(4)))
        .with("wrappers", s.wrappers.union(Set(14))).with("gcDone", false)
      else exitState }
  }
  // Post-terminal exceptions do not write, even after the branch has moved.
  action sealedExit = all { s.life == "sealed", s.entered, not(s.exited),
    s' = s.with("exited", true) }
  action step = any { start(false), enter, write(false), rivalHead, externalIndex,
    crash, gc, finish("commit", false, false, false),
    finish("commit", true, false, false), finish("fail", true, false, false),
    finish("abort", false, false, false), exit(false), sealedExit }

  // Independent oracle: every user write, including anonymous and overwritten
  // values, must survive GC while the expected durable WIP ref remains.
  val durablePins = s.index != s.expected or s.index == 0 or
    issued(s.writes).subseteq(s.nodes)
  val errorPinned = not(s.wipError) or s.index != s.expected or s.nodes.contains(4)
  val flatWip = s.expected == 0 or s.wipParent == 100
  val fullBaseTree = s.expected == 0 or s.wipTree == Set(1, 2)
  val exactWrapperRelease = not(s.gcDone) or s.wrappers == wrapperRoots(s)
  val terminalPublication = not(s.published) or (s.life == "sealed" and
    s.head == 102 and s.index == 0 and s.finalParent == 100 and
    s.finalTree == Set(1, 2) and not(s.finalEnvelope) and
    s.publicationHead == 100 and s.publicationIndex == s.expected)
  val successfulCommit = not(s.published) or s.terminal != "commit" or not(s.finalError)
  val failedDag = not(s.published) or not(Set("fail", "exit").contains(s.terminal)) or s.finalError
  val abortUnpublished = s.terminal != "abort" or (not(s.published) and s.index == 0)
  val failedExitRetained = not(s.exitFailed and s.exitHadIndex) or s.rivalIndex or
    (s.index != 0 and (not(s.exitStale and s.exitWritable) or s.wipError))
  val exitSealed = s.exitReason == "none" or (s.life == "sealed" and s.exited)
  val finalNodesRetained = not(s.published) or finalReachable(s).subseteq(s.nodes)
  val safety = durablePins and errorPinned and flatWip and fullBaseTree and exactWrapperRelease and
    terminalPublication and successfulCommit and failedDag and abortUnpublished and
    failedExitRetained and exitSealed and finalNodesRetained

  action badDropBaseTree = any { step, start(true) }
  action badMissingWipPin = any { step, write(true) }
  action badLostStaleExitIndex = any { step, exit(true) }
  action badCommitErrorRoot = any { step, finish("commit", true, true, false) }
  action badFinalEnvelope = any { step, finish("commit", false, false, true),
    finish("fail", true, false, true) }
}
