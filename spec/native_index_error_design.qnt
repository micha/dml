// Finite preimplementation design, not native implementation replay.
// Bounds: one equal ASCII name in each of heads/tags/tracking/index; each row
// absent or one of two commits; two fixed overlapping complete object closures.
// One serialized index create/update/raw-ID expected-delete transaction, with a
// prior staged object, explicit commit/abort and one write-fault bit, followed by
// explicit GC. All 81 initial namespace combinations are explored. Separate
// scenarios check each error edge kind against four target record/kind classes
// at write/read/integrity/GC/compact/apply/import boundaries. Inventories and
// named-remote guards are observations, never publication of index names.
// Assumes LMDB serialized atomic transactions, immutable intact commit closures
// and already-local valid new commit targets. Names/codec bytes/capacity/crashes,
// concurrent read snapshots, generations/ABA and liveness are not modeled.
// Each bad* action intentionally violates a checked property and must fail TLC.
module native_index_error_design {
  pure val tips = Set(0, 1, 2) // 0 denotes absence, never an object ID.
  pure val objects = Set(1, 2, 3, 4, 5, 6, 7)
  pure def closure(c) = if (c == 1) Set(1, 3, 4, 5)
    else if (c == 2) Set(2, 3, 6, 7) else Set()
  pure def reachable(refs) = refs.foldl(Set(), (found, c) => found.union(closure(c)))
  // Independent per-object retention oracle, not the transition's closure walk.
  pure def retained(refs) = objects.filter(o =>
    (Set(1, 3, 4, 5).contains(o) and refs.indices().exists(i => refs[i] == 1)) or
    (Set(2, 3, 6, 7).contains(o) and refs.indices().exists(i => refs[i] == 2)))

  var checked: bool
  var checkedSite: str
  var actualRefs: List[int]
  var expectedRefs: List[int]
  var actualObjects: Set[int]
  var expectedObjects: Set[int]
  var actualStaged: bool
  var expectedStaged: bool
  var actualInventory: List[int]
  var expectedInventory: List[int]
  var actualRemoteBlocked: bool
  var expectedRemoteBlocked: bool
  var actualEdgeAllowed: bool
  var expectedEdgeAllowed: bool

  action init = all {
    checked' = false, checkedSite' = "none", actualRefs' = List(), expectedRefs' = List(),
    actualObjects' = Set(), expectedObjects' = Set(),
    actualStaged' = false, expectedStaged' = false,
    actualInventory' = List(), expectedInventory' = List(),
    actualRemoteBlocked' = false, expectedRemoteBlocked' = false,
    actualEdgeAllowed' = false, expectedEdgeAllowed' = false,
  }
  action indexScenario(badRoot: bool, badRelease: bool, badAlias: bool,
    badGuard: bool, badAtomic: bool, badInventory: bool, badRemote: bool): bool = {
    nondet headTip = tips.oneOf()
    nondet tagTip = tips.oneOf()
    nondet trackingTip = tips.oneOf()
    nondet indexTip = tips.oneOf()
    nondet operation = Set("create", "update", "delete").oneOf()
    nondet target = Set(1, 2).oneOf()
    nondet seen = tips.oneOf()
    nondet fault = Set(false, true).oneOf()
    nondet commit = Set(false, true).oneOf()
    val before = List(headTip, tagTip, trackingTip, indexTip)
    val selected = if (badAlias) 0 else 3
    val allowed = if (operation == "create") indexTip == 0
      else if (operation == "update") indexTip != 0
      else indexTip != 0 and seen == indexTip
    val performed = if (operation == "create") before[selected] == 0
      else if (operation == "update") before[selected] != 0
      else before[selected] != 0 and (badGuard or seen == before[selected])
    val value = if (operation == "delete") 0 else target
    val publish = performed and commit and (not(fault) or badAtomic)
    val expected = if (allowed and commit and not(fault)) before.replaceAt(3, value) else before
    val actual = if (publish) before.replaceAt(selected, value) else before
    val roots = if (badRoot) actual.slice(0, 3) else actual
    val marked = reachable(roots).union(if (badRelease) closure(indexTip) else Set())
    all {
      not(checked), checked' = true, checkedSite' = "index",
      actualRefs' = actual, expectedRefs' = expected,
      actualObjects' = marked, expectedObjects' = retained(expected),
      actualStaged' = publish, expectedStaged' = (allowed and commit and not(fault)),
      actualInventory' = if (badInventory) actual else actual.slice(0, 3),
      expectedInventory' = expected.slice(0, 3),
      actualRemoteBlocked' = (actual[2] != 0 or (badRemote and actual[3] != 0)),
      expectedRemoteBlocked' = expected[2] != 0,
      actualEdgeAllowed' = false, expectedEdgeAllowed' = false,
    }
  }
  action edgeScenario(badKind: bool): bool = {
    nondet edge = Set("error-node", "error-datum").oneOf()
    nondet target = Set("plain-datum", "error-datum", "node", "absent").oneOf()
    nondet site = Set("write", "read", "integrity", "gc", "compact", "apply", "import").oneOf()
    val datum = target == "plain-datum" or target == "error-datum"
    val allowed = datum and (edge == "error-datum" or target == "error-datum" or badKind)
    all {
      not(checked), checked' = true, checkedSite' = site,
      actualRefs' = List(), expectedRefs' = List(),
      actualObjects' = Set(), expectedObjects' = Set(),
      actualStaged' = false, expectedStaged' = false,
      actualInventory' = List(), expectedInventory' = List(),
      actualRemoteBlocked' = false, expectedRemoteBlocked' = false,
      actualEdgeAllowed' = allowed,
      expectedEdgeAllowed' = if (edge == "error-node") target == "error-datum" else datum,
    }
  }
  action step = any {
    indexScenario(false, false, false, false, false, false, false),
    edgeScenario(false),
  }
  val namespaceIsolation = actualRefs == expectedRefs
  val exactRetentionAndRelease = actualObjects == expectedObjects
  val atomicWrites = actualStaged == expectedStaged
  val inventoryIsolation = actualInventory == expectedInventory
  val namedRemoteIsolation = actualRemoteBlocked == expectedRemoteBlocked
  val targetKindValidation = actualEdgeAllowed == expectedEdgeAllowed
  val safety = namespaceIsolation and exactRetentionAndRelease and atomicWrites and
    inventoryIsolation and namedRemoteIsolation and targetKindValidation

  action badIgnoredIndexRoot = indexScenario(true, false, false, false, false, false, false)
  action badRetainedDeletedIndex = indexScenario(false, true, false, false, false, false, false)
  action badNamespaceAlias = indexScenario(false, false, true, false, false, false, false)
  action badLostExpectedGuard = indexScenario(false, false, false, true, false, false, false)
  action badPartialPublish = indexScenario(false, false, false, false, true, false, false)
  action badIndexInventory = indexScenario(false, false, false, false, false, true, false)
  action badIndexRemoteGuard = indexScenario(false, false, false, false, false, false, true)
  action badErrorTargetKind = edgeScenario(true)
}
