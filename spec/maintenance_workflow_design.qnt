// Finite CLI maintenance ordering design, not implementation replay.
// Bounds: two object IDs, one head, one metadata bit, one destination and one
// compact attempt. Other-process writers can change the source between copy,
// validation and publication. LMDB supplies an atomic copied storage snapshot.
// Destination kinds: 0 new, 1 empty, 2 occupied, 3 source alias, 4 sync sidecar.
// Filesystem races, hostile path replacement, process crash and durability of
// directory entries are outside this model. No liveness claim is made.
module maintenance_workflow_design {
  type Contents = { objects: Set[int], head: int, metadata: bool, damaged: bool }
  type Destination = { kind: int, root: bool, contents: Contents }
  type Event = { op: str, before: Contents, beforeDestination: Destination }
  pure val empty: Contents = { objects: Set(), head: 0, metadata: false, damaged: false }
  pure val initial: Contents = { objects: Set(1, 2), head: 1, metadata: true, damaged: false }
  var source: Contents
  var destination: Destination
  var captured: Contents
  var phase: str
  var event: Event

  action init = {
    nondet kind = Set(0, 1, 2, 3, 4).oneOf()
    all {
      source' = initial,
      destination' = { kind: kind, root: kind >= 2, contents: empty },
      captured' = empty,
      phase' = "idle",
      event' = { op: "init", before: initial,
        beforeDestination: { kind: kind, root: kind >= 2, contents: empty } },
    }
  }
  action record(op: str, contents: Contents, dest: Destination, snapshot: Contents, nextPhase: str): bool = all {
    source' = contents, destination' = dest, captured' = snapshot, phase' = nextPhase,
    event' = { op: op, before: source, beforeDestination: destination },
  }
  action stats = record("stats", source, destination, captured, phase)
  action usageFailure = record("usage", source, destination, captured, phase)
  action writer = {
    nondet damaged = Set(false, true).oneOf()
    nondet metadata = Set(false, true).oneOf()
    nondet selectedHead = Set(1, 2).oneOf()
    record("writer", { objects: Set(1, 2), head: selectedHead, metadata: metadata, damaged: damaged },
      destination, captured, phase)
  }
  action releaseHead = record("release", { ...source, head: 0 }, destination, captured, phase)
  action gc = all {
    not(source.damaged),
    record("gc", { ...source, objects: if (source.head == 0) Set() else Set(source.head) }, destination, captured, phase),
  }
  action copy = all {
    phase == "idle",
    if (destination.kind <= 1)
      record("copy", source, destination, source, "copied")
    else record("reject", source, destination, captured, "rejected"),
  }
  action validate = all {
    phase == "copied",
    record("validate", source, destination, captured,
      if (captured.damaged) "rejected" else "validated"),
  }
  action publish = all {
    phase == "validated",
    record("publish", source, { ...destination, root: true, contents: captured }, captured, "published"),
  }
  action fault = all {
    Set("idle", "copied", "validated").contains(phase),
    record("fault", source, destination, captured, "rejected"),
  }
  action step = any { stats, usageFailure, writer, releaseHead, gc, copy, validate, publish, fault }

  val localCommandsPreserveSource = Set("stats", "usage", "copy", "reject", "validate", "publish", "fault")
    .contains(event.op) implies source == event.before
  val statsAreReadOnly = event.op != "stats" or destination == event.beforeDestination
  val rejectedPathsUntouched = destination.kind <= 1 or destination == event.beforeDestination
  val onlyValidatedCopyPublished = phase != "published" or
    (destination.kind <= 1 and destination.root and destination.contents == captured and not(captured.damaged))
  val noPartialPublication = destination.kind >= 2 or phase == "published" or not(destination.root)
  val compactDoesNotCollect = event.op != "publish" or destination.contents.objects == captured.objects
  val onlyExplicitGcRemovesSourceObjects = event.op == "gc" or event.op == "init" or
    event.op == "writer" or source.objects == event.before.objects
  val safety = localCommandsPreserveSource and statsAreReadOnly and rejectedPathsUntouched and
    onlyValidatedCopyPublished and noPartialPublication and compactDoesNotCollect and onlyExplicitGcRemovesSourceObjects

  // Independently runnable negative controls, each expected to violate safety.
  action badImplicitGc = record("copy", { ...source, objects: Set(source.head) },
    destination, captured, "copied")
  action badPartialPublication = record("fault", source, { ...destination, root: true }, captured, "rejected")
  action badLiveSourcePublication = record("publish", source,
    { ...destination, root: true, contents: source }, captured, "published")
  action controlInit = all {
    source' = { ...initial, metadata: false },
    destination' = { kind: 0, root: false, contents: empty },
    captured' = initial,
    phase' = "validated",
    event' = { op: "init", before: initial,
      beforeDestination: { kind: 0, root: false, contents: empty } },
  }
}
