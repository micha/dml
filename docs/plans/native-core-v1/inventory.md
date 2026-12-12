# Live contract and semantic ownership inventory

Status: M00 source inventory at
`0de22dcc1abc072874ecb4647186e5ebefc08e6c`.

## Authority boundary

This document assigns every live project-owned version family, codec and
semantic producer/consumer to a successor. It describes the **starting sources**,
not target behavior. [Architecture](architecture.md) owns target shapes;
[as-built specs](../../spec/README.md) own implemented contracts. Source paths
below are relative to the repository; Python module names abbreviate
`python/daggerml/`. Tests are independent consumers, not production authorities.
Archives and generated build trees are excluded.

## Inventory method and coverage

Inspect maintained `include/`, `src/`, `python/`, `adapters/` and `examples/`
with `git ls-files` (plus the intended new M00 harness). Search binary magic,
version/schema constants, `-vN`, `/vN`, `@N`, dynamically assembled profile names,
JSON field sets and codecs; follow imports/call sites rather than treating string
matches as the complete inventory. Search `tests/` and `spec/` for independent
formats, schema fixtures and builtin implementation identities. Do not scan
`build/`, adapter build products, bytecode or historical audits as live sources.
Both teammates separately checked the native/header/build boundary; the liaison
traced Python formats, endpoint calls and example roles. M30 repeats this method
against final sources; no expected count is a permanent API.

## Version, codec and contract ledger

| Live family / exact markers | Producer / codec authority now | Consumers that must switch together | Owner / successor |
| --- | --- | --- | --- |
| Release `0.1.0` (not a persisted-format version) | `meson.build`, `include/dml/dml.h`, `src/dml.c`; dynamic `pyproject.toml` package version | `python/dml_core.c` `core.VERSION`, CLI version, wheel metadata/provenance checks | Build/package; M00 discovery, retain release numbering |
| Record envelope `DML_RECORD_VERSION=1`; META `DML_SCHEMA_VERSION=1` | `src/record.c`, `record_internal.h`, `include/dml/record.h` | `object.c`, `object_id.c`, `repo.c`, `repo_check.c`, `transfer.c`, `transfer_file.c`, Python core decoders and independent fixture codecs | [Records](../../spec/records.md), [repository](../../spec/repository.md); M03 schema 1 |
| Public kinds META..COMMIT `1..6` only; private REF scan classification `7` | `record.h`; `repo_internal.h` private scan kind; `object.c` validated immutable bodies | `repo_check.c`, core binding constants, replay inventories, `tests/lmdb_inventory.c`, typed tracking/design fixtures | Records/repository; M03 rejects unsupported kinds without body interpretation |
| `DMLR` byte version 1, remote backend+opaque target | `repo.c` remote encode/decode | `repo_check.c`, `python/dml_core.c`, `remotes.py`, porcelain remote definition/tracking guards | [Repository named remotes](../../spec/repository.md#named-remotes); M17 semantic target codec, no DMLR rewrite |
| DMLL little-endian sole multi-root version 1 | Native reader `transfer_file.c`; Python writer `_record_stream.py`, `_sync_files.py:StreamManifest.assemble`, `_atomic_sync.py:BatchManifest.assemble` | `_incremental_files.py`, `_atomic_sync.py:split_stream`, `_incremental_sync.py`, `_object_store.py`, fixtures, C examples/importers | [Transfer](../../spec/transfer.md); M14 sole v1 atomic with manifests; M15/M16 native ownership |
| DMLM ASCII sole canonical multi-root version 1; operation/pointer kind explicit | `_incremental_files.py:Manifest/split_stream`, `_atomic_sync.py:BatchManifest/split_stream/manifest` | `_incremental_sync.py`, `_object_store.py`, `_staging_admin.py`, `_state_admin.py`, `_porcelain_batch.py`, remote adapters via endpoint, independent transport fixtures | [Incremental manifest](../../spec/incremental-sync.md#manifest-and-bounded-inventory); M14 grammar; M16 codec/capture |
| DMLP bytes 5 head/tag / 6 batch | `repo.c` receipt read/build/match/prune; `transfer_file.c` receipt import/lookup; `repo_internal.h` intents | `_push_receipts.py` offsets/projection, `_atomic_sync.py` descriptor hash/lookup, `_incremental_sync.py`, `_object_store.py`, `_porcelain_maintenance.py`, `_incremental_ssh.py`, `remote_adapter.py`, `cli.py`, core binding, native fixtures | [Receipt storage](../../spec/repository.md#push-receipt-metadata), transfer; M04 complete native/projection cutover |
| `dml-incremental-sync-v1`, `dml-incremental-tags-v1`, `dml-atomic-sync-v1` saved/wire intents | `_incremental_sync.py:validate_intent/ref_fields/save_state/load_state`, `_atomic_sync.py:validate_intent` | `_porcelain_sync.py`, `_porcelain_batch.py`, `_state_admin.py`, `_staging_admin.py`, `_push_receipts.py`, `_object_store.py` metadata receipts, `_incremental_ssh.py`, `remote_adapter.py`, `cli.py`, `examples/recorded_calls.py`, adapter fixtures | [Saved state](../../spec/incremental-sync.md#saved-state-and-explicit-resume); M18 **one atomic family**, M19 lifecycle |
| `porcelain.json` integer versions 1 scalar / 2 batch; `porcelain-seal.json` | `_porcelain_sync.py:_envelope/_save_envelope/_load_envelope`, `_porcelain_batch.py:_save/_load` | `SyncOperation`, `BatchSyncOperation`, CLI resume/load, `_state_admin.py` | [Python sync](../../spec/python.md#guarded-synchronization-porcelain); M18 folds into one intent+seal |
| Unnumbered `seal.json`, `binding.json`, attempt/ack/completed/lifecycle markers, identity SHA-256 | `_incremental_sync.py`, `_porcelain_sync.py`, `_porcelain_batch.py`; path/device/inode identity | `_state_admin.py`, `_staging_admin.py`, CLI recovery and transport tests | Incremental/Python saved state; M18 explicit v1 schemas, M19 native authority |
| `dml-cas-typed-refs-v1`, JSON integer `version:2`, optional TTL | `_object_store.py:_snapshot/_pointer`, publication/receipt copies in `_object_store.py` and `_atomic_sync.py` | All CAS push/fetch/preflight/receipt/GC methods, executable drivers and independent stores; S3 SDK adapter transports opaque bytes | [CAS shared authority](../../spec/remote-adapters.md#shared-repository-authority); M18 receipt identity, M25 metadata 1, M26 publication |
| `dml-cas-gc-v1`, exact inventory/ETag/content token | `_object_store.py` GC inspection/collection, SQLite disk inventory | `_porcelain_maintenance.py`, `cli.py`, `remote_adapter.py` bounded collection I/O, S3 list/delete adapter | [CAS GC](../../spec/incremental-sync.md#explicit-cas-garbage-collection); M28 |
| SSH fixed command/profile `dml-incremental-sync-v1`; optional typed/feature declarations and scalar fallback | `_sync_ssh.py` framing/session; `_incremental_ssh.py` `serve`, SSH endpoint; `_incremental_sync.py` capabilities/LocalEndpoint | CLI restricted `serve`, `_porcelain_remotes.py`, `_porcelain_sync.py`, `_porcelain_batch.py`, recovery/maintenance clients | [SSH framing](../../spec/incremental-sync.md#ssh-framing); M20 strict declarations/native endpoint; M21 outcomes |
| Executable `dml-remote-adapter-v1`, repository/CAS modes and optional batch/typed features | `remote_adapter.py` driver+validation; independent `adapters/dml-remote-s3/dml_remote_s3.py` SDK/framing | `_incremental_sync.py:endpoint`, `_object_store.py`, `_porcelain_remotes.py`, CLI capabilities, adapter fixtures/conformance and packaging `protocol()` | [Adapters](../../spec/remote-adapters.md); M20 strict contract, M21 shared outcome; retain SDK independence |
| `.dml-incremental-sync-v1` sidecar | `_incremental_sync.py:LocalEndpoint`, `_staging_admin.py:SIDECAR`, `src/repo.c` compact exclusion | `_state_admin.py`, local/remote cleanup, `repo_compact`, SSH/native adapter fixtures | [Layout](../../spec/incremental-sync.md#filesystem-and-restricted-ssh-layout); M15 scratch grammar, M24 administration; no pack cache |
| `dml-external-staging-admin-v1`, `dml-caller-state-admin-v1` reports/tokens | `_staging_admin.py`, `_state_admin.py`; `_sync_files.py` canonical JSON | `_remote_admin.py`, `_incremental_ssh.py`, `remote_adapter.py`, `_porcelain_maintenance.py`, CLI | [Staging](../../spec/incremental-sync.md#external-staging-administration), [caller state](../../spec/python.md#caller-state-inspection-and-cleanup); M24 |
| Canonical sorted compact ensure-ASCII JSON, duplicate handling/reserved fields | `_sync_files.py:encoded/decoded`, `remotes.py:canonical_target/_EXTERNAL`; independent adapters/SSH framing | Every intent/seal/identity/token/metadata/protocol producer and validator listed above | Adapter/Python descriptor contracts; M17 shared native authority, independent adapters retained |
| Porcelain `dml-porcelain-{list,set,map}-v1`, `dml-porcelain-{list,set,map}-get-v1`, `dml-porcelain-map-key-v1`, `dml-porcelain-wip-v1` | `_porcelain_profiles.py`, `_porcelain_builder.py`, `_porcelain_datums.py`, `_porcelain_nodes.py` | Collection/datum/provenance accessors, authoring WIP/finalization, Python tests | [Python](../../spec/python.md); M07 inspect, M08 construct, M09/M10 lifecycle |
| Canonical porcelain Error datum payload (not separately numbered) | `_porcelain_datums.py` error construction/decoding | `_porcelain.py`, `_porcelain_builder.py`, `_porcelain_nodes.py`, ERROR-as-data tests | Python profile; M08; generic native ERROR datum validity remains separate |
| `builtin-{binding,literal,literal-source,arguments,operation,trace,return}-v1` | `builtin.py` profile builders/recognizers/evaluator | `calls.py`, recorded builtin/composition/closure/ordinary examples, independent profile/workflow specs | [Builtins](../../internal-builtins.md); M11 identity simplification, M12 evaluation, M13 recording |
| `dml://builtin/{map/empty,map/insert,map/get,list/get}` with sources `dml://source/builtin/.../v1`; **map/get/v2** also executable | `builtin.py:_operation`/binding helpers | `examples/recorded_builtins.py` `SOURCES`, composition, closures, ordinary calls; builtin/closure/ordinary/live-scope specs | Builtins; M11 sole keyed getter v1; no v2 execution fallback |
| `implementation-call-closure-v1` | `calls.py` put/inspect/recorder | closure/ordinary examples and call contexts | [Implementation-bound calls](../../implementation-bound-calls.md); M13 |
| Application roles and shipped implementation selectors listed below | Each example's explicit builders/readers | Other examples import their readers; corresponding Quint workflows/README walkthroughs | Application contracts below; M11 removes historical executable identity scenarios, M29/M30 verify retained v1 roles |

## Complete semantic ownership map

This maps **all** maintained production modules, including unversioned behavior
that a marker-only search misses. A module may serve several milestones; each
packet below limits the next team's primary edit scope.

| Current sources | Domain semantics to move / native destination | What remains in host language |
| --- | --- | --- |
| `src/{encoding,record,object,object_id,text,uri,sha256,error,dml}.c` and private/public headers | Retain generic C encoding, validation, identity and errors; M01 checked dependency iteration | No Python re-decoding of dependency semantics |
| `src/{repo,repo_check,transfer,transfer_file}.c`, `repo_internal.h` | Retain C storage/atomic import; modularize receipts/refs; M02/M03/M04/M14 additions | None of repository rules |
| `python/dml_core.c`, `python/daggerml/meson.build` | Binding registration/conversion only; grow per-service method tables | Capsules, ownership/lifetimes, Python error conversion, installed module layout |
| `_porcelain.py`, `_porcelain_errors.py` | Core guards/profile rules move M01/M02/M07/M09/M10 | Public wrappers, context managers, ergonomic errors, read-only prechecks, host-value freezing |
| `_merge.py`, CLI merge/pull | M05/M06 shared graph/LCA/merge service | Options/result display only |
| `_porcelain_profiles.py`, `_porcelain_datums.py`, `_porcelain_nodes.py` | M07/M08 inspect/build/datum/Error schema, provenance | Host value conversion and immutable result wrappers |
| `_porcelain_builder.py` | M09/M10 captured bases, dependency writes/pins, WIP append/finalize/promote/abort | User callback/context/exception plumbing; no writer across user code |
| `_porcelain_maintenance.py` | M05 history, M04 receipts, M24 cleanup, M27/M28 CAS reports/policy | Frozen report wrappers and presentation |
| `_porcelain_remotes.py`, `_porcelain_tracking.py`, `remotes.py` | M01 names, M02 definition+tracking guards, M17 descriptor semantics | Lazy selectors, option conversion, explicit network invocation |
| `_porcelain_sync.py`, `_porcelain_batch.py` | M18/M19 saved state; M22/M23 sync/post-ACK integration | SyncOperation wrappers/context and presentation, no duplicate state machine |
| `builtin.py`, `calls.py` | M12/M13 exact profile/evaluation/recording/closure authority | Callback/thread/context/exception integration, not a scheduler/sandbox |
| `_record_stream.py`, `_incremental_files.py`, `_atomic_sync.py`, `_sync_files.py` | M01 dependencies, M14 grammar, M15 export, M16 inventory, M17 JSON, M18 identity; M22/M26 transfer/publication | Bounded host I/O adapter only where still necessary |
| `_incremental_sync.py` | M19 lifecycle, M20 endpoint semantics, M22 driver | Host transport selection/options; M29 removes redundant installed client grammar |
| `_push_receipts.py` | M04 inspect/digest/projection, M27 remote policy | Thin receipts/report wrappers, duration text parsing |
| `_sync_ssh.py`, `_incremental_ssh.py` | M20 semantic endpoint, M21 outcomes | Spawn, pipes, deadlines, restricted framing/allowlist and grants |
| `remote_adapter.py` | M20 validators, M21 outcome, M22 action I/O bridge | Executable discovery/spawn/framing/deadlines; no SDK dependency |
| `_object_store.py` | M25 metadata/plans, M26 publication, M27 refs/receipts, M28 GC | Bounded callback bridge, no duplicate native policy |
| `_remote_admin.py`, `_staging_admin.py`, `_state_admin.py` | M20 maintenance reply validation; M19/M24 lifecycle/tokens/OS containment | Option/report conversion and explicit user confirmation |
| `cli.py`, `__main__.py`, `__init__.py` | Remove independent names/graph/ref/state policy as owners land; M29 final grammar audit | Sole public CLI, argument parsing, presentation, exports |
| `adapters/dml-remote-s3/dml_remote_s3.py` | M20 independent protocol/JSON parity and capability update | SDK credential/runtime setup, bounded S3 get/head/put/CAS/list/delete and process I/O; no libdml requirement |
| `meson.build`, `meson.options`, `pyproject.toml`, subproject wraps/overlay, install manifests | M00 installed C discovery/checks; every boundary-changing milestone updates install/packaging audits | Build tooling only; wheels intentionally exclude C development artifacts |

### Application profile and implementation ledger

These remain application workflows, not generic storage semantics. Their exact
current v1 role structures are owned by the named application documents and
source builders/readers. M11 must remove obsolete **execution** branches, not
reinterpret arbitrary URI data as native executable types.

- `examples/lineage.h`, `handoff_request.h`, `provenance_handoff.c`,
  `transfer_example.h`, `transfer_stream.h`: `lineage-v1`, `request-v1`;
  [transfer example](../../spec/transfer.md#informative-example) and
  [process handoff](../../../tests/README.md#process-integration). M03/M04/M14
  update format/schema consumers, not application arithmetic.
- `examples/recorded_calls.py`: `recorded-{calls,sum,scale,scale-reuse,
  selected-scale-reuse}-v1`, `scale-{request,plan,publication,tracked-publication,
  result-selection,attempt,attempt-selection,attempt-adoption,intent-policy,
  request-decision,intent-definition,intent-decision,implementation-supersession,
  reuse-table,reuse-table-update,reuse-table-decision,intent-reuse-table,
  intent-reuse-table-update,intent-reuse-table-decision}-v1`,
  `requested-scale-v1`. Shipped selectors `example.sum@1`, `example.scale@1`,
  **`example.scale@2`**, and fields `v1_selection_ref/v2_selection_ref` are live,
  not exempt user data. [Recorded workflows](../../spec/recorded-scale-transfer.md)
  and `spec/recorded_*` own the application evidence. M11's application subpacket
  replaces historical execution variants with distinct current implementation
  identities and named selection slots while retaining exact input/capture and
  reuse evidence; M18 updates its saved-operation producer.
- `examples/recorded_argument_maps.py`: `argument-map-{attempt,decision,request,
  result,table,table-edit}-v1`; [argument maps](../../recorded-argument-maps.md).
  Shipped dispatch also contains `add@1`, `double@1` and **`double@2`**;
  M11's application subpacket replaces the two double versions with explicit
  current multiply-versus-add implementation identities, each v1 (the callables
  are already distinct). Retain role structures; M13 updates recording calls;
  M30 verifies no format drift.
- `examples/recorded_builtins.py`: `builtin-example-{attempt,choice,compat,
  decision,request,result}-v1`; source map includes getter v1/v2.
  [Builtins](../../internal-builtins.md); M11 removes compatibility/version-
  promotion workflows, retaining current-keyed evaluation and choice evidence.
- `examples/recorded_composition.py`: `composition-example-{attempt,composition,
  config,decision,request,result}-v1`; [composition](../../composed-node-calls.md).
  M11 updates source identity references; M12/M13 native profile calls.
- `examples/recorded_closures.py`: `closure-example-{attempt,capture-key,closure,
  decision,defaults,environment,request,result}-v1`, `scaled-sum-python-v1`;
  [closures](../../closure-bound-dependencies.md). M11 removes old getter
  execution; M13 replaces profile logic while preserving capture identity.
- `examples/recorded_ordinary_calls.py`: dynamically assembled
  `ordinary-example-{defaults,environment,capture,implementation-defaults,
  outer-request,start,finished,hit,add,add-request,add-attempt,double,
  double-request,double-attempt,double-hit}-v1`, and implementation URIs
  assembled by `_implementation_uri(kind, version)` with `MAP_SOURCES` 1/2;
  [ordinary](../../captured-ordinary-calls.md) and
  [implementation-bound](../../implementation-bound-calls.md). M11 replaces
  historical implementation variants, not closure/ordinary binding distinctions.
- `examples/recorded_{calls,argument_maps,builtins,composition,closures,
  ordinary_calls}.py` all retain application orchestration and choices. Generic
  reusable semantics only move to the corresponding service. A stored ref's
  moving value is a new application revision, **not** a historical format reader.

## Independent consumers and fixture-update packets

Retain independent bytes/oracles rather than importing the new production codec.
Each milestone searches its named family in `tests/`, `spec/`, examples and
packaging to catch newly added callers before editing.

| Family | Explicit starting consumer set |
| --- | --- |
| Schema/kinds M03 | `tests/lmdb_inventory.c`, `installed_maintenance.c`, `replay_core.py`, `replay_python_binding.py`, `local_tags.c`, `typed_tracking.c`, `native_index_error.c`, `repo_check.c`, `repo_maintenance.c`; `spec/typed_tracking_design.qnt`, `ref_rules.qnt`, `python_binding_histories.qnt`, `native_index_error_fixture.qnt`, schema hexadecimal fixtures and schema-2 rejection cases; LMDB diagram |
| Receipt M04 | `tests/installed_maintenance.c`, `incremental_transfer_boundaries.c`, `transfer_faults.c`, `fixture_streams.py`, `run_push_receipts.py`, `run_atomic_batch_core.py`, `run_atomic_sync.py`, `run_cas_tags.py`, `run_adapter_tags.py`, `test_porcelain_maintenance.py`, `test_porcelain_sync.py`, adapter native fixture; receipt/atomic/tag/expiry Quint workflows and packaging public core surface |
| Stream/manifest M14–M16 | `tests/installed_maintenance.c`, `transfer_file_boundaries.c`, `incremental_transfer_boundaries.c`, `transfer_faults.c`, `fixture_streams.py`, `native_stream_helpers.py`, `replay_core.py`, `run_incremental_protocol.py`, `run_staging_boundaries.py`, `run_cas_gc_workflow.py`; `spec/transfer_rules.qnt`, `handoff_histories.qnt`, `interpreter_dispatch.qnt`, tag/staging/state workflow fixtures; `examples/provenance_handoff.c` |
| State/descriptor M17–M19 | `tests/test_porcelain_sync.py`, `test_atomic_sync.py`, `test_state_admin.py`, `test_porcelain_remotes.py`, `run_state_cleanup.py`, `run_staging_boundaries.py`, `run_push_receipts.py`, remote/CAS adapter fixtures, `examples/recorded_calls.py`, saved-state workflow histories; packaging module manifest |
| Protocol/outcome M20–M23 | `tests/check_remote_adapter.py`, `test_remote_adapter_conformance.py`, `remote_adapter_fixture.py`, `remote_adapter_native_fixture.py`, `cli_ssh_fixture.py`, `tag_ssh_fixture.py`, `incremental_s3_bridge.py`, `run_incremental_protocol.py`, `test_remote_maintenance_transport.py`, `recorded_ssh_transport.py`, `check_packaging.py:protocol`, adapter-only unit suite and SDK loopback |
| Builtin/application M11–M13 | `spec/builtins_*.qnt`, `closure_rules.qnt`, `ordinary_rules.qnt`, `live_scope_histories.qnt`, `recorded_calls_plan_histories.qnt`, recorded implementation/version/reuse workflows and their `tests/run_*.py`; all six recorded example modules above and dependent README/walkthrough instructions |
| Packaging/discovery every public change | `tests/check_packaging.py`, `packaging_audit.py`, `test_check_packaging.py`, M00 installed-C runner/fixture, `meson.build`, `python/daggerml/meson.build`; wheel surface deliberately remains separate from C development install |

External LMDB/S3/SigV4/Python API versions, dependency release versions and
arbitrary user record values/URIs are excluded from renumbering, not from ordinary
input validation. `DMLF`/`DMLK` and packed-CAS design tokens are not live formats.
