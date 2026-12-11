"""Deterministic CAS policy observations; real core validation, test-only clock."""
import argparse
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import core, _incremental_sync as app
from daggerml._incremental_files import capture
from daggerml._object_store import ObjectStoreEndpoint
from daggerml._sync_files import Files, SyncError, encoded
from run_cas_tags import DiskStore
from run_cli_workflow import seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def scenario(work, label):
    work.mkdir()
    ids, _ = seed(work / 'source')
    files = Files(work / 'capture')
    store = DiskStore(work / 'objects')
    target = {'backend': 'testcas', 'directory': str(store.directory)}
    def endpoint():
        return ObjectStoreEndpoint(store, target, app.MAP_SIZE, files)
    manifest = capture(work / 'source', ids['base'], files, app.MAP_SIZE)
    def intent(name, expected=None):
        return {**app.ref_fields('head'), 'action': 'push', 'target': target, 'ref': 'review',
                'expected': expected, 'root': manifest.root, 'stream_sha256': manifest.stream_hash,
                'manifest_sha256': manifest.digest, 'operation_id': name}
    first = intent('first')
    neighbor = intent('neighbor', ids['base'].hex())
    def publish(value):
        remote = endpoint()
        remote.preflight(value)
        app._copy_push(remote, files, manifest)
        return remote.publish(value)
    with patch('daggerml._object_store.time.time', return_value=10):
        publish(first)
    with patch('daggerml._object_store.time.time', return_value=15):
        publish(neighbor)
    if label not in ('default-off', 'retry-stamp', 'cached-force-collision', 'cached-retry-stamp', 'cached-damaged-published', 'explicit-inclusive'):
        endpoint().set_receipt_ttl(10)
    if label == 'cached-damaged-published':
        other_manifest = capture(work / 'source', ids['side'], files, app.MAP_SIZE)
        other = {**intent('other'), 'ref': 'other', 'root': other_manifest.root,
                 'stream_sha256': other_manifest.stream_hash, 'manifest_sha256': other_manifest.digest}
        remote = endpoint()
        with patch('daggerml._object_store.time.time', return_value=15):
            remote.preflight(other)
            app._copy_push(remote, files, other_manifest)
            remote.publish(other)
        base_pieces = {digest for digest, _ in manifest.rows()}
        broken = next(digest for digest, _ in other_manifest.rows() if digest not in base_pieces)
        store.path('pieces/' + broken).unlink()
    raw_before = store.path('metadata.json').read_bytes()
    keys_before = {p.relative_to(store.directory).as_posix() for p in store.directory.rglob('*') if p.is_file() and p.name != 'metadata.json'}
    start = len(store.events)
    status = 'ok'
    result = None
    try:
        if label in ('default-off', 'boundary', 'expired-publish', 'failed-guard', 'failed-cas'):
            now = 20 if label == 'boundary' else 21
            value = intent('new', ids['base'].hex())
            if label == 'failed-guard':
                value['expected'] = ids['side'].hex()
            if label == 'failed-cas':
                def fail_once(expected, data):
                    store.events.append('cas')
                    store.revision += 1
                    return False
                store.cas_metadata = fail_once
            with patch('daggerml._object_store.time.time', return_value=now):
                publish(value)
        elif label in ('cached-expiry-crossing', 'cached-sametip-crossing'):
            remote = endpoint()
            value = first if label == 'cached-expiry-crossing' else neighbor
            now = 20 if label == 'cached-expiry-crossing' else 25
            with patch('daggerml._object_store.time.time', return_value=now):
                remote.preflight(value)
            with patch('daggerml._object_store.time.time', return_value=now + 1):
                remote.publish(value)
        elif label == 'cached-damaged-published':
            endpoint().preflight(neighbor)
        elif label == 'retry-stamp':
            with patch('daggerml._object_store.time.time', return_value=30):
                endpoint().publish(neighbor)
        elif label in ('cached-force-collision', 'cached-retry-stamp'):
            remote = endpoint()
            value = {**neighbor, **({'force': True} if label == 'cached-force-collision' else {})}
            with patch('daggerml._object_store.time.time', return_value=30):
                remote.preflight(value)
                remote.publish(value)
        elif label == 'explicit-inclusive':
            result = endpoint().prune_receipts_older_than(10)
        elif label in ('gc-expired', 'gc-live-head', 'gc-conflict'):
            if label != 'gc-live-head':
                endpoint().delete_head('review', ids['base'].hex())
                raw_before = store.path('metadata.json').read_bytes()
                start = len(store.events)
            remote = endpoint()
            inspected = remote.gc_inspect()
            if label == 'gc-conflict':
                def fail_once(expected, data):
                    store.events.append('cas')
                    store.revision += 1
                    return False
                store.cas_metadata = fail_once
            with patch('daggerml._object_store.time.time', return_value=30):
                result = remote.gc_collect(inspected['token'], True)
    except (core.Error, SyncError) as error:
        status = error.status if isinstance(error, SyncError) else error.args[0]
    state = json.loads(store.path('metadata.json').read_bytes())
    keys_after = {p.relative_to(store.directory).as_posix() for p in store.directory.rglob('*') if p.is_file() and p.name != 'metadata.json'}
    return {'label': label, 'status': status, 'receipts': sorted(state['receipts']),
            'stamps': [state['receipts'][name]['created_at'] for name in sorted(state['receipts'])],
            'sameMetadata': raw_before == store.path('metadata.json').read_bytes(),
            'sameObjects': keys_before == keys_after, 'heads': sorted(state['heads']),
            'cas': store.events[start:].count('cas'),
            'removed': result if type(result) is int else result.get('removed', -1) if isinstance(result, dict) else -1}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument('rules', type=Path)
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    labels = ('default-off', 'boundary', 'expired-publish', 'failed-guard', 'failed-cas', 'retry-stamp',
              'cached-force-collision', 'cached-retry-stamp', 'cached-expiry-crossing', 'cached-sametip-crossing', 'cached-damaged-published', 'explicit-inclusive', 'gc-expired', 'gc-live-head', 'gc-conflict')
    with TemporaryDirectory(prefix='dml-cas-expiry-') as tmp:
        work = Path(tmp)
        rows = [scenario(work / label, label) for label in labels]
        observations = [{'attempts': rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + '\n')
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{'op': row['label'], 'args': []} for row in rows]], observations, verdicts)
    print(f'CAS expiry: {len(rows)} observations accepted by Quint')


if __name__ == '__main__':
    main()
