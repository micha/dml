// Independent contract verdicts for application-level executable adapters.
// Opaque testrepo checks transport; testcas also runs native closure validation.
module remote_adapter_rules {
  type Attempt = { backend: str, mode: str, setup: str, status: str, root: str, paused: str,
    head: str, tracking: str, private: str, nativeUnchanged: bool, remoteUnchanged: bool,
    recovery: str, collision: str, lookupPayload: int, batches: int, scalars: int, scalarPieceProbes: int,
    puts: int, publications: int, batchBound: bool, ordered: bool, largeBatch: bool,
    safeArgv: bool, childrenReaped: bool, runtimeNotSaved: bool, listed: List[str],
    listedCount: int, listedBytes: int, sourceHeadsBytes: int, listedExact: bool, integrity: bool }
  type Observation = { attempts: List[Attempt] }
  pure val common = List("workflow", "scalar-only", "badcap", "noise", "oversized", "duplicate", "timeout", "crash-before",
    "crash-before-publish", "crash-after-publish", "bad-publish-reply", "close-noise", "close-nonzero",
    "close-error", "publish-transport-error", "publish-protocol-error", "publish-rejected-close-nonzero", "write-rejected",
    "short-batch", "fetch-lying-get", "fetch-truncate", "batch-order", "batch-bound", "missing-executable", "invalid-backend", "invalid-options", "timer-failure")
  pure val unknown = Set("crash-before-publish", "crash-after-publish", "bad-publish-reply", "close-noise", "close-nonzero",
    "close-error", "publish-transport-error", "publish-protocol-error", "publish-rejected-close-nonzero", "conflict-close-nonzero")
  pure val notCommitted = Set("crash-before-publish", "publish-rejected-close-nonzero", "conflict-close-nonzero")
  pure val flows = Set("workflow")
  pure val fetches = Set("fetch-lying-get", "fetch-truncate")
  pure def modes(backend: str): List[str] = if (backend == "testrepo") common.append("list-heads").append("list-heads-large").append("list-heads-invalid-bounds").append("list-heads-over-limit").append("list-heads-unsupported")
    else common.append("lying-head").append("cas-conflict").append("conflict-close-nonzero")
  pure def verdict(a: Attempt): str = {
    val flow = flows.contains(a.mode)
    val ambiguous = unknown.contains(a.mode)
    val committed = ambiguous and not(notCommitted.contains(a.mode))
    val publication = ambiguous or Set("write-rejected", "cas-conflict").contains(a.mode)
    val expectedStatus = if (flow or Set("list-heads", "list-heads-large", "batch-order").contains(a.mode)) "ok"
      else if (ambiguous) "outcome_unknown" else if (a.mode == "write-rejected") "write_rejected"
      else if (a.mode == "cas-conflict") "conflict" else if (a.mode == "lying-head") "integrity_error"
      else if (Set("batch-bound", "list-heads-invalid-bounds").contains(a.mode)) "invalid_bounds" else if (Set("invalid-backend", "invalid-options").contains(a.mode)) "invalid_argument"
      else if (Set("list-heads-unsupported", "scalar-only", "badcap").contains(a.mode)) "unsupported_profile" else "transport_error"
    val expectedPuts = if (flow) (if (a.backend == "testcas") 2 else 13)
      else if (publication) (if (a.backend == "testcas") 1 else 11)
      else if (a.mode == "short-batch" and a.backend == "testrepo") 1 else 0
    val expectedPublications = if (flow) 2 else if (publication) 1 else 0
    if (not(Set("testrepo", "testcas").contains(a.backend)) or not(modes(a.backend).indices().exists(i => modes(a.backend)[i] == a.mode))) "unknown-case"
    else if (a.setup != "ok") "fixture"
    else if (a.status != expectedStatus or a.root != (if (flow) "merge" else "")) "outcome"
    else if (a.paused != (if (flow) "paused" else "unobserved")) "new-process-resume"
    else if (a.head != (if (flow) "next" else if (committed or fetches.contains(a.mode)) "merge" else "base")) "head-publication"
    else if (a.private != "base" or a.tracking != (if (flow) "next" else "not_found") or a.nativeUnchanged == flow or not(a.integrity)) "native-fetch-atomicity"
    else if (a.puts != expectedPuts or a.publications != expectedPublications) "staging-or-publication-retry"
    else if (a.remoteUnchanged != (expectedPuts == 0)) "unexpected-remote-mutation"
    else if (a.recovery != (if (flow or committed) "ok" else if (ambiguous) "not_found" else "unobserved") or
             a.collision != (if (flow) "invalid_state" else "unobserved") or a.lookupPayload != 0) "exact-historical-receipt"
    else if (not(a.batchBound) or not(a.ordered)) "bounded-ordered-batch"
    else if ((a.batches > 0) != (flow or (publication and a.backend == "testrepo") or
      Set("short-batch", "batch-order").contains(a.mode) or (a.backend == "testcas" and a.mode == "lying-head"))) "batch-negotiation"
    else if (a.scalarPieceProbes != 0) "scalar-piece-probe"
    else if (a.largeBatch != (a.mode == "batch-order") or a.mode == "batch-order" and a.batches != 1) "batch-frame-size"
    else if (a.listed != (if (a.mode == "list-heads") List("review:base") else List())) "head-enumeration"
    else if (not(a.listedExact) or a.listedCount != (if (a.mode == "list-heads-large") 8193 else 0)) "exact-large-heads"
    else if (a.mode == "list-heads-large" and not(a.listedBytes > 1048576 and a.listedBytes <= 10485760 and a.sourceHeadsBytes == a.listedBytes)) "head-reply-bound"
    else if (a.mode != "list-heads-large" and a.listedBytes != 0 or Set("list-heads-invalid-bounds", "list-heads-over-limit").contains(a.mode) and a.sourceHeadsBytes <= 10485760) "head-overflow-fixture"
    else if (not(a.safeArgv) or not(a.childrenReaped)) "subprocess-boundary"
    else if (not(a.runtimeNotSaved)) "persisted-runtime-options"
    else "pass"
  }
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) => out.append(verdict(a)))
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val backends = List("testrepo", "testcas")
    e.length() == 2 and v.length() == 2 and backends.indices().forall(i =>
      e[i].attempts.length() == modes(backends[i]).length() and e[i].attempts.indices().forall(j =>
        e[i].attempts[j].backend == backends[i] and e[i].attempts[j].mode == modes(backends[i])[j]))
  }
  pure val controlsPass = {
    val rejected: Attempt = { backend: "testrepo", mode: "badcap", setup: "ok", status: "unsupported_profile", root: "", paused: "unobserved",
      head: "base", tracking: "not_found", private: "base", nativeUnchanged: true, remoteUnchanged: true,
      recovery: "unobserved", collision: "unobserved", lookupPayload: 0, batches: 0, scalars: 0, scalarPieceProbes: 0,
      puts: 0, publications: 0, batchBound: true, ordered: true, largeBatch: false,
      safeArgv: true, childrenReaped: true, runtimeNotSaved: true, listed: List(),
      listedCount: 0, listedBytes: 0, sourceHeadsBytes: 0, listedExact: true, integrity: true }
    val published: Attempt = { ...rejected, mode: "crash-after-publish", status: "outcome_unknown",
      head: "merge", remoteUnchanged: false, recovery: "ok", puts: 11, publications: 1, batches: 1 }
    val fetched: Attempt = { ...rejected, mode: "fetch-truncate", status: "transport_error", head: "merge" }
    val workflow: Attempt = { ...rejected, mode: "workflow", status: "ok", root: "merge", paused: "paused",
      head: "next", tracking: "next", nativeUnchanged: false, remoteUnchanged: false,
      recovery: "ok", collision: "invalid_state", puts: 13, publications: 2, batches: 1 }
    val scalarOnly: Attempt = { ...rejected, mode: "scalar-only" }
    val heads: Attempt = { ...rejected, mode: "list-heads-large", status: "ok", listedCount: 8193,
      listedBytes: 1360000, sourceHeadsBytes: 1360000 }
    val bounds: Attempt = { ...rejected, mode: "list-heads-invalid-bounds", status: "invalid_bounds", sourceHeadsBytes: 10879000 }
    val wire: Attempt = { ...rejected, mode: "list-heads-over-limit", status: "transport_error", sourceHeadsBytes: 10879000 }
    all {
      verdictAccepted(verdict(heads)), verdictAccepted(verdict(bounds)), verdictAccepted(verdict(wire)),
      not(verdictAccepted(verdict({ ...heads, status: "transport_error" }))),
      not(verdictAccepted(verdict({ ...heads, listedCount: 8192 }))),
      not(verdictAccepted(verdict({ ...heads, listedExact: false }))),
      not(verdictAccepted(verdict({ ...heads, listedBytes: 1048576, sourceHeadsBytes: 1048576 }))),
      not(verdictAccepted(verdict({ ...heads, listedBytes: 10485761, sourceHeadsBytes: 10485761 }))),
      not(verdictAccepted(verdict({ ...bounds, status: "transport_error" }))),
      not(verdictAccepted(verdict({ ...bounds, sourceHeadsBytes: 10485760 }))),
      not(verdictAccepted(verdict({ ...bounds, childrenReaped: false }))),
      not(verdictAccepted(verdict({ ...wire, status: "ok" }))),
      not(verdictAccepted(verdict({ ...wire, sourceHeadsBytes: 10485760 }))),
      not(verdictAccepted(verdict({ ...wire, childrenReaped: false }))),
      verdictAccepted(verdict(rejected)), verdictAccepted(verdict(published)), verdictAccepted(verdict(fetched)),
      Set("testrepo", "testcas").forall(backend => all {
        verdictAccepted(verdict({ ...workflow, backend: backend, puts: if (backend == "testcas") 2 else 13 })),
        verdictAccepted(verdict({ ...scalarOnly, backend: backend })),
        not(verdictAccepted(verdict({ ...workflow, backend: backend, puts: if (backend == "testcas") 2 else 13, scalarPieceProbes: 1 }))),
        not(verdictAccepted(verdict({ ...scalarOnly, backend: backend, scalarPieceProbes: 1 }))),
        not(verdictAccepted(verdict({ ...scalarOnly, backend: backend, batches: 1 }))),
      }),
      not(verdictAccepted(verdict({ ...rejected, puts: 1 }))),
      verdictAccepted(verdict({ ...published, backend: "testcas", puts: 1, batches: 0 })),
      not(verdictAccepted(verdict({ ...published, backend: "testcas", puts: 1, batches: 1 }))),
      not(verdictAccepted(verdict({ ...published, backend: "testcas", puts: 2, batches: 0 }))),
      not(verdictAccepted(verdict({ ...published, status: "transport_error" }))),
      not(verdictAccepted(verdict({ ...published, publications: 2 }))),
      not(verdictAccepted(verdict({ ...published, recovery: "not_found" }))),
      not(verdictAccepted(verdict({ ...fetched, nativeUnchanged: false }))),
      not(verdictAccepted(verdict({ ...fetched, tracking: "merge" }))),
      not(verdictAccepted(verdict({ ...rejected, batchBound: false }))),
      not(verdictAccepted(verdict({ ...rejected, ordered: false }))),
      not(verdictAccepted(verdict({ ...rejected, childrenReaped: false }))),
      not(verdictAccepted(verdict({ ...rejected, runtimeNotSaved: false }))),
    }
  }
}
