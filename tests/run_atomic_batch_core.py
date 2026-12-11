"""Observe one public C API call per step; Quint owns all native verdicts."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
from tempfile import TemporaryDirectory

from replay_core import Suite
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

TREE = bytes.fromhex('3d59a6a9e972e506439764c073478164')
BASE = bytes.fromhex('d371ef52cac51307726f79c02f367a56')
CHILD = bytes.fromhex('964f70d29d2e06523c0fded8f1d94528')
PACKED = [bytes.fromhex(s) for s in (
    '444d4c310100050018000000000000000000000000000000',
    '444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000',
    '444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56')]
FRAMES = [struct.pack('<HHI16s', kind, 0, len(packed), root) + packed
          for kind, root, packed in zip((5, 6, 6), (TREE, BASE, CHILD), PACKED)]


def stream(roots, frames=FRAMES):
    return struct.pack('<4sIIIQ', b'DMLL', 2, len(roots), 0, len(frames)) + b''.join(roots) + b''.join(frames)


def row(kind, name, op, expected, target):
    return dict(kind=kind, name=name, op=op, expected=expected.hex() if expected else None,
                target=target.hex() if target else None)


SEED = [row('head', 'main', 'put', None, BASE), row('head', 'force', 'put', None, CHILD),
        row('head', 'gone', 'put', None, BASE), row('tag', 'gone', 'put', None, BASE)]
MIXED = [row('head', 'main', 'put', BASE, CHILD), row('head', 'force', 'force_put', CHILD, BASE),
         row('head', 'gone', 'delete', BASE, None), row('tag', 'new', 'put', None, CHILD),
         row('tag', 'gone', 'delete', BASE, None)]
TRACKING = [row('head', 'main', 'put', None, BASE), row('tag', 'new', 'put', None, CHILD)]
DELETE = [row('head', 'main', 'delete', CHILD, None), row('head', 'force', 'delete', BASE, None),
          row('tag', 'new', 'delete', CHILD, None)]


def descriptors(rows):
    # Test-only operand encoding for the generic one-call dispatcher.
    return ';'.join('|'.join(str(r[k]) if r[k] is not None else 'none'
                            for k in ('kind', 'name', 'op', 'expected', 'target')) for r in rows) or 'none'


def receipt(rows, raw, created):
    data = bytearray()
    for r in sorted(rows, key=lambda r: (r['kind'] == 'tag', r['name'].encode())):
        name = r['name'].encode()
        data += struct.pack('<BBH', int(r['kind'] == 'tag'), ('put', 'force_put', 'delete').index(r['op']), len(name)) + name
        for key in ('expected', 'target'):
            data += bytes([r[key] is not None]) + (bytes.fromhex(r[key]) if r[key] else bytes(16))
    return b'DMLP\x06\0' + struct.pack('<QH', created, len(rows)) + hashlib.sha256(data).digest() + hashlib.sha256(raw).digest()


def histories():
    raw, empty = stream((BASE, CHILD)), stream((), ())
    wire, no_objects = 'file:' + raw.hex(), 'file:' + empty.hex()
    digest = hashlib.sha256(raw).hexdigest()
    requests = []
    def call(label, op, *args):
        requests.append((label, dict(op=op, args=list(args))))
    def apply(label, updates, operation=None, now='20', ttl='0', payload=wire):
        call(label, 'repo_apply_batch_file_receipt', 'dest', payload, 'scratch', descriptors(updates), operation or label, now, ttl)
    def track(label, updates, target='A'):
        call(label, 'repo_import_file_tracking_batch_remote_expected', 'dest', wire, 'scratch', 'origin', descriptors(updates), 'filesystem', target)
    call('open', 'repo_open', 'dest', 'create')
    apply('empty', [])
    apply('duplicate', [SEED[0], SEED[0]])
    apply('tag-force', [row('tag', 'bad', 'force_put', BASE, CHILD)])
    apply('root-mismatch', [SEED[0]])
    apply('duplicate-roots', SEED, payload='file:' + stream((BASE, BASE)).hex())
    apply('missing-root', SEED, payload='file:' + stream((BASE, bytes(16))).hex())
    apply('extra-frame', [SEED[0]], payload='file:' + stream((BASE,)).hex())
    apply('root-limit', SEED, payload='file:' + struct.pack('<4sIIIQ', b'DMLL', 2, 257, 0, 0).hex())
    apply('seed', SEED, now='10')
    conflict = [dict(r) for r in MIXED]; conflict[1]['expected'] = BASE.hex()
    apply('one-conflict', conflict)
    ancestry = [dict(r) for r in MIXED]; ancestry[1]['op'] = 'put'
    apply('cross-root-ancestry', ancestry)
    apply('mixed', MIXED)
    apply('retry', list(reversed(MIXED)), operation='mixed', now='99')
    call('lookup', 'repo_lookup_batch_push_receipt', 'dest', 'mixed', descriptors(list(reversed(MIXED))), digest)
    call('op-alias', 'repo_lookup_batch_push_receipt', 'dest', 'mixed', descriptors(ancestry), digest)
    call('stream-alias', 'repo_lookup_batch_push_receipt', 'dest', 'mixed', descriptors(MIXED), '00' * 32)
    apply('ttl-failure', SEED, now='41', ttl='10')
    call('historical', 'repo_lookup_batch_push_receipt', 'dest', 'seed', descriptors(SEED), digest)
    call('read', 'txn_begin', 'dest', 'read', 'read')
    call('get-seed', 'txn_push_receipt_get', 'read', 'seed', 'seed-receipt')
    call('get-mixed', 'txn_push_receipt_get', 'read', 'mixed', 'mixed-receipt')
    call('end-read', 'txn_abort', 'read')
    call('write', 'txn_begin', 'dest', 'write', 'write')
    changed = receipt(MIXED, raw, 21)
    call('stale-token', 'txn_push_receipt_delete_expected', 'write', 'mixed', 'hex:' + changed.hex())
    call('abort-stale', 'txn_abort', 'write')
    call('define', 'txn_begin', 'dest', 'write', 'define')
    call('remote-create', 'txn_remote_create', 'define', 'origin', 'filesystem', 'A')
    call('definition-commit', 'txn_commit', 'define')
    track('changed-definition', TRACKING, 'B')
    track('tracking-first', TRACKING)
    stale = [row('head', 'main', 'put', BASE, CHILD), row('tag', 'new', 'put', BASE, BASE)]
    track('tracking-conflict', stale)
    advanced = [row('head', 'main', 'put', BASE, CHILD), row('tag', 'new', 'put', CHILD, BASE)]
    track('tracking-advance', advanced)
    track('tracking-definition-same-tip', [dict(r, expected=r['target']) for r in advanced], 'B')
    apply('delete-only', DELETE, payload=no_objects, now='30')
    call('historical-deleted', 'repo_lookup_batch_push_receipt', 'dest', 'mixed', descriptors(MIXED), digest)
    call('final-read', 'txn_begin', 'dest', 'read', 'final')
    call('tracking-head', 'txn_tracking_ref_get', 'final', 'origin', 'main', 'tracking-head')
    call('tracking-tag', 'txn_tracking_tag_get', 'final', 'origin', 'new', 'tracking-tag')
    call('missing-head', 'txn_ref_get', 'final', 'main', 'missing')
    call('final-abort', 'txn_abort', 'final')
    call('prune-write', 'txn_begin', 'dest', 'write', 'prune')
    call('prune-age', 'txn_push_receipt_prune_older_than', 'prune', '20')
    call('prune-commit', 'txn_commit', 'prune')
    call('pruned-lookup', 'repo_lookup_batch_push_receipt', 'dest', 'mixed', descriptors(MIXED), digest)
    call('close', 'repo_close', 'dest')
    return requests


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument('binding')
    parser.add_argument('scanner', type=Path)
    parser.add_argument('rules', type=Path)
    args = parser.parse_args()
    suite = Suite(args.binding, args.scanner.absolute())
    requests = histories()
    with TemporaryDirectory(prefix='dml-atomic-core-') as directory:
        work = Path(directory)
        with suite.history(work, [request for _, request in requests]) as replay:
            attempts = [dict(replay.operations[request['op']](*request['args']), label=label) for label, request in requests]
        observations = [dict(attempts=attempts)]
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[request for _, request in requests]], observations, verdicts)
    print(f'Atomic multi-ref core: {len(attempts)} single-call observations accepted by Quint')


if __name__ == '__main__':
    main()
