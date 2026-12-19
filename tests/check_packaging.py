"""Build/audit wheels and check isolated installed consumers (no cloud account).

All consumer processes run outside the checkout with PYTHONPATH unset. The two
venvs deliberately cannot import each other's package. S3's real SDK loopback
uses Unix-only test wrappers; portable installed protocol checks run everywhere.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from packaging_audit import (
    CORE_METHODS, CORE_SOURCES,
    CORE_AUTHOR_METHODS, CORE_BUILTIN_METHODS, CORE_CALLS_METHODS, CORE_HISTORY_METHODS, CORE_MANIFEST_METHODS,
    CORE_MERGE_METHODS, CORE_PROFILE_METHODS, CORE_RECORD_CONSTANTS, CORE_STRUCTURED_METHODS,
    CORE_OPERATION_METHODS, CORE_ADMIN_METHODS, CORE_CAS_METHODS, CORE_ENDPOINT_METHODS, CORE_SYNC_METHODS, audit_wheel,
)

ROOT = Path(__file__).resolve().parents[1]
HELPERS = ("lmdb_inventory", "dml-remote-testrepo", "dml-remote-testcas",
           "dml-remote-testnative", "cli-ssh", "dml-test-process-tree", "admin")
# Four native 64-KiB transfer blocks per datum retain streaming boundaries while
# avoiding repeated 8-MiB payload validation through the SDK loopback in CI.
INCREMENTAL_RECORD_BYTES = 256 << 10


def require(condition, message):
    if not condition:
        raise ValueError(message)


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=True, allow_nan=False).encode("ascii")


class Checks:
    def __init__(self, logs, work):
        self.logs, self.work, self.sequence = logs, work, 0
        self.env = dict(os.environ)
        self.env.update(TMPDIR=str(work), TEMP=str(work), TMP=str(work))
        self.env.pop("PYTHONPATH", None)
        self.env.pop("PYTHONHOME", None)
        self.env.pop("VIRTUAL_ENV", None)
        # A caller's unrelated active environment must not affect pip's target.
        for key in ("PIP_TARGET", "PIP_PREFIX", "PIP_USER", "PIP_REQUIRE_VIRTUALENV"):
            self.env.pop(key, None)

    def run(self, label, command, *, cwd=None, env=None, input=None, expected=0, timeout=600):
        self.sequence += 1
        stem = self.logs / f"{self.sequence:02d}-{label}"
        command = [str(part) for part in command]
        print(f"[{label}] {subprocess.list2cmdline(command)}", flush=True)
        stem.with_suffix(".command.json").write_text(json.dumps(command) + "\n", encoding="utf-8")
        try:
            result = subprocess.run(command, cwd=cwd or self.work, env=env or self.env,
                                    input=input, capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired as error:
            stem.with_suffix(".stdout").write_bytes(error.stdout or b"")
            stem.with_suffix(".stderr").write_bytes(error.stderr or b"")
            raise
        stem.with_suffix(".stdout").write_bytes(result.stdout)
        stem.with_suffix(".stderr").write_bytes(result.stderr)
        print(result.stdout.decode("utf-8", errors="replace"), end="", flush=True)
        if result.stderr:
            print(result.stderr.decode("utf-8", errors="replace"), end="", file=sys.stderr, flush=True)
        require(result.returncode == expected,
                f"{label}: exit {result.returncode}, expected {expected}; see {stem}.*")
        return result

    def venv(self, name):
        directory = self.work / name
        # MSYS2 need not provide ensurepip. Host pip's --python can bootstrap a
        # clean venv without relying on ensurepip or exposing system packages.
        self.run(name + "-create", [sys.executable, "-I", "-m", "venv", "--without-pip", directory])
        candidates = [directory / part / executable for part in ("bin", "Scripts")
                      for executable in ("python", "python.exe")]
        python = next((path for path in candidates if path.is_file()), None)
        require(python is not None, f"cannot locate venv interpreter in {directory}")
        self.run(name + "-pip", [sys.executable, "-I", "-m", "pip", "--python", python,
                                "install", "--disable-pip-version-check", "pip"])
        return python

    def script(self, python, name):
        result = self.run(name + "-scripts-path", [python, "-I", "-c",
                          "import sysconfig; print(sysconfig.get_path('scripts'))"])
        directory = Path(os.fsdecode(result.stdout).strip())
        # CPython/MSYS2 may use bin rather than Scripts, with or without .exe.
        candidates = [directory / (name + suffix) for suffix in (".exe", "")]
        script = next((path for path in candidates if path.is_file()), None)
        require(script is not None, f"installed console script {name} not found in {directory}")
        return script


PROVENANCE = r'''
import importlib
from importlib import metadata
import json
from pathlib import Path
import sys
root = Path(sys.prefix).resolve()
for name in sys.argv[1].split(','):
    module = importlib.import_module(name)
    path = Path(module.__file__).resolve()
    if not path.is_relative_to(root):
        raise RuntimeError(f'{name} imported outside venv: {path}')
    print(json.dumps({'module': name, 'file': str(path), 'venv': str(root)}))
for missing in sys.argv[2].split(','):
    try:
        importlib.import_module(missing)
    except ModuleNotFoundError as error:
        if error.name != missing:
            raise
    else:
        raise RuntimeError(f'{missing} unexpectedly importable')
if sys.argv[3] == 'core':
    from daggerml import core
    expected_record_constants = __RECORD_CONSTANTS__
    if {name: getattr(core, name) for name in dir(core) if name.startswith('REC_')} != expected_record_constants:
        raise RuntimeError('installed record-kind constants differ from the supported public surface')
    from types import BuiltinFunctionType
    methods = {name for name in dir(core) if isinstance(getattr(core, name), BuiltinFunctionType)}
    if methods != __CORE_METHODS__:
        raise RuntimeError(f'installed native methods differ from current surface: {methods ^ __CORE_METHODS__}')
    from daggerml import _incremental_sync as sync
    forbidden = {'native_capability', 'main', 'parser', '_validate_builtin_target'} & vars(sync).keys()
    if forbidden:
        raise RuntimeError(f'redundant private client surface installed: {forbidden}')
    for name in ('name_validate', 'record_dependencies', 'txn_lookup_node',
                 'push_receipt_inspect', 'ref_updates_inspect', 'ref_updates_digest',
                 'txn_ref_read_raw', 'txn_ref_check_expected', 'txn_ref_update_expected',
                 'txn_remote_apply_expected',
                 'repo_import_file', 'repo_import_file_staged', 'txn_export_record_file', 'txn_export_file',
                 'txn_import_frames_file',
                 'repo_import_incremental_file_expected_receipt', 'repo_lookup_incremental_file_push_receipt',
                 'repo_import_file_tracking_tag', 'repo_import_incremental_file_tag_receipt',
                 'repo_lookup_incremental_file_tag_push_receipt',
                 'repo_import_file_expected_force', 'txn_push_receipt_prune_older_than',
                 'repo_apply_batch_file_receipt', 'repo_lookup_batch_push_receipt',
                 'repo_import_file_tracking_batch_remote_expected',
                 'repo_open_readonly', 'txn_stats', 'repo_compact', 'txn_tag_create',
                 'txn_tag_get', 'txn_tag_list', 'txn_tag_delete_expected',
                 'txn_tracking_ref_advance_expected', 'txn_tracking_tag_get', 'txn_tracking_tag_list',
                 'txn_tracking_tag_delete_expected', 'txn_tracking_tag_advance_expected'):
        if not hasattr(core, name):
            raise RuntimeError(f'current native stream API missing: {name}')
    for name in __MANIFEST_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native manifest API missing: {name}')
    for name in __HISTORY_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native history API missing: {name}')
    for name in __MERGE_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native merge API missing: {name}')
    for name in __PROFILE_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native profile API missing: {name}')
    for name in __STRUCTURED_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native structured API missing: {name}')
    for name in __OPERATION_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native operation API missing: {name}')
    for name in __ADMIN_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native admin API missing: {name}')
    for name in __ENDPOINT_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native endpoint API missing: {name}')
    for name in __SYNC_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native sync outcome API missing: {name}')
    session = core.sync_outcome_open()
    try:
        for event in ('mutation_attempt', 'reply_reject', 'framing', 'finish'):
            core.sync_outcome_event(session, event)
        if core.sync_outcome_info(session)['outcome'] != 'unknown':
            raise RuntimeError('installed sync outcome lost sticky uncertainty')
    finally:
        core.sync_outcome_close(session)
    core.endpoint_validate_result('gc_collect', b'{"removed":0}')
    try:
        core.endpoint_validate_capabilities('repository', b'{}')
    except core.Error as error:
        if error.args[0] != 'unsupported_profile':
            raise
    else:
        raise RuntimeError('installed endpoint accepted omitted capabilities')
    for name in __CAS_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native CAS API missing: {name}')
    cas_target = b'{"backend":"plugin","label":"installed"}'
    cas = core.cas_snapshot_open(None, None, cas_target)
    try:
        cas_info = core.cas_snapshot_info(cas)
        if cas_info['etag'] is not None or cas_info['target'] != cas_target or cas_info['packs'] != ():
            raise RuntimeError('installed native CAS identity differs')
        core.cas_snapshot_validate(cas, False, lambda *args: None, None, 8 << 20)
        if core.cas_receipt_list(cas) != b'[]':
            raise RuntimeError('installed native CAS receipt list differs')
        core.cas_admin_validate(cas_target, 2, None, None, 0, None, (1 << 64) - 1, True)
        plan = core.cas_admin_open(cas, 2, None, None, 0, None, (1 << 64) - 1, True)
        try:
            writes = []
            core.cas_admin_apply(plan, lambda: None, lambda etag, data: writes.append((etag, data)) or True)
            core.cas_admin_finish(plan, True)
            info = core.cas_admin_info(plan)
            if not info['closed'] or not info['published'] or info['unknown'] or len(writes) != 1 or writes[0][0] is not None:
                raise RuntimeError('installed native CAS administration identity differs')
            if json.loads(writes[0][1])['receipt_ttl_seconds'] != (1 << 64) - 1:
                raise RuntimeError('installed native CAS TTL width differs')
        finally:
            core.cas_admin_close(plan)
        repack = core.cas_repack_open(cas, None, None, 8 << 20)
        try:
            def no_repack_io(*args):
                raise RuntimeError('empty installed repack performed IO')
            core.cas_repack_apply(repack, no_repack_io, no_repack_io, no_repack_io, no_repack_io, no_repack_io)
            core.cas_repack_finish(repack, True)
            if core.cas_repack_info(repack) != dict(kept_packs=0, replaced_packs=0, new_packs=0,
                    attempted=False, published=False, unknown=False, terminal=True, closed=True):
                raise RuntimeError('installed native CAS repack identity differs')
        finally:
            core.cas_repack_close(repack)
        # Native GC token/report authority is available in the wheel. Keep the
        # independent installed-C consumer responsible for callback IO coverage.
        raw = cas_info['metadata']
        initialized = core.cas_snapshot_open(raw, b'"gc"', cas_target)
        try:
            gc_plan = core.cas_gc_open(initialized, False, None, 8 << 20)
        finally:
            core.cas_snapshot_close(initialized)
        try:
            page = json.dumps({'objects': [{'key': 'metadata.json', 'size': len(raw)}],
                               'continuation': None}, sort_keys=True, separators=(',', ':')).encode()
            report = json.loads(core.cas_gc_inspect(gc_plan, lambda *args: page,
                lambda *args: None, lambda packs: tuple(True for _ in packs), lambda: (raw, b'"gc"')))
            core.cas_gc_validate(report['token'].encode(), True)
            result = json.loads(core.cas_gc_collect(gc_plan, report['token'].encode(), True, 0,
                                lambda *args: page, lambda *args: None,
                                lambda packs: tuple(True for _ in packs), lambda: (raw, b'"gc"'),
                                lambda: None, lambda *args: True, lambda *args: None))
            core.cas_gc_finish(gc_plan, True)
            if result != {'metadata_etag': '"gc"', 'removed': 0, 'removed_bytes': 0}:
                raise RuntimeError('installed native CAS GC identity differs')
        finally:
            core.cas_gc_close(gc_plan)
    finally:
        core.cas_snapshot_close(cas)
    structured_value = {'z': [1, 1.0, -0.0, 5e-324], 'é': 'e\\u0301'}
    structured_expected = json.dumps(structured_value, sort_keys=True, separators=(',', ':'),
                                     ensure_ascii=True, allow_nan=False).encode('ascii')
    if core.structured_encode(structured_value) != structured_expected:
        raise RuntimeError('installed native structured bytes differ from CPython')
    if core.structured_canonicalize(structured_expected, True) != structured_expected:
        raise RuntimeError('installed native structured strict round trip differs')
    from daggerml import remotes
    from daggerml._sync_files import decoded, encoded
    if encoded(decoded(structured_expected)) != structured_expected:
        raise RuntimeError('installed structured Python consumers differ')
    if remotes.canonical_target(b'plugin', {'a': 18446744073709551616}) != b'{"a":18446744073709551616}':
        raise RuntimeError('installed remote target integer was coerced')
    try:
        core.structured_target(b'plugin', b'{"nested":{"CrEdEnTiAlS":{}}}')
    except core.Error:
        pass
    else:
        raise RuntimeError('installed remote target reserved field accepted')
    for name in __AUTHOR_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native author API missing: {name}')
    for name in __BUILTIN_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native builtin API missing: {name}')
    for name in __CALLS_METHODS__:
        if not hasattr(core, name):
            raise RuntimeError(f'current native calls API missing: {name}')
    core.name_validate(b'packaging.valid-name_1')
    if core.record_dependencies(core.datum_encode(core.DATUM_NULL, None)) != ():
        raise RuntimeError('scalar record has unexpected dependencies')
    from pathlib import Path
    from tempfile import TemporaryDirectory
    with TemporaryDirectory(prefix='dml-installed-refs-') as directory:
        repo = core.repo_open(str(Path(directory) / 'repo'), True)
        if core.repo_schema(repo) != 1:
            raise RuntimeError('installed repository does not use schema 1')
        tx = core.txn_begin(repo, core.TXN_WRITE)
        tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE))
        root = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree))
        scalar_packed = core.datum_encode(core.DATUM_I64, 7)
        scalar_id = core.txn_put_datum(tx, scalar_packed)
        literal = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, scalar_id))
        authored = core.author_plan(((core.AUTHOR_SCALAR, scalar_packed),
                                    (core.AUTHOR_LIST, (0, 0))), 1)
        author_inputs, author_graph = core.author_plan_info(authored)
        author_id = core.author_plan_write(tx, authored)
        if author_id != core.datum_id(core.datum_encode(core.DATUM_LIST, (scalar_id, scalar_id))):
            raise RuntimeError('installed native recursive author encoding differs')
        role = core.author_roles().index('dml-porcelain-list-v1')
        author_profile = core.author_profile(tx, role, core.NODE_LITERAL, author_id, (literal, literal))
        error_plan = core.author_plan(((core.AUTHOR_ERROR, b'Type', b'message', b'', None, None),), 0)
        error_inputs, error_graph = core.author_plan_info(error_plan)
        if core.author_error(error_graph, error_inputs[0][0]) != (b'Type', b'message', b'', None, None):
            raise RuntimeError('installed native Error schema differs')
        from daggerml import builtin, calls
        empty_func = b'dml://builtin/map/empty'
        empty_source = b'dml://source/builtin/map/empty/v1'
        core.builtin_supports(empty_func, empty_source)
        empty_binding = builtin.put_binding(tx, empty_source)
        with builtin.Recorder(tx) as recorder:
            empty_arguments = recorder.arguments()
            empty_operation = recorder.call(empty_func, empty_binding, empty_arguments)
            empty_dag = recorder.dag(empty_operation)
        closure_dag = calls.put_closure(tx, intent=b'urn:dml:packaging:intent',
            implementation=b'urn:dml:packaging:implementation', captures={b'origin': empty_dag})
        recomputed = core.builtin_recompute(tx, empty_dag)
        if recomputed['packed'] != core.datum_encode(core.DATUM_MAP, ()):
            raise RuntimeError('installed native builtin recomputation differs')
        core.txn_ref_update_expected(tx, core.REF_HEAD, b'main', root, None)
        core.txn_ref_check_expected(tx, core.REF_HEAD, None, b'main', root)
        descendant = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, root))
        core.txn_remote_create(tx, b'origin', b'filesystem', b'A')
        core.txn_remote_apply_expected(tx, b'origin', (b'filesystem', b'A'), core.REMOTE_KEEP, None,
            [(core.REF_HEAD, b'main', None, core.TRACKING_PUT, root),
             (core.REF_TAG, b'main', None, core.TRACKING_PUT, root)])
        core.txn_commit(tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        core.cas_source_validate(tx, (root,), scratch_parent=Path(directory))
        core.cas_source_validate(tx, ())
        try:
            core.cas_source_validate(tx, (root, root))
        except core.Error:
            pass
        else:
            raise RuntimeError('installed CAS source validator accepted duplicate roots')
        stream = Path(directory) / 'native-export.dmll'
        exported = core.txn_export_file(tx, stream, Path(directory), (root,), (), False)
        import hashlib
        if (exported['roots'] != (root,) or exported['record_count'] != 2 or
            exported['total_bytes'] != stream.stat().st_size or
            exported['sha256'] != hashlib.sha256(stream.read_bytes()).digest()):
            raise RuntimeError('installed native snapshot export differs')
        staged = Path(directory) / 'manifest-data'
        captured_manifest = core.manifest_capture(tx, staged, None, (root,), (), False, True)
        one = captured_manifest['union']
        manifest_path = staged / 'manifests' / one['manifest_sha256'].hex()
        handle = core.manifest_open(manifest_path, one['manifest_sha256'])
        try:
            if core.manifest_info(handle) != one or captured_manifest['per_root'] != (one,):
                raise RuntimeError('installed native manifest capture metadata differs')
            first = core.manifest_next(handle)
            if first is None or first[0] != core.REC_TREE or first[1] != tree:
                raise RuntimeError('installed native manifest row differs')
            assembled = Path(directory) / 'manifest-assembled.dmll'
            core.manifest_assemble(handle, staged, assembled, None)
            if assembled.read_bytes() != stream.read_bytes():
                raise RuntimeError('installed native manifest assembly differs')
            core.manifest_inventory(tx, handle, Path(directory) / 'inventory', None)
        finally:
            core.manifest_close(handle)
        split_info = core.manifest_split(stream, staged, Path(directory) / 'split-manifest', None)
        if split_info != one:
            raise RuntimeError('installed native manifest split differs')
        united = core.manifest_union((manifest_path,), staged, Path(directory) / 'union-manifest', None)
        if united != one:
            raise RuntimeError('installed native manifest union differs')
        if list(Path(directory).glob('.dml-export-*')):
            raise RuntimeError('installed native snapshot export left scratch behind')
        if core.txn_ref_read_raw(tx, core.REF_HEAD, None, b'absent') is not None:
            raise RuntimeError('raw absent ref returned an ID')
        if core.txn_ref_read_raw(tx, core.REF_TAG, b'origin', b'main') != root:
            raise RuntimeError('installed atomic typed tracking update missing')
        inspected_builtin = core.builtin_inspect(tx, empty_dag)
        copied_closure = calls.inspect_closure(tx, closure_dag, names=(b'origin',))
        if copied_closure.captures != ((b'origin', empty_dag),):
            raise RuntimeError('installed native closure capture identity differs')
        if builtin.Inspector(tx).operation(empty_dag).value.kind != core.DATUM_MAP:
            raise RuntimeError('installed native builtin profile hydration differs')
        if inspected_builtin['root'] != empty_dag or empty_dag not in inspected_builtin['reached']:
            raise RuntimeError('installed native builtin copied graph differs')
        if core.profile_recognize(tx, author_profile['dag_id'])['classification'] != 'valid':
            raise RuntimeError('installed native authored profile is not recognized')
        profile = core.profile_resolve(tx, core.REC_NODE, literal)
        graph = core.profile_datums(tx, scalar_id)
        if profile['classification'] != 'ordinary' or profile['datum'] != scalar_packed:
            raise RuntimeError('installed profile resolution differs')
        if graph != ((scalar_id, scalar_packed),) or core.datum_id(scalar_packed) != scalar_id:
            raise RuntimeError('installed profile graph/hash differs')
        cursor = core.history_open(tx, root, True, None)
        state, copied = core.history_next(cursor)
        if state != 'row' or copied != {'id': root, 'tree': tree, 'parents': ()}:
            raise RuntimeError('installed history row differs')
        if core.history_next(cursor) != ('end', None):
            raise RuntimeError('installed history exhaustion differs')
        core.history_close(cursor)
        plan = core.merge_plan(tx, core.REF_HEAD, b'main', root, descendant, True, False)
        planned = core.merge_plan_info(plan)
        expected_merge = {'outcome': 'fast_forward', 'old': root, 'new': descendant,
                          'parents': (root,), 'bases': ()}
        if planned != expected_merge:
            raise RuntimeError('installed merge analysis differs')
        core.txn_abort(tx)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        if core.merge_apply(tx, plan) != expected_merge:
            raise RuntimeError('installed merge apply differs')
        core.txn_commit(tx)
        core.merge_plan_close(plan)
        core.merge_plan_close(plan)
        tx = core.txn_begin(repo, core.TXN_READ)
        if core.txn_ref_get(tx, b'main') != descendant:
            raise RuntimeError('installed merge did not publish destination')
        core.txn_abort(tx)
        terminal_base = descendant
        stored_plan = core.author_nodes_plan(((core.AUTHOR_NODE_STORED, literal, 0, 0, ()),), 0, ())
        failed_plan = core.author_nodes_plan(((core.AUTHOR_NODE_DATUM, error_inputs[0][0],
                                               core.NODE_ERROR, 0, ()),), 0, (error_plan,))
        for operation in ('author_finalize', 'author_promote', 'author_abort', 'author_retain_error'):
            tx = core.txn_begin(repo, core.TXN_READ)
            captured = core.author_capture(tx, b'main', terminal_base, b'work', b'packaging')
            core.txn_abort(tx)
            tx = core.txn_begin(repo, core.TXN_WRITE)
            current, _ = core.author_wip_start(tx, captured)
            core.txn_commit(tx)
            tx = core.txn_begin(repo, core.TXN_WRITE)
            if operation == 'author_abort':
                terminal, outcome = core.author_abort(tx, current)
            elif operation == 'author_promote':
                terminal, outcome = core.author_promote(tx, current, literal)
            else:
                terminal, outcome, _ = getattr(core, operation)(tx, current,
                    failed_plan if operation == 'author_retain_error' else stored_plan)
            core.txn_commit(tx)
            if not core.author_capture_terminal(terminal) or core.author_capture_terminal(current):
                raise RuntimeError('installed terminal capture is not immutable')
            if outcome['head_name'] != b'main' or outcome['index_name'] != b'packaging':
                raise RuntimeError('installed terminal ref names differ')
            tx = core.txn_begin(repo, core.TXN_READ)
            published = operation in ('author_finalize', 'author_promote')
            retained = operation == 'author_retain_error'
            expected_head = outcome['commit'] if published else terminal_base
            if (core.txn_ref_get(tx, b'main') != expected_head or
                core.txn_ref_read_raw(tx, core.REF_INDEX, None, b'packaging') !=
                    (outcome['index'] if retained else None) or
                outcome['head_updated'] != published or outcome['index_present'] != retained):
                raise RuntimeError('installed author terminal publication differs')
            if published and core.txn_get_object(tx, core.REC_DAG, outcome['dag']) != core.object_encode(core.REC_DAG, literal):
                raise RuntimeError('installed author final DAG differs from generic encoding')
            core.txn_abort(tx)
            terminal_base = expected_head
        terminal_info = core.author_capture_info(terminal)
        core.repo_close(repo)
        if core.author_capture_info(terminal) != terminal_info or not core.author_capture_terminal(terminal):
            raise RuntimeError('installed author terminal outcome borrowed a live repository')
        if copied_closure.intent != b'urn:dml:packaging:intent' or copied_closure.dag != closure_dag:
            raise RuntimeError('installed closure result retained a transaction')
        if inspected_builtin['root'] != empty_dag or recomputed['node_kind'] != core.NODE_LITERAL:
            raise RuntimeError('installed builtin result retained a transaction')
        if core.author_plan_info(authored) != (author_inputs, author_graph):
            raise RuntimeError('installed native author plan retained a transaction')
        if planned != expected_merge:
            raise RuntimeError('installed merge result was not copied')
        if copied['id'] != root:
            raise RuntimeError('installed history row was not copied')
        if profile['datum_id'] != scalar_id or graph[0][1] != scalar_packed:
            raise RuntimeError('installed profile result was not copied')
    print(json.dumps({'library': core.VERSION, 'package': metadata.version('daggerml')},
                     sort_keys=True, separators=(',', ':')))
elif sys.argv[3] == 'adapter':
    import dml_remote_s3 as adapter
    vectors = [-(1 << 63), 1 << 64, 10 ** 1000, 1, 1.0, -0.0, 5e-324, 1e-5, 1e16,
               {'\\U00010000': 'e\\u0301', '\\ue000': 'é'}, {'profile': 'wire', 'backend': 's3'}]
    for value in vectors:
        expected = json.dumps(value, sort_keys=True, separators=(',', ':'),
                              ensure_ascii=True, allow_nan=False).encode('ascii')
        if adapter.encoded(value) != expected:
            raise RuntimeError('independent installed S3 canonical parity differs')
'''.replace('__CORE_METHODS__', repr(set(CORE_METHODS))).replace('__RECORD_CONSTANTS__', repr(CORE_RECORD_CONSTANTS)).replace('__HISTORY_METHODS__', repr(CORE_HISTORY_METHODS)).replace('__MANIFEST_METHODS__', repr(CORE_MANIFEST_METHODS)).replace('__MERGE_METHODS__', repr(CORE_MERGE_METHODS)).replace('__PROFILE_METHODS__', repr(CORE_PROFILE_METHODS)).replace('__AUTHOR_METHODS__', repr(CORE_AUTHOR_METHODS)).replace('__BUILTIN_METHODS__', repr(CORE_BUILTIN_METHODS)).replace('__STRUCTURED_METHODS__', repr(CORE_STRUCTURED_METHODS)).replace('__OPERATION_METHODS__', repr(CORE_OPERATION_METHODS)).replace('__ADMIN_METHODS__', repr(CORE_ADMIN_METHODS)).replace('__CAS_METHODS__', repr(CORE_CAS_METHODS)).replace('__ENDPOINT_METHODS__', repr(CORE_ENDPOINT_METHODS)).replace('__SYNC_METHODS__', repr(CORE_SYNC_METHODS)).replace('__CALLS_METHODS__', repr(CORE_CALLS_METHODS))


def protocol(checks, executable):
    result = checks.run("adapter-unexpected-argument", [executable, "unexpected"], expected=2)
    require(not result.stdout, "adapter argument rejection polluted protocol stdout")
    target = {"bucket": "dml-packaging-fixture", "prefix": "packaging", "region": "us-east-1"}
    for label, profile, selected, status in (
        ("bad-handshake", "not-the-protocol", target, "unsupported_profile"),
        ("invalid-target", "dml-remote-adapter-v1", {}, "invalid_argument"),
    ):
        request = {"op": "capabilities", "protocol": profile, "backend": "s3",
                   "target": selected, "runtime_options": {}}
        result = checks.run("adapter-" + label, [executable],
                            input=canonical(request) + b"\n" + canonical({"op": "close"}) + b"\n")
        require(result.stdout == canonical({"error": status}) + b"\n" + b'{"ok":null}\n',
                f"adapter {label}: expected canonical rejection, close, then EOF")
    # Client construction/service-model validation needs no network call. Fixed
    # test credentials disable profile/instance-metadata discovery on every OS.
    env = dict(checks.env)
    for key in ("AWS_PROFILE", "AWS_DEFAULT_PROFILE", "AWS_SESSION_TOKEN", "AWS_SECURITY_TOKEN"):
        env.pop(key, None)
    env.update(AWS_ACCESS_KEY_ID="fixture-key", AWS_SECRET_ACCESS_KEY="fixture-secret",
               AWS_EC2_METADATA_DISABLED="true", AWS_CONFIG_FILE=os.devnull,
               AWS_SHARED_CREDENTIALS_FILE=os.devnull)
    request = {"op": "capabilities", "protocol": "dml-remote-adapter-v1", "backend": "s3",
               "target": target, "runtime_options": {}}
    result = checks.run("adapter-capabilities", [executable], env=env,
                        input=canonical(request) + b"\n" + canonical({"op": "close"}) + b"\n")
    caps = {"protocol": "dml-remote-adapter-v1", "mode": "cas-store", "checksum": "sha256",
            "identity": sha256(canonical({"backend": "s3", **target})).hexdigest(),
            "limits": {"object_max": 2 << 30, "metadata_max": 1 << 20, "batch_max": 256},
            "features": ["head_batch", "get_range", "list_page", "delete_object"]}
    require(result.stdout == canonical({"ok": caps}) + b"\n" + b'{"ok":null}\n',
            "adapter capabilities: expected canonical capabilities, close, then EOF")
    for label, malformed in (("omitted-runtime", {key: value for key, value in request.items() if key != "runtime_options"}),
                             ("mixed-handshake", {**request, "profile": "dml-incremental-sync-v1"})):
        rejected = checks.run("adapter-" + label, [executable], env=env,
            input=canonical(malformed) + b"\n" + canonical({"op": "close"}) + b"\n")
        require(rejected.stdout == b'{"error":"protocol_error"}\n{"ok":null}\n',
                "adapter strict handshake must reject omitted/mixed fields before SDK IO")
    print("Installed adapter strict-v1 argument/rejection/capabilities/close/EOF checks passed", flush=True)


def report_ok(path, *, count=None):
    report = json.loads(path.read_text(encoding="utf-8"))
    require(report.get("ok") is True and report.get("checks"), f"empty/rejected report: {path}")
    require(all(row.get("status") == "passed" for row in report["checks"]), f"non-passing check: {path}")
    if count is not None:
        require(len(report["checks"]) == count, f"expected {count} checks in {path}")
    return len(report["checks"])


def installed_checks(checks, args, wheels):
    core_python, adapter_python = checks.venv("core-venv"), checks.venv("adapter-venv")
    checks.run("install-core", [core_python, "-I", "-m", "pip", "install", "--no-deps", wheels["core"]])
    checks.run("install-adapter", [adapter_python, "-I", "-m", "pip", "install", wheels["adapter"]])
    provenance = checks.run("core-provenance", [core_python, "-I", "-c", PROVENANCE,
                                               ",".join(["daggerml", "daggerml.core"] + sorted(
                                                   member[:-3].replace("/", ".") for member in CORE_SOURCES
                                                   if not member.endswith(("/__init__.py", "/__main__.py")))),
                                               "boto3,daggerml.incremental_sync", "core"])
    checks.run("adapter-provenance", [adapter_python, "-I", "-c", PROVENANCE,
                                      "dml_remote_s3,boto3", "daggerml", "adapter"])
    checks.run("installed-porcelain-foundations", [core_python, "-IB",
               ROOT / "tests/porcelain_foundations_smoke.py"])
    checks.run("installed-porcelain-authoring", [core_python, "-IB",
               ROOT / "tests/porcelain_authoring_smoke.py"])
    checks.run("installed-porcelain-collections", [core_python, "-IB",
               ROOT / "tests/porcelain_collections_smoke.py"])
    checks.run("installed-porcelain-spike1", [core_python, "-IB",
               ROOT / "tests/porcelain_spike1_smoke.py"])
    checks.run("installed-porcelain-tags", [core_python, "-IB",
               ROOT / "tests/porcelain_tags_smoke.py"])
    checks.run("installed-porcelain-tracking", [core_python, "-IB",
               ROOT / "tests/porcelain_tracking_smoke.py"])
    checks.run("installed-porcelain-remotes", [core_python, "-IB",
               ROOT / "tests/porcelain_remotes_smoke.py"])
    checks.run("installed-porcelain-spike2", [core_python, "-IB",
               ROOT / "tests/porcelain_spike2_smoke.py"])
    public_evidence = checks.work / "public-sync-filesystem"
    try:
        checks.run("installed-public-sync-driver", [core_python, "-EB",
                   ROOT / "tests/public_sync_driver_smoke.py", public_evidence])
    finally:
        if public_evidence.exists():
            shutil.copytree(public_evidence, checks.logs / "public-sync-filesystem", dirs_exist_ok=True)
    checks.run("installed-tag-transport-smoke", [core_python, "-IB",
               ROOT / "tests/tag_transport_smoke.py"])
    for suite in ("test_sync_driver_binding.py", "test_sync_outcome_binding.py", "test_endpoint_binding.py", "test_admin_binding.py", "test_structured_binding.py", "test_operation_binding.py", "test_cas_binding.py", "test_cas_gc_binding.py", "test_author_binding.py", "test_author_wip_binding.py", "test_builtin_binding.py", "test_calls_binding.py", "test_native_primitives.py", "test_porcelain.py", "test_porcelain_tags.py", "test_porcelain_tracking.py", "test_porcelain_remotes.py", "test_porcelain_sync.py", "test_atomic_sync.py", "test_stream_grammar.py", "test_native_manifest.py", "test_snapshot_export.py", "test_frames_binding.py", "test_porcelain_nodes.py",
                  "test_porcelain_authoring.py", "test_porcelain_datums.py", "test_multiset_equality.py",
                  "test_porcelain_collections.py", "test_porcelain_merge.py",
                  "test_state_admin.py", "test_porcelain_readonly.py"):
        checks.run("installed-" + suite[:-3], [core_python, "-IB", ROOT / "tests" / suite])
    dml = checks.script(core_python, "dml")
    adapter = checks.script(adapter_python, "dml-remote-s3")
    for command in ("--help", "push", "serve"):
        rejection = checks.run("private-client-rejected-" + command.lstrip("-"),
            [core_python, "-I", "-m", "daggerml._incremental_sync", command], expected=1)
        require(not rejection.stdout and b"dml" in rejection.stderr,
                "private client execution must fail explicitly with the public CLI guidance")
    checks.run("obsolete-module-execution-rejected",
               [core_python, "-I", "-m", "daggerml.incremental_sync", "--help"], expected=1)
    checks.run("obsolete-manifest-alias-load-rejected", [core_python, "-I", "-c",
               "from daggerml._atomic_sync import BatchManifest"], expected=1)
    for suffix in ("", ".exe"):
        require(not (dml.parent / ("dml-incremental-sync" + suffix)).exists(),
                "redundant incremental client console script installed")
    help_result = checks.run("installed-dml-help", [dml, "--help"])
    module_help = checks.run("installed-dml-module-help", [core_python, "-I", "-m", "daggerml", "--help"])
    require(help_result.stdout == module_help.stdout, "public client entrypoints have different grammars")
    completion = checks.run("installed-dml-completion", [dml, "completion", "bash"])
    module_completion = checks.run("installed-dml-module-completion",
                                  [core_python, "-I", "-m", "daggerml", "completion", "bash"])
    require(completion.stdout == module_completion.stdout and completion.stdout,
            "public client entrypoints have different/empty completion scripts")
    checks.run("installed-cli-completion", [core_python, "-IB", ROOT / "tests/test_cli_completion.py"])
    version = checks.run("installed-dml-version", [dml, "--json", "version"])
    # CLI JSON is text output with native line endings (CRLF on Windows),
    # unlike the adapter's binary protocol frames, which must always use LF.
    require(version.stdout == provenance.stdout.splitlines()[-1] + os.linesep.encode("ascii"),
            "installed dml version differs from canonical installed core/package versions")
    protocol(checks, adapter)

    suffix = ".exe" if os.name == "nt" else ""
    helper = {name: args.build_dir / (name + suffix) for name in HELPERS}
    for name, path in helper.items():
        require(path.is_file(), f"missing compiled helper {name}: {path}")
    checks.run("installed-porcelain-maintenance", [core_python, "-EB", ROOT / "tests/test_porcelain_maintenance.py",
               "--testnative-exe", helper["dml-remote-testnative"], "--testcas-exe", helper["dml-remote-testcas"],
               "--ssh-exe", helper["cli-ssh"]])
    quint = [args.quint]
    extra = ["--quint-script", args.quint_script] if args.quint_script else []
    for workflow in ("state_cleanup", "porcelain_maintenance"):
        checks.run("installed-" + workflow + "-workflow", [core_python, "-EB", ROOT / "tests" / ("run_" + workflow + ".py"),
                   *quint, ROOT / "spec" / (workflow + "_workflow_rules.qnt"),
                   "--evidence", checks.logs / (workflow + "-observations.json"), *extra])
    checks.run("installed-session-outcome-workflow", [core_python, "-EB", ROOT / "tests/run_session_outcome.py",
               *quint, ROOT / "spec/session_outcome_workflow_rules.qnt",
               "--adapter-exe", helper["dml-remote-testrepo"], *extra])
    checks.run("installed-cas-tags-workflow", [core_python, "-EB", ROOT / "tests/run_cas_tags.py",
               *quint, ROOT / "spec/cas_tags_rules.qnt", *extra])
    checks.run("installed-adapter-tags-smoke", [core_python, "-EB", ROOT / "tests/adapter_tags_smoke.py",
               "--testnative-exe", helper["dml-remote-testnative"], "--testcas-exe", helper["dml-remote-testcas"]])
    checks.run("installed-adapter-tags-workflow", [core_python, "-EB", ROOT / "tests/run_adapter_tags.py",
               *quint, ROOT / "spec/adapter_tags_workflow_rules.qnt",
               "--testnative-exe", helper["dml-remote-testnative"], "--testcas-exe", helper["dml-remote-testcas"],
               "--evidence", checks.logs / "adapter-tags-observations.json", *extra])
    checks.run("installed-public-binding", [core_python, "-EB", ROOT / "tests/run_histories.py",
               *quint, "daggerml.core", helper["lmdb_inventory"],
               ROOT / "spec/python_binding_histories.qnt", ROOT / "spec/python_binding_rules.qnt",
               "--python-boundary", "--quint-module", ROOT / "spec/python_binding_fixture.qnt",
               "--quint-module", ROOT / "spec/python_binding_histories.qnt", *extra])
    checks.run("installed-snapshot-export", [core_python, "-EB", ROOT / "tests/run_snapshot_export.py",
               *quint, ROOT / "spec/snapshot_export_rules.qnt",
               "--evidence", checks.logs / "snapshot-export-observations.json", *extra])
    checks.run("installed-history", [core_python, "-EB", ROOT / "tests/run_history.py",
               *quint, ROOT / "spec/history_rules.qnt", "--evidence", checks.logs / "history-observations.json", *extra])
    checks.run("installed-merge", [core_python, "-EB", ROOT / "tests/run_merge.py",
               *quint, ROOT / "spec/merge_rules.qnt", "--evidence", checks.logs / "merge-observations.json", *extra])
    checks.run("installed-guarded-refs", [core_python, "-EB", ROOT / "tests/run_guarded_refs.py",
               *quint, ROOT / "spec/guarded_refs_rules.qnt", *extra])
    checks.run("installed-native-index-error", [core_python, "-EB", ROOT / "tests/run_histories.py",
               *quint, "daggerml.core", helper["lmdb_inventory"],
               ROOT / "spec/native_index_error_histories.qnt", ROOT / "spec/native_index_error_rules.qnt", "--index-error-fixture",
               "--quint-module", ROOT / "spec/python_binding_fixture.qnt",
               "--quint-module", ROOT / "spec/native_index_error_histories.qnt",
               "--quint-module", ROOT / "spec/native_index_error_fixture.qnt", *extra])
    checks.run("installed-native-index-error-workflow", [core_python, "-EB", ROOT / "tests/run_native_index_error_workflow.py",
               *quint, ROOT / "spec/native_index_error_workflow_rules.qnt", *extra])
    checks.run("installed-typed-remote-pruning", [core_python, "-EB", ROOT / "tests/run_named_remotes.py",
               *quint, ROOT / "spec/named_remotes_workflow_rules.qnt", *extra])
    checks.run("installed-remote-descriptors-workflow", [core_python, "-EB", ROOT / "tests/run_remote_descriptors.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/remote_descriptors_workflow_rules.qnt",
               "--evidence", checks.logs / "remote-descriptors-observations.json", *extra])
    checks.run("installed-porcelain-sync-workflow", [core_python, "-EB", ROOT / "tests/run_porcelain_sync.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/porcelain_sync_workflow_rules.qnt",
               "--ssh-exe", helper["cli-ssh"], "--testnative-exe", helper["dml-remote-testnative"],
               "--testcas-exe", helper["dml-remote-testcas"], "--process-launcher", helper["dml-test-process-tree"],
               "--evidence", checks.logs / "porcelain-sync-observations.json", *extra])
    for workflow, rules in (("incremental_sync", "incremental_sync_rules.qnt"),
                            ("incremental_protocol", "incremental_protocol_rules.qnt")):
        checks.run("installed-" + workflow, [core_python, "-EB", ROOT / "tests" / ("run_" + workflow + ".py"),
                   *quint, helper["lmdb_inventory"], ROOT / "spec" / rules, *extra])
    checks.run("installed-tag-transport-workflow", [core_python, "-EB", ROOT / "tests/run_tag_transport.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/tag_transport_workflow_rules.qnt",
               "--ssh-exe", helper["cli-ssh"], "--evidence", checks.logs / "tag-transport-observations.json", *extra])
    checks.run("installed-cli-workflow", [core_python, "-EB", ROOT / "tests/run_cli_workflow.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/cli_workflow_histories.qnt",
               ROOT / "spec/cli_workflow_rules.qnt", "--testrepo-exe", helper["dml-remote-testrepo"],
               "--testcas-exe", helper["dml-remote-testcas"], "--ssh-exe", helper["cli-ssh"],
               "--dml", dml, "--evidence", checks.logs / "cli-observations.json", *extra])
    checks.run("installed-maintenance-workflow", [core_python, "-EB", ROOT / "tests/run_maintenance_workflow.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/maintenance_workflow_rules.qnt",
               "--dml", dml, "--evidence", checks.logs / "maintenance-observations.json", *extra])
    checks.run("installed-remote-native-maintenance", [core_python, "-EB", ROOT / "tests/run_remote_native_maintenance.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/remote_native_maintenance_rules.qnt",
               "--evidence", checks.logs / "remote-native-maintenance-observations.json", *extra])
    checks.run("installed-remote-maintenance-transport", [core_python, "-EB", ROOT / "tests/test_remote_maintenance_transport.py",
               "--testnative-exe", helper["dml-remote-testnative"], "--ssh-exe", helper["cli-ssh"]])
    checks.run("installed-staging-admin-boundaries", [core_python, "-EB", ROOT / "tests/run_staging_boundaries.py",
               *quint, ROOT / "spec/staging_boundary_rules.qnt", *extra])
    checks.run("installed-staging-admin-workflow", [core_python, "-EB", ROOT / "tests/run_staging_workflow.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/staging_workflow_rules.qnt",
               "--ssh-exe", helper["cli-ssh"], "--dml", dml,
               "--evidence", checks.logs / "staging-observations.json", *extra])
    checks.run("installed-push-receipts-workflow", [core_python, "-EB", ROOT / "tests/run_push_receipts.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/push_receipts_workflow_rules.qnt",
               "--testrepo-exe", helper["dml-remote-testrepo"], "--testcas-exe", helper["dml-remote-testcas"],
               "--testnative-exe", helper["dml-remote-testnative"], "--ssh-exe", helper["cli-ssh"],
               "--dml", dml, "--evidence", checks.logs / "receipt-observations.json", *extra])
    checks.run("installed-atomic-batch-core", [core_python, "-EB", ROOT / "tests/run_atomic_batch_core.py",
               *quint, "daggerml.core", helper["lmdb_inventory"], ROOT / "spec/atomic_batch_core_rules.qnt", *extra])
    checks.run("installed-atomic-sync-workflow", [core_python, "-EB", ROOT / "tests/run_atomic_sync.py",
               *quint, ROOT / "spec/atomic_sync_workflow_rules.qnt", "--testnative-exe", helper["dml-remote-testnative"],
               "--testcas-exe", helper["dml-remote-testcas"], "--ssh-exe", helper["cli-ssh"], *extra])
    checks.run("installed-force-receipt-expiry-workflow", [core_python, "-EB", ROOT / "tests/run_force_receipt_expiry.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/force_receipt_expiry_workflow_rules.qnt",
               "--testcas-exe", helper["dml-remote-testcas"], "--testnative-exe", helper["dml-remote-testnative"],
               "--ssh-exe", helper["cli-ssh"], "--dml", dml,
               "--evidence", checks.logs / "force-expiry-observations.json", *extra])
    checks.run("installed-cas-receipt-expiry-workflow", [core_python, "-EB", ROOT / "tests/run_cas_receipt_expiry.py",
               *quint, ROOT / "spec/cas_receipt_expiry_workflow_rules.qnt",
               "--evidence", checks.logs / "cas-expiry-observations.json", *extra])
    checks.run("installed-remote-head-delete-workflow", [core_python, "-EB", ROOT / "tests/run_remote_head_delete.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/remote_head_delete_workflow_rules.qnt",
               "--testrepo-exe", helper["dml-remote-testrepo"], "--testcas-exe", helper["dml-remote-testcas"],
               "--testnative-exe", helper["dml-remote-testnative"], "--ssh-exe", helper["cli-ssh"],
               "--dml", dml, "--evidence", checks.logs / "head-delete-observations.json", *extra])
    checks.run("installed-remote-head-delete-cas", [core_python, "-EB", ROOT / "tests/run_remote_head_delete_cas.py",
               *quint, ROOT / "spec/remote_head_delete_cas_rules.qnt", "--testcas-exe", helper["dml-remote-testcas"],
               "--evidence", checks.logs / "head-delete-cas-observations.json", *extra])
    checks.run("installed-remote-tag-delete-workflow", [core_python, "-EB", ROOT / "tests/run_remote_tag_delete.py",
               *quint, helper["lmdb_inventory"], ROOT / "spec/remote_tag_delete_workflow_rules.qnt",
               "--testcas-exe", helper["dml-remote-testcas"], "--testnative-exe", helper["dml-remote-testnative"],
               "--ssh-exe", helper["cli-ssh"], "--dml", dml,
               "--evidence", checks.logs / "tag-delete-observations.json", *extra])
    checks.run("installed-remote-tag-delete-cas", [core_python, "-EB", ROOT / "tests/run_remote_tag_delete_cas.py",
               *quint, ROOT / "spec/remote_tag_delete_cas_rules.qnt", "--testcas-exe", helper["dml-remote-testcas"],
               "--evidence", checks.logs / "tag-delete-cas-observations.json", *extra])
    checks.run("installed-cas-gc-workflow", [core_python, "-EB", ROOT / "tests/run_cas_gc_workflow.py",
               *quint, ROOT / "spec/cas_gc_workflow_rules.qnt", "--testcas-exe", helper["dml-remote-testcas"],
               "--testrepo-exe", helper["dml-remote-testrepo"], "--dml", dml,
               "--evidence", checks.logs / "cas-gc-observations.json", *extra])
    checks.run("installed-packed-repack-workflow", [core_python, "-EB", ROOT / "tests/run_packed_repack.py",
               *quint, ROOT / "spec/packed_repack_workflow_rules.qnt", "--testcas-exe", helper["dml-remote-testcas"],
               "--testrepo-exe", helper["dml-remote-testrepo"], "--dml", dml,
               "--evidence", checks.logs / "packed-repack-observations.json", *extra])
    # This driver invokes check_remote_adapter.py from the core venv against
    # native repository and CAS fixtures, single/two-target and strict v1 rejection.
    checks.run("installed-native-cas-conformance", [core_python, "-EB",
               ROOT / "tests/test_remote_adapter_conformance.py",
               "--testrepo-exe", helper["dml-remote-testrepo"],
               "--testcas-exe", helper["dml-remote-testcas"],
               "--testnative-exe", helper["dml-remote-testnative"]])
    if os.name == "nt":
        print("SKIP real SDK S3 loopback: test wrappers require Unix shebangs/symlinks; "
              "Windows installed adapter protocol, CLI and native/CAS checks ran above.", flush=True)
        return {"s3_loopback": "skipped (Unix-only test wrappers)"}
    for backend in ("filesystem", "s3"):
        incremental_evidence = checks.work / ("incremental-" + backend)
        try:
            checks.run("installed-incremental-" + backend, [core_python, "-EB", ROOT / "tests/smoke_incremental_sync.py",
                       incremental_evidence, "--backend", backend, "--s3-adapter", adapter,
                       "--record-bytes", str(INCREMENTAL_RECORD_BYTES)], timeout=900)
        finally:
            if incremental_evidence.exists():
                shutil.copytree(incremental_evidence, checks.logs / ("incremental-" + backend), dirs_exist_ok=True)
    evidence = checks.work / "s3-evidence"
    try:
        checks.run("installed-s3-loopback", [core_python, "-EB", ROOT / "tests/smoke_adapter_conformance_s3.py",
                   "--s3-adapter", adapter, "--work", evidence], timeout=900)
    finally:
        if evidence.exists():
            shutil.copytree(evidence, checks.logs / "s3-evidence", dirs_exist_ok=True)
    counts = {label: report_ok(evidence / "loopback" / (label + ".json"), count=32)
              for label in ("two-target", "single-target")}
    cli_evidence = checks.work / "cli-s3-evidence"
    try:
        checks.run("installed-cli-filesystem-loopback", [core_python, "-EB", ROOT / "tests/smoke_cli_loopback.py",
                   checks.work / "cli-filesystem-evidence", "--dml", dml, "--backend", "filesystem"], timeout=300)
        checks.run("installed-cli-s3-loopback", [core_python, "-EB", ROOT / "tests/smoke_cli_loopback.py",
                   cli_evidence, "--dml", dml, "--s3-adapter", adapter, "--backend", "s3"], timeout=900)
    finally:
        if cli_evidence.exists():
            shutil.copytree(cli_evidence, checks.logs / "cli-s3-evidence", dirs_exist_ok=True)
        filesystem_evidence = checks.work / "cli-filesystem-evidence"
        if filesystem_evidence.exists():
            shutil.copytree(filesystem_evidence, checks.logs / "cli-filesystem-evidence", dirs_exist_ok=True)
    return {"s3_loopback": counts, "public_sync_driver": "passed", "cli_s3_loopback": "passed"}


def run(args, work):
    # Resolve only our newly created private workspace, not untrusted API input.
    # Darwin's /tmp and /var aliases otherwise violate native no-follow rules.
    work = work.resolve()
    require(not work.is_relative_to(ROOT), "consumer workspace must be outside checkout")
    checks = Checks(args.log_dir, work)
    quint_command = [args.quint, args.quint_script] if args.quint_script else [args.quint]
    version = checks.run("quint-version", [*quint_command, "--version"])
    require(version.stdout.strip() == b"0.33.1", "packaging verification requires Quint 0.33.1")
    wheels_dir = args.log_dir / "wheels"
    wheels_dir.mkdir()
    wheels = {}
    for kind, source, pattern in (("core", ROOT, "daggerml-*.whl"),
                                  ("adapter", ROOT / "adapters/dml-remote-s3", "dml_remote_s3-*.whl")):
        command = [sys.executable, "-I", "-m", "pip", "wheel", "--no-deps", "--wheel-dir", wheels_dir]
        if args.no_build_isolation:
            command.append("--no-build-isolation")
        checks.run("build-" + kind, [*command, source], timeout=900)
        matches = list(wheels_dir.glob(pattern))
        require(len(matches) == 1, f"expected exactly one {kind} wheel, found {matches}")
        wheels[kind] = matches[0]
    audits = {kind: audit_wheel(path, kind) for kind, path in wheels.items()}
    (args.log_dir / "wheel-audits.json").write_text(json.dumps(audits, indent=2) + "\n", encoding="utf-8")
    print("Both wheel audits passed", flush=True)

    setup = ["meson", "setup", args.build_dir, ROOT, "--buildtype=debug", "-Dquint_tests=true"]
    if (args.build_dir / "meson-private/coredata.dat").is_file():
        setup.append("--reconfigure")
    setup.append("-Dquint_script=" + (str(args.quint_script) if args.quint_script else ""))
    helper_env = {**checks.env, "PATH": str(args.quint.parent) + os.pathsep + checks.env.get("PATH", "")}
    checks.run("configure-helpers", setup, env=helper_env)
    checks.run("compile-test-helpers", ["meson", "compile", "-C", args.build_dir, *HELPERS], env=helper_env)
    checks.env["DML_ADMIN_TEST_DRIVER"] = str(args.build_dir / ("admin.exe" if os.name == "nt" else "admin"))
    checks.run("installed-c-consumers", [sys.executable, "-B", ROOT / "tests/check_installed_c.py",
               args.quint, "--log-dir", checks.logs / "installed-c", "--work-parent", checks.work,
               *(["--quint-script", args.quint_script] if args.quint_script else [])], timeout=900)
    results = installed_checks(checks, args, wheels)
    results["installed_c"] = report_ok(checks.logs / "installed-c/result.json", count=34 if os.name == "nt" else 35)
    (args.log_dir / "result.json").write_text(json.dumps({"ok": True, "platform": sys.platform, **results}, indent=2) + "\n",
                                             encoding="utf-8")
    print("Installed wheel packaging verification passed (no real AWS/IAM/TLS coverage).", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build/packaging-check")
    parser.add_argument("--log-dir", type=Path, default=ROOT / "build/packaging-logs",
                        help="new directory for wheels, subprocess logs and reports")
    parser.add_argument("--quint", type=Path, help="Quint executable, or Node with --quint-script")
    parser.add_argument("--quint-script", type=Path, default=os.environ.get("DML_QUINT_SCRIPT") or None)
    parser.add_argument("--no-build-isolation", action="store_true", help="use preinstalled wheel build backends")
    parser.add_argument("--work-parent", type=Path, default=os.environ.get("DML_CONSUMER_WORK_PARENT"),
                        help="parent of disposable external workspace (default: system temporary directory)")
    args = parser.parse_args()
    if args.quint_script:
        args.quint_script = args.quint_script.absolute()
    if args.quint is None:
        executable = shutil.which("node" if args.quint_script else "quint")
        require(executable is not None, "install Quint 0.33.1 (or supply --quint/--quint-script)")
        args.quint = Path(executable)
    args.quint = args.quint.absolute()
    args.build_dir, args.log_dir = args.build_dir.absolute(), args.log_dir.absolute()
    args.log_dir.mkdir(parents=True, exist_ok=False)
    # Even if TMPDIR points into this checkout, never consume from that tree.
    with TemporaryDirectory(prefix="dml-installed-packaging-",
                            dir=args.work_parent or ("/tmp" if os.name != "nt" else None)) as temporary:
        run(args, Path(temporary))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
