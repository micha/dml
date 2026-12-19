"""Manage DaggerML repositories and synchronize with named remotes."""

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
import textwrap

from . import core, _incremental_sync as sync, _operation as operation, _merge, remotes
from ._porcelain_errors import DmlError
from ._incremental_files import capture
from ._sync_files import Files, SyncError, decoded, encoded, read_json

DEFAULT_MAP_SIZE = 64 << 20
_UNSET = object()
_TYPES = {getattr(core, 'REC_' + name.upper()): name
          for name in ('datum', 'node', 'dag', 'tree', 'commit')}
_KINDS = {getattr(core, 'DATUM_' + name.upper()): name
          for name in ('null', 'bool', 'i64', 'f64', 'bytes', 'string', 'uri', 'list', 'set', 'map', 'error', 'multiset')}
_DAMAGE = ('broken_refs', 'invalid_entries', 'invalid_objects', 'broken_reachable_edges',
           'broken_unreachable_edges', 'broken_unreachable_objects')


class UsageError(ValueError):
    pass


class _HelpFormatter(argparse.RawDescriptionHelpFormatter):
    def __init__(self, prog):
        super().__init__(prog, width=80, max_help_position=28)

    def _split_lines(self, text, width):
        # Keep option names and default paths copyable across wrapped help lines.
        return textwrap.wrap(' '.join(text.split()), width,
                             break_on_hyphens=False, break_long_words=False)

    def _format_action(self, action):
        if not isinstance(action, argparse._SubParsersAction):
            return super()._format_action(action)
        # Render parser choices with shared summaries, not a long brace list.
        groups = getattr(action, 'help_groups', ((None, tuple(action.choices)),))
        rows = []
        for heading, names in groups:
            indent = self._current_indent
            if heading:
                rows.append(' ' * indent + heading + ':\n')
                indent += 2
            for name in names:
                summary = action.choices[name]._help_summary
                prefix = ' ' * indent + name.ljust(13)
                lines = self._split_lines(summary, self._width - len(prefix))
                rows.append(prefix + lines[0] + '\n')
                rows.extend(' ' * len(prefix) + line + '\n' for line in lines[1:])
            if heading:
                rows.append('\n')
        return ''.join(rows).rstrip() + '\n'


class _ArgumentParser(argparse.ArgumentParser):
    def __init__(self, *args, **kwargs):
        kwargs.setdefault('formatter_class', _HelpFormatter)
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


def _path_argument(parser, *args, completion='directory', **kwargs):
    action = parser.add_argument(*args, **kwargs)
    action.completion = completion
    return action


def _parser():
    parser = _ArgumentParser(prog='dml', description=__doc__)
    _path_argument(parser, '-R', '--repo', default='.', metavar='PATH')
    parser.add_argument('--map-size', type=_positive, default=DEFAULT_MAP_SIZE, metavar='BYTES')
    parser.add_argument('--json', action='store_true')
    _path_argument(parser, '--ssh-config', completion='file')
    parser.add_argument('--timeout', type=_timeout, default=120.0)
    parser.add_argument('--piece-budget', type=_nonnegative)
    _path_argument(parser, '--pack-cache', metavar='PATH')
    parser.add_argument('--runtime-option', action='append', default=[], metavar='KEY=JSON')
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('version', 'schema', 'stats', 'heads'):
        commands.add_parser(name)
    completion = commands.add_parser('completion')
    completion.add_argument('shell', choices=('bash',))
    repack = commands.add_parser('repack')
    repack.add_argument('--remote', type=_name, required=True)
    gc = commands.add_parser('gc')
    gc.add_argument('--remote', type=_name)
    gc.add_argument('--inspect', action='store_true')
    gc.add_argument('--collect', action='store_true')
    gc.add_argument('--expected', type=_gc_token, metavar='TOKEN')
    gc.add_argument('--quiescent', action='store_true')
    gc.add_argument('--deep', action='store_true')
    _path_argument(commands.add_parser('compact'), 'destination', metavar='DEST')
    _path_argument(commands.add_parser('init'), 'path', metavar='PATH')
    serve = commands.add_parser('serve')
    _path_argument(serve, 'path', metavar='REPO_PATH')
    serve.add_argument('--receipt-ttl', type=_duration, default=0, metavar='DURATION')
    serve.add_argument('--allow-gc', action='store_true')
    serve.add_argument('--allow-staging-cleanup', action='store_true')
    commands.add_parser('check').add_argument('--unreachable', action='store_true')
    state = commands.add_parser('state')
    states = state.add_subparsers(dest='state_command', required=True)
    state_inspect = states.add_parser('inspect')
    _path_argument(state_inspect, 'path')
    state_cleanup = states.add_parser('cleanup')
    _path_argument(state_cleanup, 'path')
    state_cleanup.add_argument('--expected', type=_staging_token, required=True, metavar='TOKEN')
    state_cleanup.add_argument('--include-unresolved', action='store_true')

    staging = commands.add_parser('staging')
    stages = staging.add_subparsers(dest='staging_command', required=True)
    inspection = stages.add_parser('inspect')
    inspection.add_argument('--remote', type=_name)
    cleanup = stages.add_parser('cleanup')
    cleanup.add_argument('--remote', type=_name)
    cleanup.add_argument('--expected', type=_staging_token, required=True, metavar='TOKEN')
    cleanup.add_argument('--quiescent', action='store_true', required=True)
    receipts = commands.add_parser('receipt')
    receipt = receipts.add_subparsers(dest='receipt_command', required=True)
    ttl = receipt.add_parser('ttl')
    ttl.add_argument('--remote', type=_name)
    ttl.add_argument('policy', type=lambda text: None if text == 'off' else _duration(text))
    for name in ('list', 'inspect', 'prune'):
        command = receipt.add_parser(name)
        command.add_argument('--remote', type=_name)
        if name != 'list':
            command.add_argument('operation_id', type=_name, **({'nargs': '?'} if name == 'prune' else {}))
        if name == 'prune':
            command.add_argument('--expected', type=_receipt_token, metavar='TOKEN')
            command.add_argument('--older-than', type=_duration, metavar='DURATION')
    ref = commands.add_parser('ref').add_subparsers(dest='ref_command', required=True)
    for name in ('get', 'create', 'update', 'delete'):
        command = ref.add_parser(name)
        command.add_argument('name', type=_name)
        if name in ('create', 'update'):
            command.add_argument('id', type=_id, metavar='COMMIT_ID')
        if name == 'delete':
            command.add_argument('--remote', type=_name)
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
    merge = commands.add_parser('merge')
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
    pull = commands.add_parser('pull')
    pull.add_argument('remote', type=_name)
    pull.add_argument('ref', type=_name)
    pull.add_argument('--into', type=_name, metavar='HEAD')
    policy = pull.add_mutually_exclusive_group()
    policy.add_argument('--ff-only', action='store_true')
    policy.add_argument('--merge', action='store_true')
    pull.add_argument('--strict', action='store_true')
    pull.add_argument('--expected', type=_id, metavar='ID')
    _path_argument(pull, '--state', metavar='DIR')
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
            _path_argument(command, '--repository')
            for field in ('host', 'bucket', 'prefix', 'region', 'target-json'):
                command.add_argument('--' + field)
        if name in ('remove', 'retarget'):
            command.add_argument('--prune-tracking', action='append', default=[], metavar='REF=COMMIT_ID')
            command.add_argument('--expected-backend', type=_name)
            command.add_argument('--expected-target-json', metavar='JSON')
    atomic = commands.add_parser('push-batch')
    atomic.add_argument('remote', type=_name)
    plans = atomic.add_mutually_exclusive_group(required=True)
    _path_argument(plans, '--plan', completion='file', metavar='JSON_FILE')
    plans.add_argument('--update', action='append', metavar='JSON_DESCRIPTOR')
    atomic.add_argument('--operation-id', type=_name, required=True)
    _path_argument(atomic, '--state', required=True, metavar='DIR')
    for name in ('tip', 'ls-remote', 'prepare', 'push', 'fetch'):
        command = commands.add_parser(name)
        command.add_argument('--ref-kind', choices=('head', 'tag', 'all') if name == 'ls-remote' else ('head', 'tag'),
                             default=None if name in ('push', 'fetch') else 'head')
        command.add_argument('remote', type=_name, **({'nargs': '?'} if name == 'push' else {}))
        if name != 'ls-remote':
            command.add_argument('ref', type=_name, **({'nargs': '?'} if name in ('push', 'fetch') else {}))
        if name in ('prepare', 'push', 'fetch'):
            command.add_argument('--source-id', type=_id, required=name == 'prepare')
            command.add_argument('--expected', type=_expected, required=name == 'prepare', default=_UNSET)
            if name == 'fetch':
                command.add_argument('--all', action='store_true')
            if name != 'fetch':
                command.add_argument('--force', action='store_true')
                command.add_argument('--operation-id', type=_name, required=name != 'push')
            _path_argument(command, '--state', required=True, metavar='DIR')
    for name in ('resume', 'lookup'):
        command = commands.add_parser(name)
        _path_argument(command, 'state_positional', nargs='?', metavar='DIR')
        _path_argument(command, '--state', metavar='DIR')
    _configure_help(parser)
    return parser


# Help is presentation only: selectors and their validation remain in _parser
# and _validate. Shared notes keep related command pages from drifting apart.
_NAME_HELP = ('Names are 1-128 ASCII characters: start with a letter or digit, then\n'
              'letters, digits, dot, underscore or hyphen. IDs are exactly 32 hex\n'
              'digits (output is lowercase); absent is allowed only where shown.')
_PUSH_GUARDS = ('--source-id is the local commit to send; --expected guards the remote\n'
                'destination, not the source. Use absent to create a missing ref.\n'
                'Heads normally require fast-forward ancestry. --force relaxes ancestry\n'
                'only: an exact non-absent lease is still required. Tags are create-only\n'
                '(--expected absent); --force never applies to tags.')
_PUSH_SOURCE = ('For repository endpoints, state captures payload. Packed CAS plans instead\n'
                'bind the original source repository identity, not a payload copy. Keep that\n'
                'repository and selected data for push/resume; -R cannot redirect the source.')
_REMOTE_TARGETS = ('Target selectors (choose the exact set for the backend, or JSON):\n'
                   '  filesystem: --repository PATH\n'
                   '  ssh:        --host ALIAS\n'
                   '  s3:         --bucket BUCKET --prefix PREFIX --region REGION\n'
                   '  any backend, including plugins: --target-json JSON\n'
                   'JSON is a target object without a backend member; do not mix it with\n'
                   'the other selectors. Filesystem selectors become absolute paths;\n'
                   'filesystem JSON must already contain an absolute repository path.\n'
                   'Keep credentials and runtime options outside the definition.')
_REMOTE_GUARDS = ('Definition guards must be paired: --expected-backend BACKEND and\n'
                  '--expected-target-json JSON, or neither. If omitted, the current\n'
                  'definition is checked inside the write transaction. Explicitly list\n'
                  'EVERY tracking head with repeatable --prune-tracking NAME=COMMIT_ID;\n'
                  'unlisted or stale refs block the whole change. Tracking tags must be\n'
                  'pruned separately through the native/Python APIs first. No endpoint\n'
                  'is contacted and no blind pruning or automatic retry occurs.')
_RECEIPT_SAFETY = ('Receipts are historical acknowledgements, not current ref or retention\n'
                   'queries. A missing receipt is not proof that a push failed.')
_STAGING_SCOPE = ('Staging is the repository external transfer sidecar, NOT caller --state.\n'
                  'Local sidecar administration does not open LMDB. Resolving a named\n'
                  'remote and negotiating its identity may open repositories. Remote\n'
                  'administration requires a native endpoint. SSH/repository adapters\n'
                  'require server privilege; plain filesystem administration does not.\n'
                  'CAS staging is unsupported.')

# Each entry supplies a short command-list summary and useful leaf/group prose.
_HELP = {
    '': (__doc__,
         'Global options must precede COMMAND. Use dml COMMAND --help for details.\n'
         'For command groups, use dml GROUP COMMAND --help.\n\n' + _NAME_HELP),
    'init': ('Create or open a repository at an exact path.',
             'Create PATH if needed; do not search parents or replace an unrelated\n'
             'directory. Parent directories must already exist.'),
    'schema': ('Report the repository schema version.',
               'Read the schema of the exact local repository selected by -R.'),
    'stats': ('Report repository counts and capacity.',
              'Read one snapshot. Counts are not an integrity verdict or a prediction\n'
              'of reclaimable space; use check for integrity. The source is opened\n'
              'read-only at its persisted capacity; --map-size does not resize it.'),
    'compact': ('Create a validated compact repository copy.',
                'Write a separate copy into a new or empty destination; never replace\n'
                'the source. This does not run gc, remove intact unreachable objects,\n'
                'copy external sync state or contact a remote. Ordinary source commits\n'
                'may continue; replacement is a separate offline operator procedure.'),
    'heads': ('List local head names and commit IDs.',
              'List stored local heads in name order, not remote or tracking refs.\n'
              'Listing raw tips does not validate their targets; use check for that.'),
    'ref': ('Read, create, update or delete individual refs.',
            'Get/create/update select local heads only. Delete explicitly selects a\n'
            'local or named-remote head/tag; tracking refs have separate commands.\n'
            'Use dml ref COMMAND --help for guards and effects.'),
    'ref get': ('Read and validate a local head tip.',
                'Resolve NAME to a commit ID in the exact local repository. No remote\n'
                'is contacted; this does not read a tracking head or tag.'),
    'ref create': ('Create a local head without overwriting one.',
                   'Point a new local head at COMMIT_ID. An existing head rejects;\n'
                   'there is no implicit fetch or remote publication.'),
    'ref update': ('Update a local head under an exact ID guard.',
                   'Compare the current tip with --expected and update atomically.\n'
                   'A mismatch changes nothing; the guard is not automatically refreshed.\n'
                   'This is a local ref update, not a remote push or ancestry check.'),
    'ref delete': ('Delete one local or remote ref under an exact ID guard.',
                   'Delete only the selected head/tag (default head). Without --remote,\n'
                   'delete locally; with it, delete only at that named endpoint. Neither\n'
                   'form removes local tracking, collects objects or cancels a push.\n'
                   '--expected must be exactly 32 LOWERCASE hexadecimal digits: neither\n'
                   'uppercase nor absent is accepted. A changed tip rejects; never\n'
                   'replace the guard and blindly retry an unknown remote outcome.'),
    'tracking': ('Read or delete local tracking heads.',
                 'Tracking heads record fetched remote snapshots, not live remote\n'
                 'observations or local heads. These commands are head-only; tracking\n'
                 'tags use the native/Python APIs. No endpoint is contacted.'),
    'tracking list': ('List local tracking heads, optionally for one remote.',
                      'Omit REMOTE to list all tracking heads in remote/name order.\n'
                      'Raw tip listing does not validate objects or contact endpoints.'),
    'tracking get': ('Read and validate a local tracking head.',
                     'Resolve the stored REMOTE/NAME head snapshot to its commit ID.\n'
                     'This does not query the remote or move a local head.'),
    'tracking delete': ('Delete a local tracking head under an exact ID guard.',
                        'Compare --expected and delete only REMOTE/NAME locally.\n'
                        'The remote ref, local heads and stored objects are unchanged.'),
    'apply': ('Fast-forward a local head from inspected tracking state.',
              'Offline guarded apply: check both the inspected tracking commit and\n'
              'the expected local HEAD in one transaction, then require fast-forward\n'
              'ancestry. Use --expected absent to create a missing local head.\n'
              'REMOTE names a local tracking namespace, not an endpoint to contact.\n'
              'No endpoint is contacted and no guard is automatically refreshed.\n'
              'See dml fetch --help for a fetch/inspect/apply example.'),
    'merge': ('Merge one local snapshot into a guarded destination head.',
              'Select exactly ONE source: SOURCE_HEAD, --commit, --tag or --tracking.\n'
              'No endpoint is contacted. Default divergent merges favor the\n'
              'destination (ours) on conflicts. For divergence, --strict requires\n'
              'exactly one merge base and rejects conflicting changes.\n'
              '--ff-only rejects divergence and cannot be combined with --strict.\n'
              '--expected guards the destination, defaulting to its inspected tip.\n'
              'A stale guard or rejected merge leaves the destination unchanged.'),
    'pull': ('Fetch a remote head, then merge into a local head.',
             '--into defaults to REF and must name an existing local head. Default\n'
             'policy is fast-forward-only. --merge allows divergence and favors the\n'
             'destination on conflicts. --strict, alone or with --merge, instead\n'
             'allows divergence only with exactly one merge base and no conflicting\n'
             'changes. --ff-only cannot be combined with --strict.\n'
             '--expected guards the local destination (default: its tip pinned before\n'
             'fetching). A failed merge may leave tracking updated while the local\n'
             'head remains unchanged. --state retains the fetch in a fresh DIR;\n'
             'otherwise the command owns temporary state. A paused/unknown fetch is\n'
             'never merged; its retained state path is printed on stderr.\n'
             'Resume completes only that fetch, NOT the merge. Inspect tracking and\n'
             'the destination, then use dml merge with --expected and the original\n'
             'policy: --ff-only for the default, --strict for strict merging, or\n'
             'neither flag ONLY if destination-wins merging was intended.\n\n'
             'Recovery example (default policy, after the fetch completes):\n'
             '  dml inspect tracking origin main   # record the commit ID as ID\n'
             '  dml inspect head main              # record the local head ID as OLD\n'
             '  dml merge main --commit "$ID" --ff-only --expected "$OLD"'),
    'log': ('Show history from exactly one local commit selection.',
            'Choose exactly ONE of HEAD, --tracking REMOTE NAME or --commit COMMIT_ID.\n'
            'Walk first parents by default, selected commit first, up to 100\n'
            'commits. --all-parents walks depth-first in stored parent order, shared\n'
            'ancestors once. Every row still shows all ordered parents.\n'
            '--max-count accepts 0 (no traversal), up to 16777216, or\n'
            '18446744073709551615 for unbounded traversal. No endpoint is contacted.'),
    'inspect': ('Decode local objects or stored head/tracking snapshots.',
                'Select a type explicitly; IDs never imply a type or ref name.\n'
                'Inspection does not execute nodes, fetch URIs, contact a remote or\n'
                'recursively expand composite datums. Use dml inspect TYPE --help.'),
    'inspect commit': ('Decode a local commit and its ordered parents.',
                       'Read COMMIT_ID and report its tree and all ordered parent IDs.\n'
                       'This does not traverse history; use log for that.'),
    'inspect tree': ('Decode local tree entries.',
                     'Read ID and report its ordered name-to-DAG entries.'),
    'inspect dag': ('Decode a local DAG root and bindings.',
                    'Read ID and report its root node and named node bindings.\n'
                    'No nodes are executed.'),
    'inspect node': ('Decode a local node and its referenced value.',
                     'Read ID and report its kind and referenced datum or DAG ID.\n'
                     'No nodes are executed and no URIs are fetched.'),
    'inspect datum': ('Decode a local datum without recursive expansion.',
                      'Read ID and report its kind, payload bytes and decoded value.\n'
                      'Composite members remain IDs; URIs are not fetched.'),
    'inspect head': ('Decode the commit selected by a local head.',
                     'Resolve NAME locally and report the selected commit fields.\n'
                     'This is not a remote or tracking-head query.'),
    'inspect tracking': ('Decode a commit from a stored tracking head.',
                         'Resolve the local REMOTE/NAME tracking head, not a live remote.\n'
                         'Inspection never applies the snapshot to a local head.'),
    'remote': ('Manage named endpoint definitions and tracking guards.',
               'Definitions are local metadata; these commands do not contact or\n'
               'authenticate endpoints. Sync commands require a named remote.\n'
               'Use dml remote COMMAND --help for backend selectors and guards.'),
    'remote add': ('Add a named filesystem, SSH, S3 or plugin endpoint.',
                   _REMOTE_TARGETS + '\n\nExamples:\n'
                   '  dml remote add origin --backend filesystem --repository /srv/dml\n'
                   '  dml remote add ssh-origin --backend ssh --host dml-host\n'
                   '  dml remote add cloud --backend s3 --bucket example-bucket \\\n'
                   '      --prefix project --region eu-west-1\n'
                   '  dml remote add plugin --backend example \\\n'
                   '      --target-json \'{"project":"demo"}\'\n'
                   '  dml remote add json-origin --backend filesystem \\\n'
                   '      --target-json \'{"repository":"/srv/dml"}\'\n'
                   'Plugin sync requires a trusted dml-remote-BACKEND executable. The\n'
                   'example backend above requires dml-remote-example; it is illustrative.'),
    'remote list': ('List stored named endpoint definitions.',
                    'Read definitions in name order without contacting any endpoint.'),
    'remote show': ('Show one definition and its local tracking heads.',
                    'Read the definition and tracking heads in one local snapshot.\n'
                    'This does not query or authenticate the remote endpoint.'),
    'remote remove': ('Remove a definition with explicit tracking pruning.',
                      _REMOTE_GUARDS),
    'remote retarget': ('Replace a definition with explicit tracking pruning.',
                        _REMOTE_TARGETS + '\n\n' + _REMOTE_GUARDS + '\n'
                        'Pruning and replacement are atomic; failed guards change nothing.'),
    'tip': ('Read one current remote head or tag ID.',
            'Query the named endpoint, without staging or publishing. Default kind\n'
            'is head. This observation is not a lease or reservation; use its exact\n'
            'ID as a destination guard for a later update if appropriate.'),
    'ls-remote': ('List current remote heads, tags or both.',
                  'Query the named endpoint without staging or publishing. Default\n'
                  '--ref-kind is head; all includes an explicit kind on each row.\n'
                  'This does not update local tracking, heads or tags.'),
    'prepare': ('Save a guarded push plan without publishing it.',
                'Seal the endpoint, source, destination guard and unique operation ID\n'
                'in a NEW state directory. No remote ref is reserved or published.\n'
                'Executable adapters negotiate capabilities; --force also negotiates\n'
                'with filesystem/SSH endpoints. No remote payload or ref metadata is\n'
                'requested. Use push --state DIR or resume DIR to execute the plan.\n\n' +
                _PUSH_SOURCE + '\n\n' + _PUSH_GUARDS),
    'push': ('Publish a saved plan or prepare and send one guarded ref.',
             'Modes:\n'
             '  Saved: push --state DIR (existing push state; no other selectors).\n'
             '  One-shot: supply REMOTE REF and all required options shown in usage;\n'
             '            --state must name a NEW directory, retained for recovery.\n'
             'Saved execution uses the sealed endpoint, kind and guards; it cannot\n'
             'override them. Neither form automatically retries an unknown outcome.\n'
             'Plans made by prepare or explicit one-shot push leave local tracking\n'
             'unchanged. Saved Python porcelain plans can integrate tracking after\n'
             'remote acknowledgement. Operation IDs must never be reused.\n\n' +
             _PUSH_SOURCE + '\n\n' + _PUSH_GUARDS + '\n\n'
             'Examples (NEW and OLD are shell variables holding 32-hex commit IDs):\n'
             '  dml push origin main --source-id "$NEW" --expected absent \\\n'
             '      --operation-id create-main-1 --state /tmp/push-create\n'
             '  dml push origin main --source-id "$NEW" --expected "$OLD" \\\n'
             '      --operation-id update-main-2 --state /tmp/push-update'),
    'push-batch': ('Publish one atomic batch of guarded ref updates/deletes.',
                   'Use a JSON array in --plan, or repeat --update for 1-256 unique typed\n'
                   'destinations. Each descriptor has exactly kind, name, op, expected,\n'
                   'target. Kinds: head/tag; operations: put/force_put/delete. IDs must\n'
                   'be lowercase. For puts, expected:null requires absence; tag puts\n'
                   'are create-only. force_put requires an exact head lease. A delete\n'
                   'of either kind requires an exact expected ID and target:null.\n'
                   'All updates publish or none; local tracking is unchanged. Use fresh\n'
                   'state and a permanently unique operation ID.\n\n'
                   'Example (the target must exist locally):\n'
                   '  dml push-batch origin --operation-id batch-1 --state /tmp/batch-1 \\\n'
                   '      --update \'{"kind":"head","name":"main","op":"put",\n'
                   '        "expected":null,"target":"0123456789abcdef0123456789abcdef"}\''),
    'fetch': ('Receive remote snapshots into guarded local tracking refs.',
              'Modes:\n'
              '  Single: REMOTE REF --source-id COMMIT_ID --expected ID|absent.\n'
              '  All: REMOTE --all (no per-ref selectors, source IDs or guards).\n'
              'Both require a NEW --state DIR, retained for recovery. --source-id\n'
              'pins the remote source; --expected guards the same-kind LOCAL tracking\n'
              'ref, not the remote or a local head. absent requires no tracking ref.\n'
              'Single defaults to head; --ref-kind tag receives a tracking tag.\n'
              '--all atomically receives up to 256 heads/tags under captured tracking\n'
              'guards and does not prune missing refs. Larger selections reject; an\n'
              'empty selection creates no transfer operation or state directory.\n'
              'Neither mode moves local heads/tags.\n\n'
              'Example (ID is a 32-hex ID observed with dml tip origin main;\n'
              'OLD is the current local head ID; origin/main tracking is absent):\n'
              '  dml fetch origin main --source-id "$ID" --expected absent \\\n'
              '      --state /tmp/fetch-main\n'
              '  dml inspect tracking origin main\n'
              '  dml apply origin main --inspected "$ID" main --expected "$OLD"'),
    'resume': ('Explicitly continue one saved push or fetch operation.',
               'Supply exactly ONE state directory: DIR or --state DIR. Reuse the\n'
               'sealed endpoint, source and original guards; never redirect or refresh\n'
               'them. This can transfer data and publish the saved guarded result.\n'
               'Packed CAS pushes may need the original source repository and selected\n'
               'data; -R cannot redirect that source. A complete verified pack plan\n'
               'may allow recovery without the source. Saved Python porcelain pushes\n'
               'can integrate local tracking after remote acknowledgement.\n'
               'A saved pull operation resumes its fetch ONLY, not the later merge;\n'
               'see dml pull --help for guarded integration with the original policy.\n'
               'No automatic retry of an ambiguous publication occurs.\n\n'
               'Examples (independent actions, not a required sequence):\n'
               '  dml lookup /tmp/push-update   # read-only; does not retry\n'
               '  # Only when you intend to continue the saved operation:\n'
               '  dml resume /tmp/push-update   # may transfer/publish or update tracking'),
    'lookup': ('Look up a saved push acknowledgement without retrying it.',
               'Supply exactly ONE state directory: DIR or --state DIR. Saved state\n'
               'must describe a push, including a batch. Query historical receipt\n'
               'metadata without opening the source repository, loading its payload,\n'
               'changing saved state or publishing. Useful after outcome_unknown,\n'
               'even if the remote ref later advanced or payload was removed.\n' +
               _RECEIPT_SAFETY + '\n\n'
               'Examples (independent actions, not a required sequence):\n'
               '  dml lookup --state /tmp/push-update   # read acknowledgement only\n'
               '  # Only when you intend to continue the saved operation:\n'
               '  dml resume --state /tmp/push-update   # may transfer or publish'),
    'check': ('Check local integrity and reachability without collecting.',
              'Scan one read snapshot and report integrity counters. Damage exits 1;\n'
              'intact unreachable objects alone are not damage. --unreachable also\n'
              'lists each intact unreachable object by type and ID. No objects are\n'
              'removed; gc is a separate explicit operation.'),
    'gc': ('Remove unreachable objects or uncatalogued remote packs.',
           'Bare gc removes unreachable local objects; it does NOT shrink the\n'
           'database file, compact it or remove external files. Use compact for a\n'
           'separate compact copy. Native remote --inspect is read-only; --collect\n'
           'removes unreachable objects. Server privilege is required where applicable;\n'
           'native GC rejects CAS guards/depth.\n'
           'CAS collection deletes uncatalogued packs, not unreachable records within\n'
           'catalogued packs. Repack rewrites the catalog online without deleting old\n'
           'packs; gc is the separate physical-deletion step.\n'
           'CAS collection requires the exact safe inspection token AND all endpoint\n'
           'users stopped. --quiescent is your assertion, NOT a lock. --deep audits\n'
           'pack bodies and full head/tag closure; default inspection checks indexes,\n'
           'roots and pack sizes/checksums. Collection must match inspection depth.\n'
           'Mixed inspection/execution flags reject. After partial or unknown deletion,\n'
           'reinspect while quiescent; never blindly reuse a token.\n\n'
           'Examples (collection deletes data; inspect before deciding):\n'
           '  # CAS: STOP ALL cloud endpoint users before inspection/collection.\n'
           '  dml --json gc --remote cloud --inspect --deep   # read-only CAS audit\n'
           '  # Only if safe: use TOKEN from that inspection, at the same depth.\n'
           '  dml gc --remote cloud --expected "$TOKEN" --quiescent --deep\n'
           '  # Separate native repository example: explicitly delete garbage.\n'
           '  dml gc --remote origin --collect'),
    'repack': ('Consolidate remote CAS packs online without deleting objects.',
               'Select a named packed CAS endpoint. Repack updates only its pack\n'
               'catalog under the original version guard; it never deletes physical\n'
               'objects or changes local refs. No quiescence is needed; existing\n'
               'readers survive. A stale guard fails without an automatic retry.'),
    'state': ('Inspect or clean saved caller operation directories offline.',
              'Operate on one --state directory or a parent of such directories.\n'
              'Do not open repositories, contact remotes, query receipts or retry sync.\n'
              'Caller state is distinct from repository staging; use staging for that.\n'
              'Use dml state COMMAND --help for cleanup safety.'),
    'state inspect': ('Classify saved operation state and obtain a cleanup token.',
                      'Inspect one saved-state DIR or a parent of saved directories\n'
                      'offline, without opening LMDB or contacting endpoints. Completed,\n'
                      'failed-before-mutation, paused and unknown states are distinguished.\n'
                      'Corrupt/foreign entries block cleanup; inspection may still exit 0.\n'
                      'This does not resolve unknown outcomes or inspect staging.'),
    'state cleanup': ('Delete inspected caller state under an exact token guard.',
                      'STOP ALL STATE USERS FIRST. Supply the exact inspection token;\n'
                      'the full identity/content is rescanned before deletion. By default\n'
                      'only completed or proven pre-mutation-failed states are removable.\n'
                      '--include-unresolved relinquishes paused/unknown recovery evidence:\n'
                      'it is NOT cancellation or proof of failure. Corrupt/foreign entries\n'
                      'block cleanup. Partial OS failure may leave a subset; reinspect\n'
                      'rather than retry an old token. No repository/staging cleanup,\n'
                      'receipt lookup, endpoint access or sync retry occurs.'),
    'staging': ('Inspect or clean external repository transfer staging.',
                _STAGING_SCOPE + '\nUse dml staging COMMAND --help for cleanup safety.'),
    'staging inspect': ('Inventory external staging and obtain a cleanup token.',
                        _STAGING_SCOPE + '\n'
                        'Read recognized files and report issues without deleting or\n'
                        'creating staging. Issues may exit 0 but block cleanup/token use.'),
    'staging cleanup': ('Delete recognized staging under a token/quiescence guard.',
                        _STAGING_SCOPE + '\n'
                        'STOP ALL STAGING USERS FIRST, including SSH/adapter sessions.\n'
                        '--quiescent asserts this and trusted/stable paths; it is NOT a\n'
                        'lock or active-process detector. The exact inspection token is\n'
                        'rescanned before deletion. Unrecognized/unsafe files block cleanup.\n'
                        'Partial deletion may occur on OS failure: reinspect before retry.\n'
                        'Receipts and caller recovery state are not deleted; keep saved\n'
                        'state until unknown outcomes are resolved.'),
    'receipt': ('Inspect or relinquish historical push acknowledgements.',
                _RECEIPT_SAFETY + '\n'
                'List/inspect/prune default to the exact local repository, or select\n'
                'a named endpoint with --remote. TTL configuration is named-CAS-only.\n'
                'Use dml receipt COMMAND --help for pruning guards and safety.'),
    'receipt list': ('List historical push receipts in operation-ID order.',
                     _RECEIPT_SAFETY + '\n'
                     'Read the exact local repository unless --remote selects an\n'
                     'endpoint. No payload is staged or published.'),
    'receipt inspect': ('Inspect one historical receipt and its exact prune token.',
                        _RECEIPT_SAFETY + '\n'
                        'Read the exact local repository unless --remote selects an\n'
                        'endpoint. The returned token is endpoint-specific, not an ID\n'
                        'or root hash; use it unchanged for exact guarded pruning.'),
    'receipt prune': ('Permanently remove explicitly selected acknowledgements.',
                      'Choose ONE mode: OPERATION_ID --expected TOKEN for one exact\n'
                      'inspected receipt, OR --older-than DURATION for inclusive age\n'
                      'pruning (at or before now minus duration). Do not mix the modes.\n'
                      'Durations are positive integers followed by s, m, h or d.\n'
                      'Pruning loses historical acknowledgement; it is NOT cancellation\n'
                      'and does not change refs, objects or staging. Recover and stop\n'
                      'ambiguous/in-flight pushes first. NEVER reuse operation IDs, even\n'
                      'after pruning. A missing receipt is not proof of push failure.'),
    'receipt ttl': ('Configure expiry for a named CAS remote, default off.',
                    'Working form requires --remote naming a CAS-store endpoint. Local\n'
                    'and native repository TTL configuration is unsupported; native SSH\n'
                    'administrators instead configure serve --receipt-ttl DURATION.\n'
                    'Use a positive integer followed by s, m, h or d, or off. Expiry\n'
                    'relinquishes historical acknowledgement, not object retention.\n'
                    'Operation IDs must never be reused, including after expiry.'),
    'serve': ('Serve one fixed repository through restricted SSH.',
              'Binary protocol endpoint, not ordinary text/JSON CLI output. Requires\n'
              'SSH_ORIGINAL_COMMAND to equal dml-incremental-sync-v1 exactly. Install\n'
              'only as a restricted SSH forced command; no remote path selection or\n'
              'shell command execution is provided. --json and --pack-cache reject.\n'
              'GC and staging inspection/mutation grants default off and are separate.\n'
              'Receipt expiry defaults off; DURATION is a positive integer plus\n'
              's, m, h or d. Operation IDs must never be reused after expiry.'),
    'completion': ('Generate a standalone shell completion script.',
                   'Write static Bash completion without repository access.\n'
                   'Full completion requires Bash 4.3+; older Bash omits path matches.\n'
                   'Load now: source <(dml completion bash)\n'
                   'Or save: dml completion bash > ~/.dml-completion.bash\n'
                   'Then run: source ~/.dml-completion.bash\n'
                   'Tab uses only shell builtins and local filesystem paths; it never\n'
                   'runs dml or queries repositories or remotes. Regenerate after a\n'
                   'CLI upgrade. --json is not supported.'),
    'version': ('Report library and package versions without repository access.', None),
}

_USAGE = {
    '': '%(prog)s [GLOBAL OPTIONS] COMMAND ...',
    'push': ('%(prog)s --state DIR\n'
             '       %(prog)s REMOTE REF --source-id COMMIT_ID\n'
             '           --expected ID|absent --operation-id OPERATION_ID --state DIR\n'
             '           [--ref-kind {head,tag}] [--force]'),
    'fetch': ('%(prog)s REMOTE REF --source-id COMMIT_ID\n'
              '           --expected ID|absent --state DIR [--ref-kind {head,tag}]\n'
              '       %(prog)s REMOTE --all --state DIR'),
    'resume': '%(prog)s (DIR | --state DIR)',
    'lookup': '%(prog)s (DIR | --state DIR)',
    'merge': ('%(prog)s HEAD\n'
              '           (SOURCE_HEAD | --commit COMMIT_ID | --tag NAME |\n'
              '            --tracking REMOTE NAME) [--ff-only | --strict]\n'
              '           [--expected COMMIT_ID]'),
    'log': ('%(prog)s (HEAD | --tracking REMOTE NAME | --commit COMMIT_ID)\n'
            '           [--all-parents] [--max-count N]'),
    'pull': ('%(prog)s REMOTE REF [--into HEAD]\n'
             '           [--ff-only | --merge [--strict] | --strict]\n'
             '           [--expected COMMIT_ID] [--state DIR]'),
    'gc': ('%(prog)s\n'
           '       %(prog)s --remote REMOTE --inspect [--deep]\n'
           '       %(prog)s --remote REMOTE --collect\n'
           '       %(prog)s --remote REMOTE --expected TOKEN --quiescent [--deep]'),
    'receipt prune': ('%(prog)s OPERATION_ID --expected TOKEN [--remote REMOTE]\n'
                      '       %(prog)s --older-than DURATION [--remote REMOTE]'),
    'receipt ttl': '%(prog)s --remote REMOTE DURATION|off',
    'remote add': '%(prog)s REMOTE --backend BACKEND TARGET',
    'remote retarget': '%(prog)s REMOTE --backend BACKEND TARGET [GUARDS]',
    'remote remove': '%(prog)s REMOTE [GUARDS]',
}

_ARGUMENT_HELP = {
    'help': 'show this help message and exit',
    'shell': 'shell to generate completion for (bash)',
    'repo': "exact local repository path; default '.' (no parent search)",
    'map_size': 'LMDB capacity: default 67108864 (64 MiB), minimum 1048576 bytes; no auto-growth',
    'json': 'emit deterministic JSON on stdout; diagnostics stay on stderr',
    'ssh_config': 'trusted OpenSSH configuration file; runtime-only, not saved',
    'timeout': 'finite positive session timeout in seconds; default 120',
    'piece_budget': 'missing pieces/packs to transfer; 0 pauses before the first; default unlimited',
    'pack_cache': 'CAS-only verified index cache; default <repo>/.dml-pack-cache',
    'runtime_option': 'repeatable adapter option; unique keys, finite JSON values; runtime-only',
    'destination': 'new or empty local destination directory',
    'path': 'exact filesystem path',
    'remote': 'named remote endpoint',
    'name': 'explicit ASCII name',
    'id': 'explicit local object/commit ID (32 hexadecimal digits)',
    'ref': 'explicit remote ref name',
    'ref_kind': 'select head or tag explicitly; default head',
    'inspect': 'read-only remote native integrity/stats or CAS inventory and token',
    'collect': 'explicit native remote collection; requires server privilege where applicable',
    'expected': 'exact expected destination ID or inspection token; mismatch rejects',
    'quiescent': 'assert every endpoint user stopped and paths stable; NOT a lock',
    'deep': 'CAS-only body/full-closure audit; collection must match inspection depth',
    'receipt_ttl': 'opt-in native receipt expiry: positive integer plus s/m/h/d; default off',
    'allow_gc': 'grant native GC inspection and collection; default off',
    'allow_staging_cleanup': 'grant staging inspection and cleanup; default off',
    'unreachable': 'also list intact unreachable objects by type and ID',
    'include_unresolved': 'relinquish paused/unknown recovery evidence; NOT cancellation',
    'policy': 'positive integer plus s/m/h/d, or off (default expiry policy)',
    'operation_id': 'permanently unique ASCII operation name; never reuse it',
    'older_than': 'inclusive age pruning: positive integer plus s, m, h or d',
    'tracking_ref': 'stored local tracking head name',
    'inspected': 'exact commit ID inspected in the selected tracking head',
    'head': 'local destination head name',
    'source': 'local source head; choose exactly one source selector',
    'commit': 'explicit local source commit ID',
    'tag': 'local source tag name',
    'tracking': 'local tracking head selection (not a live endpoint query)',
    'ff_only': 'reject divergent history',
    'strict': 'allow divergence with exactly one merge base; reject conflicting changes',
    'merge': 'allow divergent merging; --strict overrides destination-wins resolution',
    'into': 'existing local destination head; default REF',
    'state': 'caller operation state directory (separate from repository staging)',
    'state_positional': 'existing saved operation directory; alternative to --state DIR',
    'all_parents': 'depth-first traversal of all ordered parents, shared ancestors once',
    'max_count': 'maximum commits; default 100; 0 skips traversal (see limits below)',
    'backend': 'filesystem, ssh, s3, or a trusted plugin backend name',
    'repository': 'filesystem target path (converted to absolute)',
    'host': 'trusted SSH host alias',
    'bucket': 'S3 bucket name; requires --prefix and --region',
    'prefix': 'S3 key prefix; requires --bucket and --region',
    'region': 'S3 region; requires --bucket and --prefix',
    'target_json': 'target JSON object without backend; excludes all other target selectors',
    'prune_tracking': 'repeat for EVERY tracking head, with its exact current commit ID',
    'expected_backend': 'guard old definition; requires --expected-target-json too',
    'expected_target_json': 'guard old target object; requires --expected-backend too',
    'plan': 'file containing a JSON array of typed guarded update descriptors',
    'update': 'repeatable typed JSON descriptor; mutually exclusive with --plan',
    'source_id': 'explicit source commit ID (local for push, remote for fetch)',
    'force': 'heads only: relax ancestry, NEVER the exact non-absent expected lease',
    'all': 'atomically fetch all heads/tags; excludes per-ref selectors and guards',
}

_METAVARS = {
    'repo': 'PATH', 'map_size': 'BYTES', 'ssh_config': 'FILE', 'shell': 'SHELL',
    'timeout': 'SECONDS', 'piece_budget': 'N', 'pack_cache': 'PATH',
    'runtime_option': 'KEY=JSON', 'destination': 'DEST', 'path': 'DIR',
    'remote': 'REMOTE', 'name': 'NAME', 'id': 'COMMIT_ID', 'ref': 'REF',
    'expected': 'ID', 'receipt_ttl': 'DURATION', 'policy': 'DURATION|off',
    'operation_id': 'OPERATION_ID', 'older_than': 'DURATION',
    'tracking_ref': 'NAME', 'inspected': 'COMMIT_ID', 'head': 'HEAD',
    'source': 'SOURCE_HEAD', 'commit': 'COMMIT_ID', 'tag': 'NAME',
    'tracking': ('REMOTE', 'NAME'), 'into': 'HEAD', 'state': 'DIR',
    'state_positional': 'DIR', 'max_count': 'N', 'backend': 'BACKEND',
    'repository': 'PATH', 'host': 'ALIAS', 'bucket': 'BUCKET',
    'prefix': 'PREFIX', 'region': 'REGION', 'target_json': 'JSON',
    'prune_tracking': 'NAME=COMMIT_ID', 'expected_backend': 'BACKEND',
    'expected_target_json': 'JSON', 'plan': 'JSON_FILE',
    'update': 'JSON_DESCRIPTOR', 'source_id': 'COMMIT_ID',
}


def _configure_help(parser, path=''):
    summary, notes = _HELP[path]
    parser._help_summary = summary
    parser.description = summary
    parser.epilog = notes
    if path in _USAGE:
        parser.usage = _USAGE[path]
    for action in parser._actions:
        if isinstance(action, argparse._SubParsersAction):
            action.metavar = 'COMMAND'
            parser._positionals.title = 'Commands'
            if not path:
                action.help_groups = (
                    ('Repository', ('init', 'schema', 'stats', 'compact')),
                    ('References and history', ('heads', 'ref', 'tracking', 'apply',
                                                'merge', 'log', 'inspect')),
                    ('Remotes and synchronization', ('remote', 'tip', 'ls-remote',
                                                     'prepare', 'push', 'push-batch',
                                                     'fetch', 'pull')),
                    ('Recovery and maintenance', ('resume', 'lookup', 'check', 'gc',
                                                  'repack', 'state', 'staging', 'receipt')),
                    ('Other', ('serve', 'version', 'completion')),
                )
            for name, child in action.choices.items():
                _configure_help(child, (path + ' ' + name).strip())
            continue
        action.help = _ARGUMENT_HELP[action.dest]
        if action.dest in _METAVARS:
            action.metavar = _METAVARS[action.dest]
        if action.dest == 'expected':
            if path in ('gc', 'state cleanup', 'staging cleanup', 'receipt prune'):
                action.metavar = 'TOKEN'
                action.help = 'exact inspection token; rescan/compare before guarded deletion'
            elif path in ('prepare', 'push'):
                action.metavar = 'ID|absent'
                action.help = 'expected REMOTE destination tip; absent creates; exact lease for --force'
            elif path == 'fetch':
                action.metavar = 'ID|absent'
                action.help = 'expected LOCAL tracking tip; absent requires no tracking ref'
            elif path == 'apply':
                action.metavar = 'ID|absent'
                action.help = 'expected local destination head tip; absent creates a missing head'
            elif path == 'ref delete':
                action.help = 'exact current tip: 32 lowercase hex digits; absent is invalid'
            elif path in ('merge', 'pull'):
                action.metavar = 'COMMIT_ID'
                action.help = ('guard local destination; default its tip pinned before fetching'
                               if path == 'pull' else
                               'guard local destination; default its inspected tip')
            else:
                action.help = 'exact current local tip ID; a mismatch changes nothing'
        if action.dest == 'ref_kind' and path == 'ls-remote':
            action.help = 'select head, tag or all; default head'
        elif action.dest == 'source_id' and path in ('prepare', 'push'):
            action.help = 'explicit local source commit ID to publish'
        elif action.dest == 'source_id' and path == 'fetch':
            action.help = 'exact observed remote source commit ID to receive'
        elif action.dest == 'remote' and path in ('receipt list', 'receipt inspect',
                                               'receipt prune'):
            action.help = 'named endpoint; omitted selects the exact local repository'
        elif action.dest == 'remote' and (path.startswith('tracking ') or
                                          path in ('apply', 'inspect tracking')):
            action.help = 'local tracking namespace; no endpoint is contacted'
        elif action.dest == 'remote' and path.startswith('staging '):
            action.help = 'named native endpoint; SSH/adapters need privilege; default local sidecar'
        elif action.dest == 'name' and path.startswith('remote '):
            action.metavar = 'REMOTE'
            action.help = 'local name for the endpoint definition'
        elif action.dest == 'path' and path == 'init':
            action.metavar = 'PATH'
            action.help = 'exact repository path to create or open'
        elif action.dest == 'path' and path == 'serve':
            action.metavar = 'REPO_PATH'
            action.help = 'fixed server repository path'
        elif action.dest == 'path' and path.startswith('state '):
            action.help = 'one saved operation directory or a parent of saved directories'
        elif action.dest == 'id' and path.startswith('inspect ') and path != 'inspect commit':
            action.metavar = 'ID'
        elif action.dest == 'head' and path == 'log':
            action.help = 'local history root head; choose exactly one root selector'
        elif action.dest == 'state' and path in ('prepare', 'push-batch', 'fetch'):
            action.help = 'NEW caller state directory, retained for recovery; never overwritten'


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
    if args.command == 'completion':
        if args.json:
            parser.error('completion does not support --json')
        from ._completion import bash
        sys.stdout.write(bash(parser))
        return 0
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
