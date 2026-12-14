"""Deterministic native packed receipt policy; independent Quint owns verdicts."""
import argparse
from contextlib import contextmanager
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import core, _incremental_sync as app
from daggerml._object_store import ObjectStoreEndpoint
from daggerml._sync_files import SyncError, encoded
from run_cas_tags import DiskStore
from operation_fixtures import scalar, alter_scalar
from run_cli_workflow import seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def scenario(work, label):
    work.mkdir(); source = work / 'source'; ids, _ = seed(source)
    store = DiskStore(work / 'objects'); target = {'backend': 'testcas', 'directory': str(store.directory)}
    repo = core.repo_open(source, False, app.MAP_SIZE); serial = 0
    def endpoint(): return ObjectStoreEndpoint(store, target, app.MAP_SIZE)
    def intent(name, expected=None, root='base', ref='review'):
        return scalar('push', target, 'head', ref, expected,
            {'root': ids[root].hex(), 'stream_sha256': None, 'manifest_sha256': None}, operation_id=name)
    @contextmanager
    def prepared(value, now):
        nonlocal serial
        serial += 1; directory = work / ('plan-'+str(serial)); directory.mkdir()
        etag, data = store.get_metadata()
        snapshot = core.cas_snapshot_open(data, None if etag is None else etag.encode('ascii'), encoded(target))
        try: plan = core.cas_publication_open(snapshot, encoded(value), repo, directory, None, work, app.MAP_SIZE, now)
        finally: core.cas_snapshot_close(snapshot)
        try:
            core.cas_publication_prepare(plan, endpoint().fetch)
            yield plan
        finally: core.cas_publication_close(plan)
    def finish(plan, now):
        remote = endpoint()
        for index in range(core.cas_publication_pack_count(plan)):
            pack, path = core.cas_publication_pack(plan, index)
            core.cas_publication_stage(plan, pack, path, remote.available, lambda: None, remote.put)
        core.cas_publication_publish(plan, lambda: None,
            lambda etag, data: store.cas_metadata(None if etag is None else etag.decode('ascii'), data), now)
    def publish(value, now):
        with prepared(value, now) as plan: finish(plan, now)
    try:
        first, neighbor = intent('first'), intent('neighbor', ids['base'].hex())
        publish(first, 10); publish(neighbor, 15)
        if label not in ('default-off', 'retry-stamp', 'cached-force-collision', 'cached-retry-stamp', 'cached-damaged-published', 'explicit-inclusive'):
            endpoint().set_receipt_ttl(10)
        if label == 'cached-damaged-published':
            publish(intent('other', root='side', ref='other'), 15)
            catalog = json.loads(store.path('metadata.json').read_bytes())['packs']
            for digest in catalog: store.path('packs/'+digest).unlink()
        raw_before = store.path('metadata.json').read_bytes()
        def immutable(): return {p.relative_to(store.directory).as_posix() for p in store.directory.rglob('*') if p.is_file() and p.name != 'metadata.json'}
        keys_before = immutable(); start = len(store.events); status, result = 'ok', None
        try:
            if label in ('default-off', 'boundary', 'expired-publish', 'failed-guard', 'failed-cas'):
                now = 20 if label == 'boundary' else 21
                value = intent('new', ids['side' if label == 'failed-guard' else 'base'].hex())
                if label == 'failed-cas':
                    def fail_once(expected, data):
                        store.events.append('cas'); store.revision += 1; return False
                    store.cas_metadata = fail_once
                publish(value, now)
            elif label in ('cached-expiry-crossing', 'cached-sametip-crossing'):
                value = first if label == 'cached-expiry-crossing' else neighbor
                now = 20 if label == 'cached-expiry-crossing' else 25
                with prepared(value, now) as plan: finish(plan, now+1)
            elif label == 'cached-damaged-published':
                publish(neighbor, 30)
            elif label in ('retry-stamp', 'cached-force-collision', 'cached-retry-stamp'):
                publish(alter_scalar(neighbor, force=True) if label == 'cached-force-collision' else neighbor, 30)
            elif label == 'explicit-inclusive':
                result = endpoint().prune_receipts_older_than(10)
            else:
                if label != 'gc-live-head':
                    endpoint().delete_head('review', ids['base'].hex())
                    raw_before = store.path('metadata.json').read_bytes(); start = len(store.events)
                remote = endpoint(); inspected = remote.gc_inspect()
                if label == 'gc-conflict':
                    def fail_once(expected, data):
                        store.events.append('cas'); store.revision += 1; return False
                    store.cas_metadata = fail_once
                with patch('daggerml._object_store.time.time', return_value=30):
                    result = remote.gc_collect(inspected['token'], True)
        except (core.Error, SyncError) as error:
            status = error.status if isinstance(error, SyncError) else error.cause if error.args[0] == 'core_error' else error.args[0]
        state = json.loads(store.path('metadata.json').read_bytes())
        return {'label': label, 'status': status, 'receipts': sorted(state['receipts']),
                'stamps': [state['receipts'][name]['created_at'] for name in sorted(state['receipts'])],
                'sameMetadata': raw_before == store.path('metadata.json').read_bytes(),
                'sameObjects': keys_before == immutable(), 'heads': sorted(state['heads']),
                'cas': store.events[start:].count('cas'),
                'removed': result if type(result) is int else result.get('removed', -1) if isinstance(result, dict) else -1}
    finally: core.repo_close(repo)


def main():
    parser = argparse.ArgumentParser(description=__doc__); add_quint_arguments(parser)
    parser.add_argument('rules', type=Path); parser.add_argument('--evidence', type=Path); args = parser.parse_args()
    labels = ('default-off', 'boundary', 'expired-publish', 'failed-guard', 'failed-cas', 'retry-stamp',
              'cached-force-collision', 'cached-retry-stamp', 'cached-expiry-crossing', 'cached-sametip-crossing',
              'cached-damaged-published', 'explicit-inclusive', 'gc-expired', 'gc-live-head', 'gc-conflict')
    with TemporaryDirectory(prefix='dml-cas-expiry-') as tmp:
        work = Path(tmp).resolve(); rows = [scenario(work / label, label) for label in labels]
        observations = [{'attempts': rows}]
        if args.evidence: args.evidence.write_text(json.dumps(observations, indent=2)+'\n')
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{'op': row['label'], 'args': []} for row in rows]], observations, verdicts)
    print(f'Packed CAS expiry: {len(rows)} observations accepted by independent Quint')


if __name__ == '__main__': main()
