# Python porcelain API sketch

Status: Non-normative target sketch. Spike 1 implements local repository/head
foundations, snapshot inspection, DAG authoring, exact datum input, mixed-Node
collections, lossless collection/index provenance and guarded local merge. See
[Python APIs](spec/python.md#local-python-porcelain) for the implemented contract
and the [cumulative milestone handoff](python-porcelain-spike1-progress.md) for
scope, acceptance audit and evidence. Spike 2 M1 adds native local tags and
`repo.refs.tags`; its [cumulative handoff](python-porcelain-spike2-progress.md)
records the six-milestone roadmap and current evidence. M2 implements offline
head/tag tracking inspection and explicit pruning. M3 adds explicit low-level
filesystem/restricted-SSH tag transport; M4 adds explicitly negotiated executable
and typed-CAS tag synchronization/retention. M5 adds typed remote definitions and
offline lazy selectors. M6 implements guarded sync, sealed operation recovery and
full Spike 2 acceptance; the owning
[Python contract](spec/python.md#guarded-synchronization-porcelain) specifies exact
interfaces and limits. Pre-Spike 3 M3 adds first-class `Error` values and reads of
native error-terminated DAGs; the [owning contract](spec/python.md#exact-literal-datum-input)
defines canonical payloads, fallback decoding and failed-member provenance.
Pre-Spike 3 M4 adds write-through builders, local `repo.refs.index` inspection,
explicit `commit`/`fail`/`abort` and automatic error-DAG publication on unsealed
context exit; the [authoring contract](spec/python.md#literal-dag-authoring) owns
snapshot shape, retention and failure handling. Remote-operations Milestone 1 adds
[guarded remote tag deletion](spec/python.md#guarded-synchronization-porcelain)
and [CLI merge/pull](spec/cli.md#guarded-merge-and-pull), sharing the existing
porcelain merge engine. Remote-operations Milestones 2–3 add guarded force,
timestamped receipts and atomic typed batches. Milestone 4 implements
[reachable-only wire recovery and privilege-gated native maintenance](spec/incremental-sync.md#remote-native-maintenance)
in endpoints and CLI. Milestone 5 completes
[maintenance/history porcelain](spec/python.md#maintenance-and-history), read-only
repositories, and [offline state cleanup](spec/python.md#caller-state-inspection-and-cleanup).
The [remote-operations handoff](remote-ops-and-maintenance-handoff.md) records the
completed spike sequence. Execution
remains a later Spike 3 target.

## Authority boundary

This document records the agreed working sketch for the agent-facing Python
porcelain API (`daggerml`), not a stable contract. The implemented subset
is owned by [Local Python porcelain](spec/python.md#local-python-porcelain).
For other implemented behavior, see the
[Python APIs](spec/python.md), [local repository](spec/repository.md),
[objects](spec/objects.md), [records](spec/records.md),
[internal built-ins](internal-builtins.md), and [unified CLI](spec/cli.md).
For overarching architectural direction, see [design decisions](design-decisions.md).

All code snippets below are informative.

## Design boundary: porcelain vs. plumbing

- **Plumbing (`daggerml.core`)** exposes thin C primitives for debugging,
  repository repair, low-level tooling, and core replay. It enforces only basic
  storage integrity and allows arbitrary graphs (such as non-merge multi-parent
  commits).
- **Porcelain (`daggerml`)** is the API agents use to author, read, branch,
  merge, and synchronize DAGs. Semantically invalid repository states are
  unrepresentable by construction:
  - No repo-wide mutable `HEAD`.
  - No detached-HEAD commits.
  - No arbitrary multi-parent commits outside explicit `merge`.
  - No silent ref or remote overwrites.
  - Repository storage invariants and ref namespaces remain owned by the C core.

## Repositories, refs, heads, and commits

### Namespace layout

Porcelain mirrors LMDB's ref and metadata namespaces explicitly to avoid
name collisions across heads, tags, tracking refs, and remote definitions:

```text
refs/heads/<name>                 -> repo.refs.heads[name]                 # Head (mutable)
refs/tags/<name>                  -> repo.refs.tags[name]                  # Commit (immutable)
refs/index/<run_id>               -> repo.refs.index[run_id]               # Commit (WIP snapshot)
refs/remotes/<remote>/heads/<n>   -> repo.refs.remotes[remote].heads[n]    # Commit (tracking)
refs/remotes/<remote>/tags/<n>    -> repo.refs.remotes[remote].tags[n]     # Commit (tracking)
meta/remotes/<name>               -> repo.remotes[name]                    # Remote definition
```

### Opening and initial branch

- `with dml.open("./repo", create=True) as repo:` initializes a brand-new
  repository with a default `main` head pointing to the universal empty-tree
  root commit `C0 = Commit(Tree(), parents=())` (configurable via
  `default_branch="main"`, or `None` for a ref-less repository).
- Opening an existing repository with `create=True` does not recreate a
  previously deleted `main`.
- CLI `dml init` remains ref-less so pushes with `--expected absent` to freshly
  initialized peer repositories continue to work unchanged.

### `Head` vs. `Commit`

- **`Commit`** (immutable snapshot): returned by `repo.refs.index[run_id]`, `repo.refs.tags[name]`,
  `repo.refs.remotes[remote].heads[name]`, `repo.refs.remotes[remote].tags[name]`,
  and `head.parents[i]`.
  - Implements `Mapping[str, Node]` over the commit's Tree: `commit["greeting"]`
    returns a `Node`, and `list(commit)` yields the canonical DAG names in the
    Tree.
  - Exposes `.id`, `.parents` (`tuple[Commit, ...]`), and branching
    (`repo.refs.heads["exp"] = commit`).
  - Has **no `.dag()` method**, so attempting to commit onto a tag, historical
    commit, or remote tracking ref fails immediately.
- **`Head`** (mutable local branch handle): returned by `repo.refs.heads[name]`.
  - Pins the `Commit` observed at checkout and delegates read-only snapshot
    access (`head["greeting"]`, `list(head)`, `head.parents`, `head.commit`,
    `head.id`).
  - Supports standalone `dag = head.dag(name)` or `with head.dag(name) as dag:`, `del head[name]`
    (creates a child commit omitting that DAG from the Tree), and
    `head.merge(other, *, ff_only=False, strict=False)`.
  - If another handle or process advances `refs/heads/<name>` externally,
    committing on a stale `Head` raises a conflict error rather than clobbering.

### Creating, deleting, and merging

- Creating a head or tag rejects existing names (no silent overwrite):
  - `repo.refs.heads["exp"] = repo.refs.heads["main"]`
  - `repo.refs.heads["exp"] = repo.refs.heads["main"].parents[0]`
  - `repo.refs.heads["exp"] = repo.refs.tags["v0"]`
  - `repo.refs.tags["v0"] = repo.refs.heads["main"]`
- Explicit deletion uses atomic expected-ID delete:
  - `del repo.refs.heads["exp"]` / `repo.refs.heads.pop("exp")` (and
    `head.delete()` for CAS against the checked-out `head.commit`).
  - `del repo.refs.tags["v0"]` / `repo.refs.tags.pop("v0")`.
- Local `head.merge(other, *, ff_only=False, strict=False)` is implemented with
  pinned-head CAS and bounded iterative genuine-LCA traversal. The default
  `-X ours` Tree merge keeps ours on conflicts and uses all-LCAs consensus for
  criss-cross histories; `strict=True` opts into fail-closed three-way merging;
  the [owning merge contract](spec/python.md#guarded-local-merge) defines details
  and limits. Local tag creation/deletion and explicit guarded remote synchronization are
  implemented. Returned tag snapshots retain an explicit
  [tag origin](spec/python.md#tag-snapshot-origin), never inferred from their ID.

## Authoring and reading DAGs

### Informative sketch

```python
import daggerml as dml

with dml.open("./repo", create=True) as repo:
    # Create a new branch from main (or from a specific Commit such as main.parents[0])
    repo.refs.heads["exp"] = repo.refs.heads["main"]
    branch = repo.refs.heads["exp"]

    with branch.dag("greeting") as dag:
        dag["a"] = "hello"                   # named DAG binding (Node)
        b        = dag.put("world")          # anonymous Node
        dag["c"] = [dag["a"], "dml", b]      # collection of Nodes preserves member edges
        dag.commit([*dag["c"], "!"])         # child commit of branch.commit, advances branch

    # Using a DAG's result vs. inspecting its internal structure
    g = branch["greeting"]                   # Node (sub-DAG reference)
    assert g.value == ["hello", "dml", "world", "!"]

    h = branch["greeting"].dag               # Dag (named-binding scope; no .value)
    assert h["a"].value == "hello"
    assert h["c"][0].value == "hello"

    del repo.refs.heads["exp"]               # or old_tip = repo.refs.heads.pop("exp")
```

### Authoring rules

- `dag["a"] = value` puts `value` (or binds an existing `Node` without
  duplicating it) under binding name `"a"`. Reassigning `dag["a"] = other`
  updates the final exported binding `"a"` while earlier immutable nodes remain
  intact and keep full provenance.
- `head.dag(name)` is immediately active. `dag.put(value)` and assignment persist
  nodes immediately and advance a flat WIP snapshot under `dag.index_name`.
  `repo.refs.index[dag.index_name][name].dag` exposes completed bindings to sidecars;
  its unfinished root rejects value access. Anonymous and overwritten nodes remain
  GC-protected by a private envelope until publication or explicit index release.
- `dag.commit(result)` seals the DAG with `result` as its root, builds a
  1-parent child commit whose Tree preserves all other DAG entries on `branch`,
  and advances `branch` atomically under a stale-head check.
- `dag.fail(error)` publishes an error-terminated DAG; `dag.abort()` explicitly
  discards its index without moving the head. Terminal success seals the builder
  and removes its index. An uncaught `BaseException` publishes an error DAG then
  propagates; clean exit without a terminal call publishes an `InvalidStateError`
  DAG and raises. Failed automatic publication seals and retains the durable WIP
  index, including the error on writable stale-head exits. See the
  [owning lifecycle contract](spec/python.md#context-exit) for exact failure rules.
- Collections containing `Node`s (e.g. `[dag["a"], "dml", b]`) and element
  access / unpacking (`dag["c"][i]`, `*dag["c"]`, comprehensions) preserve
  per-member provenance via synchronous built-in operations.

### `Node` vs. `Dag` and cross-branch composition

- **`Node`** represents a value-bearing graph element:
  - `.value` decodes to a fresh Python value on success; a resolved native
    `NODE_ERROR` raises `DagExecutionError` carrying `.error`.
  - `.error` returns the recorded `Error` for a failed Node, otherwise `None`
    (including a successful literal `Error` value).
  - Indexing (`node[i]`, `node[key]`) and iteration (`*node`, comprehensions)
    operate on the value and yield child `Node`s with provenance.
  - `.dag` returns the underlying `Dag` for sub-DAG nodes (`None` for plain
    literal nodes).
- **`Dag`** represents internal graph structure (`Mapping[str, Node]` over
  named bindings):
  - `h["a"]` looks up named binding `"a"`; `list(h)` lists binding names.
  - `h.value` is absent (raises `AttributeError`), preventing ambiguity when a
    DAG's root value is a `MAP`.
- Cross-branch inputs (`x = repo.refs.heads["other"]["greeting"]`) are valid
  inside another branch's DAG: `NODE_SUBDAG` preserves complete computational
  provenance and GC reachability while keeping commit history linear.

## Datums and Python types

### Scalar and collection mapping

Exact types with no silent scalar coercion:

| Python input | DML datum kind | `.value` return type | Notes |
| --- | --- | --- | --- |
| `None` | `NULL` | `None` | |
| `bool` | `BOOL` | `bool` | Not accepted as `I64` |
| `int` | `I64` | `int` | Signed 64-bit range |
| `float` | `F64` | `float` | `-0.0 -> 0.0`, canonical NaN |
| `bytes` | `BYTES` | `bytes` | |
| `str` | `STRING` | `str` | NFC-canonicalized UTF-8 |
| `dml.Uri(...)` | `URI` | `dml.Uri` | Standalone type (not a `str` subclass); auto-canonicalizes on construction |
| `dml.Error(...)` | `ERROR` | `dml.Error` | Frozen standalone value; not a dict or failed Node |
| `list`, `tuple` | `LIST` | `list` | Fresh copy per `.value` read |
| `set`, `frozenset` | `SET` | `set` | Fresh copy per `.value` read |
| `dict` | `MAP` | `dict` | Fresh copy per `.value` read |

### Collection edge cases and `Node` identity

- **Duplicate canonical keys/members:** Rejected on write (matching the C core),
  including NFC-equivalent strings or distinct `Node`s holding the same datum
  ID.
- **Python equality/hashability mismatches:** DML treats `BOOL(True)`,
  `I64(1)`, and `F64(1.0)` as distinct datums and allows `LIST`/`SET`/`MAP`
  values inside `SET`s or as `MAP` keys.
  - `.value` raises loudly rather than silently dropping colliding or unhashable
    entries.
  - `Node`-level iteration (`iter(node)`, `node.items()`) provides lossless
    access to every valid DML `SET`/`MAP`.
  - Explicit `dml.Map(...)` and `dml.Set(...)` constructors support authoring
    collections with unhashable or Python-colliding keys/members.
- **`Node` equality and hashing:** `Node` never equals a raw Python value
  (`node.value == ...`). `Node` is hashable so set and dict literals containing
  nodes (`{dag["a"], b}`, `{dag["a"]: 1}`) work directly.

### Error values and failed Nodes

`Error(type, message, traceback="", cause=None, context=None)` and
`Error.from_exception(exc)` create first-class data, not a failed DAG. Native
`NODE_ERROR` DAGs can be inspected through `.error` and `.dag`; their value-level
operations raise `DagExecutionError`. Binding/putting failed Nodes preserves their
provenance, and collections decode their ERROR datums as data. Projecting a failed
member preserves its failure, while `dag.commit(failed_node)` rejects without
publication. See the [implemented read contract](spec/python.md#read-only-graph-values)
and [collection contract](spec/python.md#collection-and-projection-provenance).
Use `dag.fail(error)` for control-flow failure or `dag.abort()` for explicit discard;
these are separate from committing a literal `Error` value.

## Remotes and sync

### Informative sketch

```python
with dml.open("./repo") as repo:
    # Named remote definitions (no silent overwrite; runtime/credential options stay external)
    repo.remotes["origin"] = dml.SshRemote(host="dml-peer")
    origin = repo.remotes["origin"]

    # Implemented M5: lazy remote-ref selectors, no endpoint IO or observed ID.
    main = origin.refs.heads["main"]
    release = origin.refs.tags["v0"]

    # Implemented M6: explicit IO, tracking-only fetch, no implicit local adoption.
    repo.remotes.fetch()                                           # fetch all remotes
    origin.fetch()                                                 # fetch all heads & tags from origin
    origin.refs.heads["main"].fetch(commit=None)                   # optional exact commit= pin
    origin.refs.tags["v0"].fetch(commit=None)                      # lands in repo.refs.remotes["origin"].tags["v0"]

    # Adopt fetched remote tag or head offline after inspection
    repo.refs.tags["v0"] = repo.refs.remotes["origin"].tags["v0"]
    repo.refs.heads["main"].merge(repo.refs.remotes["origin"].heads["main"], ff_only=True)

    # Pull = fetch + guarded merge into local Head (ff_only=True by default)
    origin.pull(repo.refs.heads["main"])

    # Push head (guarded by local tracking ref) or tag (requires absent on remote)
    origin.push(repo.refs.heads["main"])
    origin.push(repo.refs.tags["v0"])

    # Guarded remote deletion (uses only the same-kind local tracking guard)
    del origin.refs.heads["old"]
    del origin.refs.tags["v0"]
```

### Sync rules

- **Named remotes (`repo.remotes`):** Typed target descriptors
  (`FilesystemRemote`, `SshRemote`, `S3Remote`, `PluginRemote`) validated by
  `daggerml.remotes`. Credentials and runtime options (`timeout`, `ssh_config`,
  `manifest_cache`, `piece_budget`, `runtime_options`) stay strictly external
  (call kwargs or in-memory `origin.with_options(...)`). Removing or retargeting
  requires explicit tracking-ref pruning.
- **Push guards & tracking advancement:** `origin.push(head)` uses local
  `repo.refs.remotes["origin"].heads[name]` (or absent) as its sole `expected`
  guard—no manual `expected=` override is exposed in porcelain. On confirmed
  acknowledgment (never on `outcome_unknown`), the local tracking ref advances
  to the pushed commit. Tag pushes always require the remote tag to be absent.
- **Guarded force push:** `origin.push(head, force=True)` and `.prepare(...)`
  use the existing tracking head as the sole exact lease; tags and absent leases
  reject. Ancestry is relaxed, not structural validation or CAS. See the
  [implemented contract](spec/python.md#guarded-synchronization-porcelain).
- **Receipt administration:** `repo.receipts` / `origin.receipts` expose copied
  timestamped inspection, exact-token pruning and `.prune_older_than("7d")`.
  Automatic expiry remains opt-in and disabled by default; the
  [expiry contract](spec/incremental-sync.md#guarded-force-push-and-receipt-expiry)
  owns retention and ambiguous-recovery consequences.
- **Tracking-first fetch:** Fetching heads or tags updates only
  `repo.refs.remotes[remote].heads[name]` or
  `repo.refs.remotes[remote].tags[name]`—never local `repo.refs.heads` or
  `repo.refs.tags`. Local adoption happens offline afterward.
- **Pull:** `origin.pull(head, *, ff_only=True, strict=False)` fetches the remote
  head into tracking and applies it to `head` (fast-forward only by default; on
  divergence, leaves tracking updated so the caller explicitly merges).
  `ff_only=False` allows the default `-X ours` merge; `strict=True` forwards the
  opt-in fail-closed policy to [Head.merge](spec/python.md#guarded-local-merge).
- **Remote deletion:** Explicit `del origin.refs.heads[name]` or `.tags[name]`
  uses only the existing same-kind local tracking ID as its exact guard. It
  preserves local refs/tracking and all other remote refs, objects and receipts;
  no force, automatic retry or guard override is exposed.
- **Resumable state & `outcome_unknown`:** By default, `push`/`fetch` uses an
  auto-generated `operation_id` and a temporary state directory that is removed
  on definite success or definite pre-mutation failure. On `OutcomeUnknownError`
  (or `PausedError`), the state directory is preserved and exposed via
  `err.operation` (`.state_path`, `.lookup()`, `.resume()`). Callers needing
  explicit cross-process state can still pass `state=` or use
  `origin.prepare(...)` and `dml.SyncOperation.load(state)`.

Current remote-operations additions: bulk fetch returns kind/name-preserving maps
and advances all selected tracking refs atomically. `origin.push([head1, head2, tag])`
and `origin.update(push=..., force=..., delete=...)` use one atomic remote batch
and one resumable operation; deletes retain local tracking observations.
Lookup returns historical IDs without tracking mutation, while resume requires
the original open Repository or explicit same-physical attachment.
Filesystem self-sync and already-open filesystem targets reject rather than opening
a second native handle. Exact state ownership, errors, options, definition races
and repeated-resume limits belong to the
[implemented contract](spec/python.md#syncoperation-state-and-recovery).

## Maintenance and state administration

The implemented [maintenance contract](spec/python.md#maintenance-and-history)
provides `repo.stats()`, `repo.check()`, atomic `repo.gc()`, validated
`repo.compact(destination)`, deterministic `repo.log(start)` / `commit.history()`,
and explicit receipt/staging administration. Frozen reports detach observations
from native handle lifetime. `dml.open(path, read_only=True)` rejects mutation,
including remote sync/maintenance writes, while allowing inspection and compact
copies. Remote GC preserves the distinction between atomic native collection and
CAS token/quiescence-guarded sweeps; server privileges remain default-off.

`dml.inspect_state(path)` and exact-token `dml.cleanup_state(...)` administer
single/batch caller state separately from staging. `operation.discard()` uses the
same discipline. Completed/proven pre-mutation failures are default-cleanable;
paused/unknown outcomes require explicit acknowledgement. Foreign/corrupt state
blocks cleanup, and no administration path retries remote work. See the
[owning state contract](spec/python.md#caller-state-inspection-and-cleanup).

## Implementation prerequisites and open areas

### Core and runtime additions needed for full sketch coverage

- **C core:**
  - Local tags are implemented; see [local tags](spec/repository.md#local-tags)
    for create-only refs, retention, accounting and the commit-ID transfer boundary.
  - Typed head/tag tracking and guarded already-local advancement are implemented
    in M2; see [tracking refs](spec/repository.md#tracking-refs) and
    [offline tracking snapshots](spec/python.md#offline-tracking-snapshots).
    They do not infer network acknowledgment; M6 establishes confirmed ACK before
    guarded local tracking advancement.
  - M3 implements explicit low-level filesystem/restricted-SSH tag push/fetch;
    see [typed native transport](spec/incremental-sync.md#explicit-native-tag-identity-and-compatibility).
    M4 adds explicitly negotiated executable/CAS tags and full CAS tag/receipt
    retention. M5 adds [typed remote definitions and lazy selectors](spec/python.md#typed-remote-definitions-and-lazy-selectors);
    M6 adds [guarded synchronization and recovery](spec/python.md#guarded-synchronization-porcelain).
- **Other sketch operations:** Spike 1's collection constructors and projections
  are implemented as [ordinary native sub-DAG profiles](spec/python.md#collection-and-projection-provenance)
  without `daggerml.builtin` changes or its prototype collection caps. This does
  not install general evaluation, execution adapters or `func` authoring.

### Deferred to subsequent design spikes

- `func` authoring, composition, closures, reuse/selections, versioning, and
  execution adapters.
- Node/DAG provenance inspection API.
