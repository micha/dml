"""Explicit repository administration and named-remote incremental sync."""

import argparse
from contextlib import contextmanager
from importlib import metadata
import json
import math
import os
from pathlib import Path
import re
import struct
import sys

from . import core, _incremental_sync as sync, _operation as operation, _merge, remotes
from ._porcelain_errors import DmlError
from ._incremental_files import capture
from ._sync_files import Files, SyncError, decoded, encoded, read_json

DEFAULT_MAP_SIZE = 64 << 20
_UNSET = object()
_TYPES = {getattr(core, 'REC_' + name.upper()): name
          for name in ('datum', 'node', 'dag', 'tree', 'commit')}
_KINDS = {getattr(core, 'DATUM_' + name.upper()): name
          for name in ('null', 'bool', 'i64', 'f64', 'bytes', 'string', 'uri', 'list', 'set', 'map', 'error')}
_DAMAGE = ('broken_refs', 'invalid_entries', 'invalid_objects', 'broken_reachable_edges',
           'broken_unreachable_edges', 'broken_unreachable_objects')


class UsageError(ValueError):
    pass


class _ArgumentParser(argparse.ArgumentParser):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, allow_abbrev=False, **kwargs)

    def error(self, message):
        self.print_usage(sys.stderr)
        self.exit(2, f'{self.prog}: invalid_argument: {message}\n')


def _name(text):
    try:
        core.name_validate(text.encode('ascii'))
    except (UnicodeError, core.Error) as error:
        raise argparse.ArgumentTypeError('expected an ASCII name (1-128 letters, digits, . _ -)') from error
    return text


def _id(text):
    if not re.fullmatch(r'[0-9a-fA-F]{32}', text):
        raise argparse.ArgumentTypeError('expected a 32-digit hexadecimal ID')
    return text.lower()


def _delete_expected(text):
    if not re.fullmatch(r'[0-9a-f]{32}', text):
        raise argparse.ArgumentTypeError('expected an exact 32-digit lowercase hexadecimal ID')
    return text


def _expected(text):
    return None if text == 'absent' else _id(text)


def _receipt_token(text):
    from ._push_receipts import token_bytes
    try:
        token_bytes(text)
    except SyncError as error:
        raise argparse.ArgumentTypeError('expected the exact lowercase hexadecimal receipt token from inspection') from error
    return text


def _staging_token(text):
    if not re.fullmatch(r'[0-9a-f]{64}', text):
        raise argparse.ArgumentTypeError('expected the exact lowercase SHA-256 staging inspection token')
    return text


def _gc_token(text):
    if not re.fullmatch(r'[0-9a-f]{64}', text):
        raise argparse.ArgumentTypeError('expected the exact lowercase SHA-256 CAS GC inspection token')
    return text


def _positive(text):
    try:
        value = int(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError('expected a positive integer') from error
    if value <= 0:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return value


def _nonnegative(text):
    try:
        value = int(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError('expected a nonnegative integer') from error
    if not 0 <= value <= (1 << 64) - 1:
        raise argparse.ArgumentTypeError('expected a nonnegative 64-bit integer')
    return value


def _timeout(text):
    try:
        value = float(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError('expected a finite positive timeout') from error
    if not math.isfinite(value) or value <= 0:
        raise argparse.ArgumentTypeError('expected a finite positive timeout')
    return value


def _raw(value):
    return None if value is None else bytes.fromhex(value)


@contextmanager
def _repo(path, args, create=False, read_only=False):
    repo = core.repo_open_readonly(path) if read_only else core.repo_open(path, create, args.map_size)
    try:
        yield repo
    finally:
        core.repo_close(repo)


@contextmanager
def _txn(repo, write=False):
    txn = core.txn_begin(repo, core.TXN_WRITE if write else core.TXN_READ)
    try:
        yield txn
        if write:
            core.txn_commit(txn)
    finally:
        core.txn_abort(txn)


def _failure(status, detail):
    raise core.Error(status, 0, detail)


def _heads(rows):
    return [{'name': name.decode('ascii'), 'id': tip.hex()} for name, tip in rows]


def _tracking(rows):
    return [{'remote': remote.decode('ascii'), 'name': name.decode('ascii'), 'id': tip.hex()}
            for remote, name, tip in rows]


def _definition(name, backend, target):
    return {'name': name, 'backend': backend.decode('ascii'), 'target': target}


def _inspect(txn, kind, identifier):
    raw = bytes.fromhex(identifier)
    result = {'type': kind, 'id': identifier}
    if kind == 'datum':
        packed = core.txn_get_datum(txn, raw)
        payload, tag = core.datum_decode(packed)
        name = _KINDS[tag]
        if name == 'null':
            value = None
        elif name == 'bool':
            value = bool(payload[0])
        elif name == 'i64':
            value = struct.unpack('<q', payload)[0]
        elif name == 'f64':
            value = struct.unpack('<d', payload)[0]
            if not math.isfinite(value):
                value = 'nan' if math.isnan(value) else ('infinity' if value > 0 else '-infinity')
        elif name == 'bytes':
            value = {'hex': payload.hex()}
        elif name in ('string', 'uri'):
            value = payload.decode('utf-8')
        elif name == 'error':
            value = payload.hex()
        elif name == 'map':
            value = [[key.hex(), item.hex()] for key, item in core.datum_members(packed)]
        else:
            value = [item.hex() for item in core.datum_members(packed)]
        return {**result, 'kind': name, 'payload_hex': payload.hex(), 'value': value}
    tag = getattr(core, 'REC_' + kind.upper())
    packed = core.txn_get_object(txn, tag, raw)
    view, reference, count = core.object_decode(packed)
    actual, node_kind = core.object_view_info(view)
    if actual != tag:
        _failure('integrity_error', 'object view type')
    if kind == 'commit':
        result.update(tree=reference.hex(), parents=[core.object_view_parent(view, i).hex() for i in range(count)])
    elif kind == 'tree':
        result['entries'] = [{'name': name.decode('ascii'), 'dag': dag.hex()}
                             for dag, name in (core.object_view_entry(view, i) for i in range(count))]
    elif kind == 'dag':
        result.update(root=reference.hex(), bindings=[{'name': name.decode('ascii'), 'node': node.hex()}
                      for node, name in (core.object_view_binding(view, i) for i in range(count))])
    else:
        datum = node_kind in (core.NODE_LITERAL, core.NODE_ERROR)
        result.update(kind={core.NODE_LITERAL: 'literal', core.NODE_SUBDAG: 'subdag', core.NODE_ERROR: 'error'}[node_kind])
        result['datum' if datum else 'dag'] = reference.hex()
    return result


def _log(txn, root, args):
    from ._porcelain_maintenance import _history_cursor
    result = []
    with _history_cursor(txn, bytes.fromhex(root), args.all_parents, args.max_count) as cursor:
        while True:
            state, row = core.history_next(cursor)
            if state != 'row':
                break
            result.append({'type': 'commit', 'id': row['id'].hex(), 'tree': row['tree'].hex(),
                           'parents': [parent.hex() for parent in row['parents']]})
    return result


def _target(args):
    values = {name: getattr(args, name) for name in ('repository', 'host', 'bucket', 'prefix', 'region')}
    if args.target_json is not None:
        if any(value is not None for value in values.values()):
            raise UsageError('--target-json cannot be mixed with target selectors')
        target = args.target_json
    else:
        fields = {'filesystem': {'repository'}, 'ssh': {'host'}, 's3': {'bucket', 'prefix', 'region'}}.get(args.backend)
        if fields is None or any((value is not None) != (key in fields) for key, value in values.items()):
            raise UsageError('supply the exact backend target selectors or --target-json')
        target = {key: values[key] for key in fields}
        if args.backend == 'filesystem':
            target['repository'] = str(Path(target['repository']).absolute())
    try:
        return json.loads(remotes.canonical_target(args.backend.encode('ascii'), target))
    except SyncError as error:
        raise UsageError(str(error)) from error


def _prunes(args):
    rows, seen = [], set()
    for operand in args.prune_tracking:
        name, separator, identifier = operand.partition('=')
        try:
            if not separator or name in seen:
                raise ValueError('duplicate or missing prune guard')
            rows.append((_name(name).encode('ascii'), bytes.fromhex(_id(identifier))))
            seen.add(name)
        except (ValueError, argparse.ArgumentTypeError) as error:
            raise UsageError('--prune-tracking requires unique NAME=COMMIT_ID pairs') from error
    return rows


def _remote(repo, args):
    action = args.remote_command
    if action == 'list':
        return [_definition(name.decode('ascii'), backend, target) for name, backend, target in remotes.list_remotes(repo)]
    name = args.name.encode('ascii')
    if action == 'show':
        with _txn(repo) as txn:
            backend, data = core.txn_remote_get(txn, name)
            result = _definition(args.name, backend, remotes._decoded(backend, data))
            result['tracking'] = _tracking(core.txn_tracking_ref_list(txn, name))
            return result
    if action == 'add':
        remotes.add_remote(repo, name, args.backend.encode('ascii'), args.target)
        return _definition(args.name, args.backend.encode('ascii'), args.target)
    # Canonical validation is finished before acquiring the writer. The omitted
    # expectation is read INSIDE this writer, never in a preceding read snapshot.
    rows = _prunes(args)
    previous = None
    if args.expected_backend is not None:
        try:
            previous = (args.expected_backend.encode('ascii'),
                        remotes.canonical_target(args.expected_backend.encode('ascii'), args.expected_target_json))
        except SyncError as error:
            raise UsageError(str(error)) from error
    with _txn(repo, True) as txn:
        if previous is None:
            previous = core.txn_remote_get(txn, name)
            remotes._decoded(*previous)  # Do not silently adopt corrupt helper metadata.
        for tracking_name, identifier in rows:
            core.txn_tracking_ref_delete_expected(txn, name, tracking_name, identifier)
        core.txn_remote_delete_expected(txn, name, *previous)
        if action == 'retarget':
            backend = args.backend.encode('ascii')
            core.txn_remote_create(txn, name, backend, remotes.canonical_target(backend, args.target))
    return {'name': args.name} if action == 'remove' else _definition(args.name, backend, args.target)


def _resolve(args):
    with _repo(args.repo, args) as repo:
        backend, target = remotes.get_remote(repo, args.remote.encode('ascii'))
    return {'backend': backend.decode('ascii'), **target}


def _cache_guard(target, args):
    if args.pack_cache is not None and target['backend'] in ('filesystem', 'ssh'):
        raise UsageError('--pack-cache requires a CAS-store backend')


def _prepare(args, target):
    state = Path(args.state)
    if state.exists():
        raise SyncError('invalid_state', 'fresh state directory')
    packed = sync.prepare_capabilities(target, args, args.ref_kind, args.force)
    local = None
    if packed:
        source = str(Path(args.repo).resolve(strict=True))
        with _repo(source, args) as repo, _txn(repo) as tx:
            backend, definition = core.txn_remote_get(tx, args.remote.encode('ascii'))
            if {'backend': backend.decode('ascii'), **remotes._decoded(backend, definition)} != target:
                raise SyncError('invalid_state', 'source remote definition changed during prepare')
            core.cas_source_validate(tx, (bytes.fromhex(args.source_id),))
            local = operation.local(source, sync.receiver_identity(source), None,
                [{'kind': args.ref_kind, 'name': args.ref, 'expected': args.expected}])
        selection = {'root': args.source_id, 'stream_sha256': None, 'manifest_sha256': None}
    state.mkdir()  # Never reuse an old intent or overwrite another operation.
    if not packed:
        manifest = capture(args.repo, bytes.fromhex(args.source_id), Files(state / 'data'), args.map_size,
                           ref_kind=args.ref_kind)
        selection = {'root': manifest.root, 'stream_sha256': manifest.stream_hash,
                     'manifest_sha256': manifest.digest}
    intent = operation.scalar('push', target, args.ref_kind, args.ref, args.expected,
        selection, operation_id=args.operation_id, force=args.force, local=local)
    sync.save_state(state, intent)
    return selection['root']


def _lookup(args):
    # incremental_sync.resume binds unbound states. Lookup instead validates any
    # existing binding without creating one: no source/payload or local-repository
    # records/transactions, no state writes, definition reread or publication.
    with operation.State(args.state) as saved:
        intent = saved.intent
        if intent['action'] != 'push':
            raise UsageError('lookup requires a saved push intent')
        _cache_guard(intent['target'], args)
        with sync.endpoint(intent['target'], args) as remote:
            caps = sync.check_capabilities(remote.capabilities(), 'tag' if any(row['kind'] == 'tag' for row in intent['updates']) else 'head')
            saved.bind(caps['identity'], check=True)
            if len(intent['updates']) != 1 or intent['updates'][0]['op'] == 'delete':
                from ._atomic_sync import check_endpoint
                check_endpoint(remote)
                result = remote.lookup_batch(intent)
            else:
                result = {'id': remote.lookup(intent)}
        saved.info
        return result


def _sync(args):
    command = args.command
    if command == 'fetch' and args.all:
        from ._porcelain import Repository
        with Repository(args.repo, map_size=args.map_size) as repo:
            try:
                result = repo.remotes[args.remote].fetch(state=args.state, **_sync_options(args))
                return {kind: {name: commit.id.hex() for name, commit in values.items()} for kind, values in result.items()}
            except DmlError as error:
                if getattr(error, 'operation', None) is not None:
                    print(f'state: {error.operation.state_path}', file=sys.stderr)
                raise
    if command in ('resume', 'lookup') or command == 'push' and args.remote is None:
        intent = sync.load_state(args.state)
        _cache_guard(intent['target'], args)
        if command == 'lookup':
            return _lookup(args)
        if command == 'push' and intent['action'] != 'push':
            raise UsageError('push requires a saved push intent')
        if intent['local'] is not None and intent['local']['definition'] is not None:
            from ._porcelain import Repository
            from ._porcelain_sync import SyncOperation
            with Repository(intent['local']['repository'], map_size=args.map_size) as repo:
                result = SyncOperation.load(args.state, repository=repo, **_sync_options(args)).resume()
                if isinstance(result, dict):
                    return {kind: {name: commit.id.hex() for name, commit in values.items()} for kind, values in result.items()}
                return {'id': result.id.hex()}
        result = sync.resume(args.state, args)
        return result if isinstance(result, dict) else {'id': result}
    target = _resolve(args)
    kind = args.ref_kind
    sync.validate_ref_target(target, 'tag' if kind in ('tag', 'all') else 'head')
    if command in ('prepare', 'push') and kind == 'tag' and args.expected is not None:
        raise UsageError('tag publication requires --expected absent')
    _cache_guard(target, args)
    if command in ('tip', 'ls-remote'):
        with sync.endpoint(target, args) as remote:
            sync.check_capabilities(remote.capabilities(), 'tag' if kind in ('tag', 'all') else 'head')
            if command == 'tip':
                return {'id': (remote.tip_tag if kind == 'tag' else remote.tip)(args.ref)}
            if kind == 'head':
                return [{'name': name, 'id': identifier} for name, identifier in sorted(remote.list_heads().items())]
            refs = remote.list_refs()
            if kind == 'tag':
                return [{'name': name, 'id': identifier} for name, identifier in sorted(refs['tags'].items())]
            return [{'kind': label, 'name': name, 'id': identifier}
                    for label, group in (('head', refs['heads']), ('tag', refs['tags']))
                    for name, identifier in sorted(group.items())]
    if command in ('prepare', 'push'):
        root = _prepare(args, target)
        return {'id': root if command == 'prepare' else sync.resume(args.state, args)}
    state = Path(args.state)
    if state.exists():
        raise SyncError('invalid_state', 'fresh state directory')
    with sync.endpoint(target, args) as remote:
        caps = sync.check_capabilities(remote.capabilities(), kind)
        from ._sync_driver import select_scalar
        selection = select_scalar(remote, kind, args.ref, args.source_id, target)
        if selection['root'] != args.source_id:
            _failure('invalid_state', 'source selection changed')
    receiving = str(Path(args.repo).resolve(strict=True))
    guards = [{'kind': kind, 'name': args.ref, 'expected': args.expected}]
    local = operation.local(receiving, sync.receiver_identity(receiving), args.remote, guards,
        definition={'backend': target['backend'], 'target': {key: value for key, value in target.items() if key != 'backend'}})
    intent = operation.scalar('fetch', target, kind, args.ref, args.expected, selection, local=local)
    state.mkdir()
    sync.save_state(state, intent)
    sync.bind_state(state, intent, caps, local['repository_identity'])
    from ._porcelain import Repository
    from ._porcelain_sync import SyncOperation
    with Repository(receiving, map_size=args.map_size) as repo:
        result = SyncOperation.load(state, repository=repo, **_sync_options(args)).resume()
    return {'id': result.id.hex()}


def _push_batch(args):
    from . import _atomic_sync as batch
    updates = args.batch_updates
    target = _resolve(args)
    _cache_guard(target, args)
    if target['backend'] == 'filesystem' and os.path.samefile(Path(args.repo) / 'data.mdb', Path(target['repository']) / 'data.mdb'):
        raise SyncError('invalid_argument', 'filesystem self-synchronization is unsupported')
    state = Path(args.state)
    if os.path.lexists(state):
        raise SyncError('invalid_state', 'fresh state directory')
    with sync.endpoint(target, args) as endpoint:
        batch.check_endpoint(endpoint)
        packed = hasattr(endpoint, 'store')
        if any(row['op'] == 'force_put' for row in updates) and 'force_push' not in endpoint.features:
            raise SyncError('unsupported_profile', 'guarded batch force')
    local = None
    if packed:
        source = str(Path(args.repo).resolve(strict=True))
        with _repo(source, args) as repo, _txn(repo) as tx:
            backend, definition = core.txn_remote_get(tx, args.remote.encode('ascii'))
            if {'backend': backend.decode('ascii'), **remotes._decoded(backend, definition)} != target:
                raise SyncError('invalid_state', 'source remote definition changed during prepare')
            core.cas_source_validate(tx, tuple(bytes.fromhex(root) for root in batch.roots_for(updates)))
            local = operation.local(source, sync.receiver_identity(source), None, updates)
        selection = {'pointers': [], 'stream_sha256': None, 'manifest_sha256': None}
    state.mkdir()
    if not packed:
        selection = batch.capture_batch(args.repo, updates, Files(state / 'data'), args.map_size)
    intent = operation.make('push', target, updates, selection, operation_id=args.operation_id, local=local)
    sync.save_state(state, intent)
    return sync.resume(state, args, batch_result=True)


def _delete_remote_ref(args):
    target = _resolve(args)
    sync.validate_ref_target(target, args.ref_kind)
    _cache_guard(target, args)
    if target['backend'] == 'filesystem':
        try:
            same = os.path.samefile(Path(args.repo) / 'data.mdb', Path(target['repository']) / 'data.mdb')
        except FileNotFoundError:
            same = False
        if same:
            raise SyncError('invalid_argument', 'filesystem self-deletion is unsupported')
    with sync.endpoint(target, args) as remote:
        sync.check_capabilities(remote.capabilities(), args.ref_kind)
        (remote.delete_tag if args.ref_kind == 'tag' else remote.delete_head)(args.name, args.expected)
    return {**({'ref_kind': 'tag'} if args.ref_kind == 'tag' else {}),
            'remote': args.remote, 'name': args.name, 'id': args.expected}


def _merge_result(head, result):
    return {'head': head, 'outcome': result.outcome, 'old': result.old.hex(),
            'new': result.new.hex(), 'parents': [identifier.hex() for identifier in result.parents]}


def _merge_command(args):
    with _repo(args.repo, args) as repo:
        with _txn(repo) as txn:
            ours = _raw(args.expected) if args.expected is not None else core.txn_ref_get(txn, args.head.encode('ascii'))
            if args.commit is not None:
                theirs = _raw(args.commit)
            elif args.tag is not None:
                theirs = core.txn_tag_get(txn, args.tag.encode('ascii'))
            elif args.tracking is not None:
                theirs = core.txn_tracking_ref_get(txn, *(value.encode('ascii') for value in args.tracking))
            else:
                theirs = core.txn_ref_get(txn, args.source.encode('ascii'))
        with _txn(repo, True) as txn:
            result = _merge.merge(txn, args.head.encode('ascii'), ours, theirs,
                                  ff_only=args.ff_only, strict=args.strict)
    return _merge_result(args.head, result)


def _sync_options(args):
    return {key: getattr(args, key) for key in
            ('timeout', 'ssh_config', 'pack_cache', 'piece_budget', 'runtime_options')}


def _pull(args):
    from ._porcelain import Repository
    head = args.into or args.ref
    with Repository(args.repo, map_size=args.map_size) as repo:
        # Pin before endpoint IO; even an explicit stale guard must not be
        # refreshed after a successful tracking-only fetch.
        ours = _raw(args.expected) if args.expected is not None else repo.refs.heads[head].id
        remote = repo.remotes[args.remote]
        try:
            fetched = remote.refs.heads[args.ref].fetch(state=args.state, **_sync_options(args))
        except DmlError as error:
            if getattr(error, 'operation', None) is not None:
                print(f'state: {error.operation.state_path}', file=sys.stderr)
            raise
        with repo._transaction(write=True) as txn:
            result = _merge.merge(txn, head.encode('ascii'), ours, fetched.id,
                                  ff_only=not(args.merge or args.strict), strict=args.strict)
    return _merge_result(head, result)


def _maintenance_target(args):
    target = _resolve(args)
    _cache_guard(target, args)
    if target['backend'] == 'filesystem' and os.path.samefile(
            Path(args.repo) / 'data.mdb', Path(target['repository']) / 'data.mdb'):
        raise SyncError('invalid_argument', 'filesystem self-maintenance is unsupported')
    return target


def _repack(args):
    from ._porcelain import Repository
    with Repository(args.repo, map_size=args.map_size) as repo:
        return repo.remotes[args.remote].repack(pack_cache=args.pack_cache, timeout=args.timeout,
                                               runtime_options=args.runtime_options)


def _remote_gc(args):
    from ._object_store import ObjectStoreEndpoint
    target = _maintenance_target(args)
    with sync.endpoint(target, args) as remote:
        sync.check_capabilities(remote.capabilities())
        if isinstance(remote, ObjectStoreEndpoint):
            if args.collect:
                raise UsageError('CAS collection requires --expected TOKEN --quiescent, not --collect')
            if args.inspect:
                return remote.gc_inspect(deep=args.deep)
            return remote.gc_collect(args.expected, args.quiescent, deep=args.deep)
        if not hasattr(remote, 'gc_inspect'):
            raise SyncError('unsupported_profile', 'remote native GC')
        if args.expected is not None or args.quiescent or args.deep:
            raise UsageError('native collection requires --collect; CAS guards/depth do not apply')
        if args.inspect:
            return remote.gc_inspect()
        return remote.gc_collect()


def _staging(args):
    from . import _staging_admin
    if args.remote is None:
        if args.staging_command == 'inspect':
            return _staging_admin.inspect(args.repo)
        return _staging_admin.cleanup(args.repo, args.expected, args.quiescent)
    from ._object_store import ObjectStoreEndpoint
    target = _maintenance_target(args)
    with sync.endpoint(target, args) as remote:
        sync.check_capabilities(remote.capabilities())
        if isinstance(remote, ObjectStoreEndpoint) or not hasattr(remote, 'staging_inspect'):
            raise SyncError('unsupported_profile', 'remote native staging administration')
        if args.staging_command == 'inspect':
            return remote.staging_inspect()
        return remote.staging_cleanup(args.expected, args.quiescent)


def _receipts(args):
    def execute(remote):
        action = args.receipt_command
        if action == 'list':
            return remote.list_receipts()
        if action == 'inspect':
            return remote.inspect_receipt(args.operation_id)
        if action == 'ttl':
            if not hasattr(remote, 'set_receipt_ttl'):
                raise SyncError('unsupported_profile', 'TTL policy configuration requires a CAS store')
            return {'receipt_ttl_seconds': remote.set_receipt_ttl(args.policy)}
        if args.older_than is not None:
            import time
            now = int(time.time())
            return {'removed': 0 if args.older_than > now else remote.prune_receipts_older_than(now - args.older_than)}
        remote.prune_receipt(args.operation_id, args.expected)
        return {'operation_id': args.operation_id}
    if args.remote is None:
        return execute(sync.LocalEndpoint(args.repo, args.map_size))
    target = _resolve(args)
    _cache_guard(target, args)
    with sync.endpoint(target, args) as remote:
        sync.check_capabilities(remote.capabilities())
        return execute(remote)


def _execute(args):
    command = args.command
    if command == 'version':
        try:
            package = metadata.version('daggerml')
        except metadata.PackageNotFoundError:
            package = core.VERSION  # An uninstalled Meson build of the same sources.
        return {'library': core.VERSION, 'package': package}, 0
    if command == 'serve':
        if args.pack_cache is not None or args.json:
            raise UsageError('serve does not accept --json or --pack-cache')
        from ._incremental_ssh import serve
        serve(args.path, args.map_size, receipt_ttl_seconds=args.receipt_ttl,
              allow_gc=args.allow_gc, allow_staging_cleanup=args.allow_staging_cleanup)
        return None, 0
    if command in ('tip', 'ls-remote', 'prepare', 'push', 'fetch', 'resume', 'lookup'):
        return _sync(args), 0
    if command == 'push-batch':
        return _push_batch(args), 0
    if command == 'merge':
        return _merge_command(args), 0
    if command == 'pull':
        return _pull(args), 0
    if command == 'receipt':
        return _receipts(args), 0
    if command == 'repack':
        return _repack(args), 0
    if command == 'gc' and args.remote is not None:
        return _remote_gc(args), 0
    if command == 'ref' and args.ref_command == 'delete' and args.remote is not None:
        return _delete_remote_ref(args), 0
    if command == 'state':
        from dataclasses import asdict
        from . import _state_admin
        report = (_state_admin._inspect(args.path) if args.state_command == 'inspect' else
                  _state_admin._cleanup(args.path, args.expected, args.include_unresolved))
        return asdict(report), 0
    if command == 'staging':
        return _staging(args), 0
    if command == 'init':
        with _repo(args.path, args, True) as repo:
            return {'path': str(Path(args.path).absolute()), 'schema': core.repo_schema(repo)}, 0
    with _repo(args.repo, args, read_only=command in ('stats', 'compact')) as repo:
        if command == 'schema':
            return {'schema': core.repo_schema(repo)}, 0
        if command == 'compact':
            result = {'path': str(Path(args.destination).absolute())}
            core.repo_compact(repo, args.destination)
            return result, 0
        if command == 'remote':
            return _remote(repo, args), 0
        if command == 'apply':
            core.repo_apply_tracking(repo, args.remote.encode('ascii'), args.tracking_ref.encode('ascii'),
                                     _raw(args.inspected), args.head.encode('ascii'), _raw(args.expected))
            return {'head': args.head, 'id': args.inspected}, 0
        write = command == 'gc' or command == 'ref' and args.ref_command != 'get' or command == 'tracking' and args.tracking_command == 'delete'
        with _txn(repo, write) as txn:
            if command == 'stats':
                return core.txn_stats(txn), 0
            if command == 'check':
                if args.unreachable:
                    report, detached = core.txn_check_integrity(txn, True)
                    result = {'report': report, 'unreachable': sorted(
                        ({'type': _TYPES[tag], 'id': identifier.hex()} for tag, identifier in detached),
                        key=lambda row: (row['type'], row['id']))}
                else:
                    report = core.txn_check_integrity(txn)
                    result = {'report': report}
                return result, int(any(report[key] for key in _DAMAGE))
            if command == 'gc':
                return {'removed': core.txn_collect_garbage(txn)}, 0
            if command == 'heads':
                return _heads(core.txn_ref_list(txn)), 0
            if command == 'tracking':
                remote = args.remote.encode('ascii') if args.remote is not None else None
                if args.tracking_command == 'list':
                    return _tracking(core.txn_tracking_ref_list(txn, remote)), 0
                name = args.name.encode('ascii')
                if args.tracking_command == 'get':
                    identifier = core.txn_tracking_ref_get(txn, remote, name).hex()
                else:
                    identifier = args.expected
                    core.txn_tracking_ref_delete_expected(txn, remote, name, _raw(identifier))
                return {'remote': args.remote, 'name': args.name, 'id': identifier}, 0
            if command == 'ref':
                name = args.name.encode('ascii')
                if args.ref_command == 'get':
                    identifier = core.txn_ref_get(txn, name).hex()
                elif args.ref_command == 'delete':
                    identifier = args.expected
                    (core.txn_tag_delete_expected if args.ref_kind == 'tag' else core.txn_ref_delete_expected)(
                        txn, name, _raw(identifier))
                    if args.ref_kind == 'tag':
                        return {'name': args.name, 'id': identifier, 'ref_kind': 'tag'}, 0
                else:
                    identifier = args.id
                    if args.ref_command == 'update':
                        core.txn_ref_update_expected(txn, core.REF_HEAD, name,
                                                     _raw(identifier), _raw(args.expected))
                    else:
                        core.txn_ref_create(txn, name, _raw(identifier))
                return {'name': args.name, 'id': identifier}, 0
            if command == 'inspect':
                kind = args.inspect_command
                if kind == 'head':
                    identifier = core.txn_ref_get(txn, args.name.encode('ascii')).hex()
                    return {**_inspect(txn, 'commit', identifier), 'name': args.name}, 0
                if kind == 'tracking':
                    identifier = core.txn_tracking_ref_get(txn, args.remote.encode('ascii'), args.name.encode('ascii')).hex()
                    return {**_inspect(txn, 'commit', identifier), 'name': args.name, 'remote': args.remote}, 0
                return _inspect(txn, kind, args.id), 0
            if args.commit is not None:
                root = args.commit
            elif args.tracking is not None:
                root = core.txn_tracking_ref_get(txn, *(value.encode('ascii') for value in args.tracking)).hex()
            else:
                root = core.txn_ref_get(txn, args.head.encode('ascii')).hex()
            return _log(txn, root, args), 0


def _parser():
    parser = _ArgumentParser(prog='dml', description=__doc__)
    parser.add_argument('-R', '--repo', default='.', metavar='PATH', help='exact local repository path (no parent search)')
    parser.add_argument('--map-size', type=_positive, default=DEFAULT_MAP_SIZE, metavar='BYTES', help='explicit LMDB capacity; no auto-growth')
    parser.add_argument('--json', action='store_true', help='deterministic JSON stdout')
    parser.add_argument('--ssh-config', help='ephemeral trusted OpenSSH configuration')
    parser.add_argument('--timeout', type=_timeout, default=120.0)
    parser.add_argument('--piece-budget', type=_nonnegative)
    parser.add_argument('--pack-cache', metavar='PATH')
    parser.add_argument('--runtime-option', action='append', default=[], metavar='KEY=JSON')
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('version', 'schema', 'stats', 'heads'):
        commands.add_parser(name)
    repack = commands.add_parser('repack', help='online native packed CAS consolidation; never deletes objects')
    repack.add_argument('--remote', type=_name, required=True, help='named packed CAS endpoint')
    gc = commands.add_parser('gc', help='explicit local, native remote, or guarded CAS collection')
    gc.add_argument('--remote', type=_name, help='named native repository or CAS endpoint')
    gc.add_argument('--inspect', action='store_true', help='read-only native integrity/stats or CAS inventory/token')
    gc.add_argument('--collect', action='store_true', help='explicit native remote collection (requires server privilege)')
    gc.add_argument('--expected', type=_gc_token, metavar='TOKEN', help='exact CAS GC token from inspection')
    gc.add_argument('--quiescent', action='store_true', help='assert ALL endpoint users stopped; NOT a lock')
    gc.add_argument('--deep', action='store_true', help='independent packed body and full-closure audit; part of the token')
    commands.add_parser('compact', help='create a validated compact copy; never replace the source').add_argument(
        'destination', metavar='DEST', help='new or empty local destination directory')
    commands.add_parser('init').add_argument('path', metavar='PATH')
    serve = commands.add_parser('serve')
    serve.add_argument('path', metavar='REPO_PATH')
    serve.add_argument('--receipt-ttl', type=_duration, default=0, metavar='DURATION', help='opt-in native receipt expiry; default off')
    serve.add_argument('--allow-gc', action='store_true', help='opt in to native GC inspection and collection; default off')
    serve.add_argument('--allow-staging-cleanup', action='store_true', help='opt in to staging inspection and guarded cleanup; default off')
    commands.add_parser('check').add_argument('--unreachable', action='store_true')
    state = commands.add_parser('state', help='offline inspection and guarded caller-state cleanup; never retries sync')
    states = state.add_subparsers(dest='state_command', required=True)
    state_inspect = states.add_parser('inspect')
    state_inspect.add_argument('path')
    state_cleanup = states.add_parser('cleanup')
    state_cleanup.add_argument('path')
    state_cleanup.add_argument('--expected', type=_staging_token, required=True, metavar='TOKEN')
    state_cleanup.add_argument('--include-unresolved', action='store_true')

    staging = commands.add_parser('staging', help='local or privilege-gated native remote external sidecar; never caller --state')
    stages = staging.add_subparsers(dest='staging_command', required=True)
    inspection = stages.add_parser('inspect', help='read-only inventory, issues and exact cleanup token; no LMDB open')
    inspection.add_argument('--remote', type=_name, help='named native endpoint; CAS staging is unsupported')
    cleanup = stages.add_parser('cleanup', help='remove recognized sidecar files only after stopping every staging user')
    cleanup.add_argument('--remote', type=_name, help='named native endpoint; CAS staging is unsupported')
    cleanup.add_argument('--expected', type=_staging_token, required=True, metavar='TOKEN')
    cleanup.add_argument('--quiescent', action='store_true', required=True,
                         help='assert all sync users are stopped and paths remain trusted/stable; NOT a process lock')
    receipts = commands.add_parser('receipt', help='inspect or explicitly relinquish historical push acknowledgements')
    receipt = receipts.add_subparsers(dest='receipt_command', required=True)
    ttl = receipt.add_parser('ttl', help='configure CAS receipt TTL; default off')
    ttl.add_argument('--remote', type=_name)
    ttl.add_argument('policy', type=lambda text: None if text == 'off' else _duration(text))
    for name in ('list', 'inspect', 'prune'):
        command = receipt.add_parser(name, help=('guarded deletion; NOT cancellation; never reuse operation IDs'
                                                if name == 'prune' else None))
        command.add_argument('--remote', type=_name, help='named endpoint (default: exact local repository)')
        if name != 'list':
            command.add_argument('operation_id', type=_name, **({'nargs': '?'} if name == 'prune' else {}))
        if name == 'prune':
            command.add_argument('--expected', type=_receipt_token, metavar='TOKEN',
                                 help='exact token returned by receipt inspection; no blind deletion')
            command.add_argument('--older-than', type=_duration, metavar='DURATION', help='explicit inclusive age pruning')
    ref = commands.add_parser('ref').add_subparsers(dest='ref_command', required=True)
    for name in ('get', 'create', 'update', 'delete'):
        command = ref.add_parser(name)
        command.add_argument('name', type=_name)
        if name in ('create', 'update'):
            command.add_argument('id', type=_id, metavar='COMMIT_ID')
        if name == 'delete':
            command.add_argument('--remote', type=_name, help='delete only this named endpoint ref; never local tracking')
            command.add_argument('--ref-kind', choices=('head', 'tag'), default='head')
        if name in ('update', 'delete'):
            command.add_argument('--expected', type=_delete_expected if name == 'delete' else _id,
                                 required=True, metavar='ID')
    tracking = commands.add_parser('tracking').add_subparsers(dest='tracking_command', required=True)
    for name in ('list', 'get', 'delete'):
        command = tracking.add_parser(name)
        command.add_argument('remote', type=_name, **({'nargs': '?'} if name == 'list' else {}))
        if name != 'list':
            command.add_argument('name', type=_name)
        if name == 'delete':
            command.add_argument('--expected', type=_id, required=True)
    apply = commands.add_parser('apply')
    apply.add_argument('remote', type=_name)
    apply.add_argument('tracking_ref', type=_name)
    apply.add_argument('--inspected', type=_id, required=True)
    apply.add_argument('head', type=_name)
    apply.add_argument('--expected', type=_expected, required=True)
    merge = commands.add_parser('merge', help='guarded local merge using the shared native merge service')
    merge.add_argument('head', type=_name)
    source = merge.add_mutually_exclusive_group(required=True)
    source.add_argument('source', nargs='?', type=_name, metavar='SOURCE_HEAD')
    source.add_argument('--commit', type=_id, metavar='ID')
    source.add_argument('--tag', type=_name)
    source.add_argument('--tracking', nargs=2, type=_name, metavar=('REMOTE', 'NAME'))
    policy = merge.add_mutually_exclusive_group()
    policy.add_argument('--ff-only', action='store_true')
    policy.add_argument('--strict', action='store_true')
    merge.add_argument('--expected', type=_id, metavar='ID')
    pull = commands.add_parser('pull', help='tracking-only fetch followed by a guarded merge; ff-only by default')
    pull.add_argument('remote', type=_name)
    pull.add_argument('ref', type=_name)
    pull.add_argument('--into', type=_name, metavar='HEAD')
    policy = pull.add_mutually_exclusive_group()
    policy.add_argument('--ff-only', action='store_true')
    policy.add_argument('--merge', action='store_true')
    pull.add_argument('--strict', action='store_true')
    pull.add_argument('--expected', type=_id, metavar='ID')
    pull.add_argument('--state', metavar='DIR')
    log = commands.add_parser('log')
    selection = log.add_mutually_exclusive_group(required=True)
    selection.add_argument('head', nargs='?', type=_name)
    selection.add_argument('--tracking', nargs=2, type=_name, metavar=('REMOTE', 'NAME'))
    selection.add_argument('--commit', type=_id, metavar='ID')
    log.add_argument('--all-parents', action='store_true')
    log.add_argument('--max-count', type=_nonnegative, default=100)
    inspect = commands.add_parser('inspect').add_subparsers(dest='inspect_command', required=True)
    for name in ('commit', 'tree', 'dag', 'node', 'datum', 'head', 'tracking'):
        command = inspect.add_parser(name)
        if name == 'tracking':
            command.add_argument('remote', type=_name)
        command.add_argument('name' if name in ('head', 'tracking') else 'id', type=_name if name in ('head', 'tracking') else _id)
    remote = commands.add_parser('remote').add_subparsers(dest='remote_command', required=True)
    for name in ('add', 'list', 'show', 'remove', 'retarget'):
        command = remote.add_parser(name)
        if name != 'list':
            command.add_argument('name', type=_name)
        if name in ('add', 'retarget'):
            command.add_argument('--backend', type=_name, required=True)
            for field in ('repository', 'host', 'bucket', 'prefix', 'region', 'target-json'):
                command.add_argument('--' + field)
        if name in ('remove', 'retarget'):
            command.add_argument('--prune-tracking', action='append', default=[], metavar='REF=COMMIT_ID')
            command.add_argument('--expected-backend', type=_name)
            command.add_argument('--expected-target-json', metavar='JSON')
    atomic = commands.add_parser('push-batch', help='one atomic typed push/delete batch')
    atomic.add_argument('remote', type=_name)
    plans = atomic.add_mutually_exclusive_group(required=True)
    plans.add_argument('--plan', metavar='JSON_FILE', help='JSON array of typed update descriptors')
    plans.add_argument('--update', action='append', metavar='JSON_DESCRIPTOR', help='repeat for each typed update')
    atomic.add_argument('--operation-id', type=_name, required=True)
    atomic.add_argument('--state', required=True, metavar='DIR')
    for name in ('tip', 'ls-remote', 'prepare', 'push', 'fetch'):
        command = commands.add_parser(name)
        command.add_argument('--ref-kind', choices=('head', 'tag', 'all') if name == 'ls-remote' else ('head', 'tag'),
                             default=None if name in ('push', 'fetch') else 'head', help='explicit ref kind; executable tags require negotiated support')
        command.add_argument('remote', type=_name, **({'nargs': '?'} if name == 'push' else {}))
        if name != 'ls-remote':
            command.add_argument('ref', type=_name, **({'nargs': '?'} if name in ('push', 'fetch') else {}))
        if name in ('prepare', 'push', 'fetch'):
            command.add_argument('--source-id', type=_id, required=name == 'prepare')
            command.add_argument('--expected', type=_expected, required=name == 'prepare', default=_UNSET)
            if name == 'fetch':
                command.add_argument('--all', action='store_true', help='atomically receive all heads and tags')
            if name != 'fetch':
                command.add_argument('--force', action='store_true', help='heads only; requires an exact expected lease')
                command.add_argument('--operation-id', type=_name, required=name != 'push')
            command.add_argument('--state', required=True, metavar='DIR')
    for name in ('resume', 'lookup'):
        command = commands.add_parser(name)
        command.add_argument('state_positional', nargs='?', metavar='DIR')
        command.add_argument('--state', metavar='DIR')
    return parser


def _duration(text):
    from ._push_receipts import duration
    try:
        return duration(text)
    except SyncError as error:
        raise argparse.ArgumentTypeError('expected positive <N>s|m|h|d') from error


def _validate(args):
    if not 1 << 20 <= args.map_size <= sys.maxsize:
        raise UsageError('--map-size must be between 1048576 and the platform address-size limit')
    args.runtime_options = {}
    for option in args.runtime_option:
        key, separator, value = option.partition('=')
        if not separator or not key or key in args.runtime_options:
            raise UsageError('--runtime-option requires unique KEY=JSON pairs')
        try:
            args.runtime_options[key] = decoded(value.encode('utf-8'), require_canonical=False)
        except (SyncError, ValueError, UnicodeError, RecursionError) as error:
            raise UsageError('--runtime-option requires a finite JSON value') from error
    if args.command == 'receipt' and args.receipt_command == 'prune':
        if args.older_than is not None:
            if args.operation_id is not None or args.expected is not None:
                raise UsageError('--older-than cannot be combined with operation ID or --expected')
        elif args.operation_id is None or args.expected is None:
            raise UsageError('prune requires OPERATION_ID --expected TOKEN or --older-than DURATION')
    if args.command == 'push-batch':
        from . import _atomic_sync as batch
        try:
            args.batch_updates = (read_json(args.plan, batch.JSON_MAX, require_canonical=False) if args.plan is not None else
                [decoded(value.encode('utf-8'), require_canonical=False) for value in args.update])
            batch.validate_updates(args.batch_updates)
            if len(encoded(args.batch_updates)) > batch.JSON_MAX:
                raise ValueError('batch plan exceeds control bound')
        except (SyncError, ValueError, UnicodeError, RecursionError) as error:
            raise UsageError('batch plan requires 1..256 unique, guarded typed update descriptors') from error
    if args.command == 'fetch':
        if args.all:
            if args.ref is not None or args.source_id is not None or args.expected is not _UNSET or args.ref_kind is not None:
                raise UsageError('fetch --all cannot be combined with per-ref selectors or guards')
        elif args.ref is None or args.source_id is None or args.expected is _UNSET:
            raise UsageError('fetch requires REF --source-id --expected, or --all')
        else:
            args.ref_kind = args.ref_kind or 'head'
    if args.command in ('prepare', 'push') and args.force:
        if args.remote is None or args.ref_kind == 'tag' or args.expected in (_UNSET, None):
            raise UsageError('--force requires a head and an exact --expected lease; not saved-state execution')
    if args.command == 'pull' and args.ff_only and args.strict:
        raise UsageError('pull --ff-only cannot be combined with --strict')
    if args.command == 'state':
        if args.pack_cache is not None or args.piece_budget is not None or args.runtime_option or args.ssh_config:
            raise UsageError('state administration rejects transport runtime options')
    if args.command == 'staging':
        if args.pack_cache is not None or args.piece_budget is not None:
            raise UsageError('staging rejects pack-cache and piece-budget')
        if args.remote is None and (args.ssh_config is not None or args.runtime_options):
            raise UsageError('local staging rejects transport runtime options')
    if args.command == 'repack' and (args.piece_budget is not None or args.ssh_config is not None):
        raise UsageError('repack rejects piece-budget and ssh-config')
    if args.command == 'gc':
        if args.pack_cache is not None or args.piece_budget is not None:
            raise UsageError('GC rejects pack-cache and piece-budget')
        if args.remote is None:
            if args.inspect or args.collect or args.expected is not None or args.quiescent or args.deep:
                raise UsageError('GC inspection/guard/quiescence/depth require --remote')
        else:
            if args.inspect:
                if args.collect or args.expected is not None or args.quiescent:
                    raise UsageError('GC --inspect cannot be mixed with execution guards')
            elif args.collect:
                if args.expected is not None or args.quiescent:
                    raise UsageError('native --collect cannot be mixed with CAS guards')
            elif args.expected is None or not args.quiescent:
                raise UsageError('remote GC requires --inspect, native --collect, or CAS --expected TOKEN --quiescent')
    if args.command in ('resume', 'lookup'):
        if (args.state is None) == (args.state_positional is None):
            raise UsageError('supply exactly one state directory, positional or --state')
        args.state = args.state or args.state_positional
    if args.command == 'push':
        if args.remote is None:
            if args.expected is not _UNSET or any(value is not None for value in (args.ref, args.source_id, args.operation_id, args.ref_kind)) or args.force:
                raise UsageError('push --state cannot be mixed with one-shot operands or --ref-kind')
        elif args.ref is None or args.source_id is None or args.operation_id is None or args.expected is _UNSET:
            raise UsageError('one-shot push requires REMOTE REF --source-id --expected --operation-id --state')
        else:
            args.ref_kind = args.ref_kind or 'head'
    if args.command == 'remote':
        if args.remote_command in ('add', 'retarget'):
            args.target = _target(args)
        if args.remote_command in ('remove', 'retarget'):
            if (args.expected_backend is None) != (args.expected_target_json is None):
                raise UsageError('--expected-backend and --expected-target-json must be supplied together')
            _prunes(args)


def _text(value):
    if isinstance(value, list):
        return '\n'.join(_text(item) for item in value)
    if isinstance(value, dict) and set(value) <= {'name', 'remote', 'id'} and 'id' in value:
        return ' '.join(str(value[key]) for key in ('remote', 'name', 'id') if key in value)
    if isinstance(value, dict) and set(value) == {'id'}:
        return value['id']
    return json.dumps(value, sort_keys=True, ensure_ascii=True, allow_nan=False, indent=2)


def main(argv=None):
    parser = _parser()
    args = parser.parse_args(argv)
    try:
        _validate(args)
        value, status = _execute(args)
        if value is not None:
            print(json.dumps(value, sort_keys=True, separators=(',', ':'), ensure_ascii=True, allow_nan=False)
                  if args.json else _text(value))
        if status:
            print('repository: integrity_error', file=sys.stderr)
        return status
    except UsageError as error:
        parser.error(str(error))
    except core.Error as error:
        print(f'repository: {error.args[0]}', file=sys.stderr)
        if getattr(error, 'cleanup_native_code', 0):
            print(f'repository cleanup: {error.cleanup_detail} (native {error.cleanup_native_code})', file=sys.stderr)
        return 1
    except SyncError as error:
        print(f'sync: {error.status}', file=sys.stderr)
        return 1
    except DmlError as error:
        print(f'repository: {error.status}', file=sys.stderr)
        return 1
    except (OSError, ValueError, UnicodeError) as error:
        print(f'repository: {"not_found" if isinstance(error, FileNotFoundError) else "storage_error"}', file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print('sync: interrupted', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
