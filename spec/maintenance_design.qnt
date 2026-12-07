// Finite core maintenance design, checked before implementation.
// Bounds: schema + metadata + two object rows, one source-handle transaction,
// one destination, two generation labels, one capacity/high-water abstraction.
// An external writer may commit while a READ snapshot remains pinned. LMDB's
// copy supplies an atomic snapshot; staged publication is modeled separately
// by maintenance_workflow_design. No hostile filesystem races, crash-durability
// or liveness claim. GC is explicit; page high-water need not shrink on GC.
module maintenance_design {
  type Contents = { rows: Set[int], schemaOk: bool, flagsOk: bool, graphOk: bool, epoch: int }
  type Event = { op: str, before: Contents, beforeSnapshot: Contents, beforeDest: Contents, beforeVisible: bool,
    success: bool, statsRows: Set[int], statsEpoch: int, envEpoch: int, beforeMode: str, hadTxn: bool }
  pure val empty: Contents = { rows: Set(), schemaOk: true, flagsOk: true, graphOk: true, epoch: 0 }
  pure val initial: Contents = { ...empty, rows: Set(1, 2, 3, 4) }
  var source: Contents
  var snapshot: Contents
  var txn: str
  var readonly: bool
  var destinationKind: int // 0 new, 1 empty, 2 occupied, 3 source alias, 4 sync sidecar
  var destination: Contents
  var visible: bool
  var sourcePages: int
  var destinationPages: int
  var event: Event
  action init = {
    nondet kind = Set(0, 1, 2, 3, 4).oneOf()
    nondet readOnlyHandle = Set(false, true).oneOf()
    all { readonly' = readOnlyHandle, source' = initial, snapshot' = empty, txn' = "none", destinationKind' = kind,
      destination' = empty, visible' = kind >= 2, sourcePages' = 8, destinationPages' = 0,
      event' = { op: "init", before: initial, beforeSnapshot: empty, beforeDest: empty, beforeVisible: kind >= 2,
        success: true, statsRows: Set(), statsEpoch: 0, envEpoch: 0, beforeMode: "none", hadTxn: false } }
  }
  action record(op: str, updated: Contents, pinned: Contents, mode: str, dest: Contents,
    root: bool, pages: int, ok: bool, rows: Set[int], epoch: int): bool = all {
    source' = updated, snapshot' = pinned, txn' = mode, readonly' = readonly, destinationKind' = destinationKind,
    destination' = dest, visible' = root, sourcePages' = sourcePages, destinationPages' = pages,
    event' = { op: op, before: source, beforeSnapshot: snapshot, beforeDest: destination, beforeVisible: visible,
      success: ok, statsRows: rows, statsEpoch: epoch, envEpoch: source.epoch, beforeMode: txn, hadTxn: txn != "none" },
  }
  action begin(mode: str): bool = all { txn == "none",
    val ok = not(readonly) or mode == "read"
    record("begin", source, if (ok) source else snapshot, if (ok) mode else txn,
      destination, visible, destinationPages, ok, Set(), 0) }
  action externalWriter = all {
    txn != "write",
    nondet detached = Set(false, true).oneOf()
    nondet schemaOk = Set(false, true).oneOf()
    nondet flagsOk = Set(false, true).oneOf()
    nondet graphOk = Set(false, true).oneOf()
    record("external", { rows: if (detached) Set(1, 2, 3, 4) else Set(1, 2, 3),
      schemaOk: schemaOk, flagsOk: flagsOk, graphOk: graphOk, epoch: 1 - source.epoch },
      snapshot, txn, destination, visible, destinationPages, true, Set(), 0)
  }
  action stats = all { txn != "none",
    record("stats", source, snapshot, txn, destination, visible, destinationPages,
      snapshot.flagsOk, if (snapshot.flagsOk) snapshot.rows else Set(), snapshot.epoch) }
  action gc = all { txn == "write", snapshot.schemaOk, snapshot.flagsOk, snapshot.graphOk,
    record("gc", source, { ...snapshot, rows: snapshot.rows.exclude(Set(4)) }, txn,
      destination, visible, destinationPages, true, Set(), 0) }
  action commit = all { txn == "write",
    record("commit", { ...snapshot, epoch: 1 - source.epoch }, empty, "none", destination,
      visible, destinationPages, true, Set(), 0) }
  action abort = all { txn != "none",
    record("abort", source, empty, "none", destination, visible, destinationPages, true, Set(), 0) }
  action compact(fault: bool): bool = {
    val ok = txn == "none" and destinationKind <= 1 and not(visible) and source.schemaOk and
      source.flagsOk and source.graphOk and not(fault)
    record("compact", source, snapshot, txn, if (ok) source else destination,
      if (ok) true else visible, if (ok) source.rows.size() + 2 else destinationPages,
      ok, Set(), 0)
  }
  action step = any { begin("read"), begin("write"), externalWriter, stats, gc, commit, abort,
    compact(false), compact(true) }
  val statsSnapshotIsolation = event.op != "stats" or not(event.success) or
    (event.statsRows == snapshot.rows and event.statsEpoch == snapshot.epoch)
  val statsEnvironmentScope = event.op != "stats" or event.envEpoch == event.before.epoch
  val statsNeverPoisonOrMutate = event.op != "stats" or
    (snapshot == event.beforeSnapshot and txn == event.beforeMode)
  val noReadonlyWrite = not(readonly) or txn != "write"
  val readOnlyPreservation = not(Set("stats", "compact", "abort", "gc").contains(event.op)) or source == event.before
  val noBusyCopy = event.op != "compact" or not(event.hadTxn) or not(event.success)
  val destinationGuards = event.op != "compact" or destinationKind <= 1 or
    (destination == event.beforeDest and visible == event.beforeVisible and not(event.success))
  val copyEquivalence = event.op != "compact" or not(event.success) or
    (visible and destination == event.before and destination.schemaOk and destination.flagsOk and destination.graphOk)
  val failureIsolation = event.op != "compact" or event.success or
    (destination == event.beforeDest and visible == event.beforeVisible)
  val gcSpaceAndData = sourcePages == 8 and
    (event.op != "gc" or snapshot.rows == event.beforeSnapshot.rows.exclude(Set(4)))
  val compactSpace = not(visible) or destinationKind >= 2 or destinationPages == destination.rows.size() + 2
  val safety = statsSnapshotIsolation and statsEnvironmentScope and statsNeverPoisonOrMutate and
    noReadonlyWrite and readOnlyPreservation and
    noBusyCopy and destinationGuards and copyEquivalence and failureIsolation and gcSpaceAndData and compactSpace

  action controlInit = all { source' = initial, snapshot' = { ...initial, rows: Set(1, 2, 3) },
    txn' = "read", readonly' = true, destinationKind' = 0, destination' = empty, visible' = false,
    sourcePages' = 8, destinationPages' = 0,
    event' = { op: "init", before: initial, beforeSnapshot: empty, beforeDest: empty, beforeVisible: false,
      success: true, statsRows: Set(), statsEpoch: 0, envEpoch: 0, beforeMode: "read", hadTxn: true } }
  action badReadonlyWrite = record("begin", source, source, "write", destination, visible,
    destinationPages, true, Set(), 0)
  action badLatestStats = record("stats", source, snapshot, txn, destination, visible,
    destinationPages, true, source.rows, source.epoch)
  action badBusyCopy = record("compact", source, snapshot, txn, source, true,
    source.rows.size() + 2, true, Set(), 0)
  action badFailedPublication = record("compact", source, snapshot, txn, source, true,
    source.rows.size() + 2, false, Set(), 0)
  action badImplicitGc = record("compact", { ...source, rows: source.rows.exclude(Set(4)) },
    snapshot, txn, destination, visible, destinationPages, false, Set(), 0)
}
