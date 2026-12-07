// Native receipt administration design, BEFORE implementation.
// Two operation IDs; tokens 1/2 abstract distinct valid exact DMLP v1 values,
// 0 is absence, 3 is malformed persisted metadata. One serialized writer and
// one independent read snapshot. Immutable graph closure validation/publication
// is assumed; this model checks metadata ordering, poisoning and rollback only.
// Tokens are values, not generations: identical delete/recreate ABA is allowed.
// No liveness claim: callers must quiesce ambiguous in-flight pushes before prune.
module push_receipt_pruning_design {
  pure val ids = Set("op", "other")
  pure val valid = Set(1, 2)
  type Rows = str -> int
  type Repo = { rows: Rows, head: int, objects: Set[int] }
  type Writer = { open: bool, rows: Rows, poisoned: bool }
  type Event = { op: str, id: str, expected: int, status: str, value: int,
    before: Repo, writerBefore: Writer, view: Rows }
  pure val emptyRows = Map("op" -> 0, "other" -> 0)
  pure val empty: Repo = { rows: emptyRows, head: 0, objects: Set() }
  pure val closed: Writer = { open: false, rows: emptyRows, poisoned: false }
  var repo: Repo
  var writer: Writer
  var reader: Rows
  var reading: bool
  var event: Event
  action init = {
    nondet initial = Set(0, 1, 3).oneOf()
    all {
      repo' = { ...empty, rows: Map("op" -> initial, "other" -> 2) },
      writer' = closed, reader' = emptyRows, reading' = false,
      event' = { op: "init", id: "op", expected: 0, status: "ok", value: 0,
        before: empty, writerBefore: closed, view: emptyRows },
    }
  }
  action record(op: str, id: str, expected: int, status: str, value: int,
      view: Rows, updated: Repo, nextWriter: Writer): bool = all {
    repo' = updated, writer' = nextWriter, reader' = reader, reading' = reading,
    event' = { op: op, id: id, expected: expected, status: status, value: value,
      before: repo, writerBefore: writer, view: view },
  }
  pure def status(token: int): str = if (token == 0) "not_found"
    else if (token == 3) "integrity_error" else "ok"
  action begin = all {
    not(writer.open),
    record("begin", "op", 0, "ok", 0, repo.rows, repo,
      { open: true, rows: repo.rows, poisoned: false }),
  }
  action readBegin = all {
    not(reading), repo' = repo, writer' = writer, reader' = repo.rows, reading' = true,
    event' = { op: "snapshot", id: "op", expected: 0, status: "ok", value: 0,
      before: repo, writerBefore: writer, view: repo.rows },
  }
  action readEnd = all {
    reading, repo' = repo, writer' = writer, reader' = emptyRows, reading' = false,
    event' = { op: "close", id: "op", expected: 0, status: "ok", value: 0,
      before: repo, writerBefore: writer, view: reader },
  }
  action inspectReceipt(id: str, ownWrites: bool): bool = {
    val view = if (ownWrites) writer.rows else reader
    val result = status(view.get(id))
    all { if (ownWrites) writer.open else reading,
      record("get", id, 0, result, if (result == "ok") view.get(id) else 0,
        view, repo, writer),
    }
  }
  action list(ownWrites: bool): bool = {
    val view = if (ownWrites) writer.rows else reader
    val result = if (ids.exists(id => view.get(id) == 3)) "integrity_error" else "ok"
    all { if (ownWrites) writer.open else reading,
      record("list", "op", 0, result, 0, view, repo, writer),
    }
  }
  action prune(id: str, expected: int, fault: bool): bool = {
    val actual = writer.rows.get(id)
    val result = if (writer.poisoned) "invalid_state"
      else if (not(valid.contains(expected))) "invalid_argument"
      else if (actual == 0) "not_found" else if (actual == 3) "integrity_error"
      else if (actual != expected) "invalid_state"
      else if (fault) "storage_error" else "ok"
    all { writer.open,
      record("prune", id, expected, result, 0, writer.rows, repo,
        { ...writer, rows: if (result == "ok") writer.rows.set(id, 0) else writer.rows,
          poisoned: writer.poisoned or result != "ok" }),
    }
  }
  action commit(fault: bool): bool = {
    val result = if (writer.poisoned) "invalid_state" else if (fault) "storage_error" else "ok"
    all { writer.open,
      record("commit", "op", 0, result, 0, writer.rows,
        if (result == "ok") { ...repo, rows: writer.rows } else repo, closed),
    }
  }
  action abort = all { writer.open,
    record("abort", "op", 0, "ok", 0, writer.rows, repo, closed),
  }
  action publish(id: str, token: int): bool = {
    val actual = repo.rows.get(id)
    val matches = actual == token
    // Intent 1 requires absent head; intent 2 requires head 1. Retry consults
    // its exact retained receipt before current head/objects, even after GC.
    val result = if (actual == 3) "integrity_error"
      else if (matches) "ok" else if (actual != 0) "invalid_state"
      else if (repo.head != token - 1) "invalid_state" else "ok"
    val updated = if (result != "ok" or matches) repo else { ...repo,
      rows: repo.rows.set(id, token), head: token, objects: repo.objects.union(Set(token)) }
    all { not(writer.open), record("publish", id, token, result, 0, repo.rows, updated, writer) }
  }
  action moveHead(tip: int): bool = all { not(writer.open),
    record("move", "op", tip, "ok", 0, repo.rows, { ...repo, head: tip }, writer),
  }
  action gc = all { not(writer.open),
    record("gc", "op", 0, "ok", 0, repo.rows,
      { ...repo, objects: repo.objects.intersect(Set(repo.head)) }, writer),
  }
  action step = any {
    nondet id = ids.oneOf()
    nondet token = Set(0, 1, 2, 3).oneOf()
    nondet fault = Set(false, true).oneOf()
    nondet ownWrites = Set(false, true).oneOf()
    any { begin, readBegin, readEnd, inspectReceipt(id, ownWrites), list(ownWrites),
      prune(id, token, fault), commit(fault), abort,
      all { valid.contains(token), publish(id, token) },
      all { token != 3, moveHead(token) }, gc },
  }
  val before = event.before
  val oldWriter = event.writerBefore
  val readOnly = not(Set("get", "list", "snapshot", "close").contains(event.op)) or
    (repo == before and writer == oldWriter)
  val exactRead = event.op != "get" or event.status == status(event.view.get(event.id)) and
    event.value == (if (event.status == "ok") event.view.get(event.id) else 0)
  val exactList = event.op != "list" or event.status ==
    (if (ids.exists(id => event.view.get(id) == 3)) "integrity_error" else "ok")
  val guardedPrune = event.op != "prune" or all {
    repo == before,
    if (event.status == "ok") all {
      valid.contains(event.expected), not(oldWriter.poisoned),
      oldWriter.rows.get(event.id) == event.expected,
      writer.rows == oldWriter.rows.set(event.id, 0),
    } else writer.rows == oldWriter.rows and writer.poisoned,
  }
  val atomicCommit = event.op != "commit" or
    (if (event.status == "ok") repo == { ...before, rows: oldWriter.rows } and not(oldWriter.poisoned)
     else repo == before)
  val abortNoWrite = event.op != "abort" or repo == before
  val receiptNeverRetains = event.op != "gc" or repo.objects == before.objects.intersect(Set(before.head))
  val safety = readOnly and exactRead and exactList and guardedPrune and atomicCommit and abortNoWrite and receiptNeverRetains

  observation prunedHistorical = event.op == "commit" and event.status == "ok" and
    before.rows.get("op") == 1 and repo.rows.get("op") == 0 and repo.objects == Set()
  observation snapshotAfterPrune = event.op == "get" and event.status == "ok" and
    reading and not(writer.open) and event.view == reader and
    event.view.get(event.id) != repo.rows.get(event.id)
  observation poisonedRollback = event.op == "commit" and oldWriter.poisoned and
    oldWriter.rows != before.rows and repo == before
  observation retryAfterCollection = event.op == "publish" and event.status == "ok" and
    before.rows.get(event.id) == event.expected and before.objects == Set()
  observation pruneThenNewPublication = event.op == "publish" and event.status == "ok" and
    before.rows.get(event.id) == 0 and before.head == event.expected - 1

  action controlInit = all {
    repo' = { ...empty, rows: Map("op" -> 1, "other" -> 2) },
    writer' = { open: true, rows: Map("op" -> 1, "other" -> 2), poisoned: true },
    reader' = emptyRows, reading' = false,
    event' = { op: "init", id: "op", expected: 0, status: "ok", value: 0,
      before: empty, writerBefore: closed, view: emptyRows },
  }
  action badPrune = record("prune", "op", 2, "ok", 0, writer.rows, repo,
    { ...writer, rows: writer.rows.set("op", 0) })
  action badCommit = record("commit", "op", 0, "ok", 0, writer.rows,
    { ...repo, rows: emptyRows }, closed)
  action badGc = record("gc", "op", 0, "ok", 0, repo.rows,
    { ...repo, objects: Set(1, 2) }, writer)
}
