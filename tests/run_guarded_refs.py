"""Observe at most one public native call per step; Quint decides the contract."""
import argparse
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

BASE = bytes.fromhex('d371ef52cac51307726f79c02f367a56')
CHILD = bytes.fromhex('964f70d29d2e06523c0fded8f1d94528')
TREE = bytes.fromhex('3d59a6a9e972e506439764c073478164')
PACKED = [bytes.fromhex(s) for s in (
    '444d4c310100050018000000000000000000000000000000',
    '444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000',
    '444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56')]
DEF = (b'filesystem', b'A')
NEW = (b'filesystem', b'B')


def observe(directory):
    attempts = []
    def call(label, function, *args):
        value, status = '', 'ok'
        try:
            result = function(*args)
            if isinstance(result, bytes):
                value = result.hex()
            elif isinstance(result, tuple):
                value = '|'.join(part.hex() for part in result)
        except core.Error as error:
            status = error.args[0]
            result = None
        except (TypeError, ValueError) as error:
            status, result = type(error).__name__, None
        attempts.append(dict(label=label, status=status, value=value))
        return result
    def raw(label, tx, kind=core.REF_HEAD, remote=None, name=b'same'):
        return call(label, core.txn_ref_read_raw, tx, kind, remote, name)
    def plan(label, tx, rows=(), action=core.REMOTE_KEEP, expected=DEF, replacement=None, name=b'origin'):
        return call(label, core.txn_remote_apply_expected, tx, name, expected, action, replacement, rows)
    def put(kind, expected, target, name=b'same'):
        return (kind, name, expected, core.TRACKING_PUT, target)
    repo = call('open', core.repo_open, str(directory / 'repo'), True)
    tx = call('seed-writer', core.txn_begin, repo, core.TXN_WRITE)
    for label, kind, packed in zip(('tree', 'base', 'child'), (core.REC_TREE, core.REC_COMMIT, core.REC_COMMIT), PACKED):
        call(label, core.txn_put_object, tx, kind, packed)
    raw('absent', tx)
    call('check-absent', core.txn_ref_check_expected, tx, core.REF_HEAD, None, b'same', None)
    call('create-head', core.txn_ref_update_expected, tx, core.REF_HEAD, b'same', BASE, None)
    call('create-index', core.txn_ref_update_expected, tx, core.REF_INDEX, b'same', CHILD, None)
    call('create-tag', core.txn_tag_create, tx, b'same', CHILD)
    call('create-definition', core.txn_remote_create, tx, b'origin', *DEF)
    plan('seed-tracking', tx, [put(core.REF_HEAD, None, BASE), put(core.REF_TAG, None, CHILD)])
    call('seed-commit', core.txn_commit, tx)
    tx = call('stale-writer', core.txn_begin, repo, core.TXN_WRITE)
    call('stale-check', core.txn_ref_check_expected, tx, core.REF_HEAD, None, b'same', CHILD)
    call('check-not-poisoned', core.txn_ref_check_expected, tx, core.REF_HEAD, None, b'same', BASE)
    call('stale-before-target', core.txn_ref_update_expected, tx, core.REF_HEAD, b'same', bytes(16), CHILD)
    call('poisoned-commit', core.txn_commit, tx)
    tx = call('batch-writer', core.txn_begin, repo, core.TXN_WRITE)
    call('tentative-head', core.txn_ref_update_expected, tx, core.REF_HEAD, b'same', CHILD, BASE)
    plan('all-guards-before-target', tx, [put(core.REF_HEAD, BASE, bytes(16)), put(core.REF_TAG, BASE, BASE)])
    call('batch-poisoned-commit', core.txn_commit, tx)
    tx = call('match-writer', core.txn_begin, repo, core.TXN_WRITE)
    raw('head-rolled-back', tx)
    raw('head-tag-separated', tx, core.REF_TAG)
    raw('index-separated', tx, core.REF_INDEX)
    raw('tracking-head-rolled-back', tx, remote=b'origin')
    raw('tracking-tag-rolled-back', tx, core.REF_TAG, b'origin')
    call('matching-head', core.txn_ref_update_expected, tx, core.REF_HEAD, b'same', CHILD, BASE)
    call('matching-index', core.txn_ref_update_expected, tx, core.REF_INDEX, b'same', BASE, CHILD)
    plan('atomic-ack', tx, [put(core.REF_HEAD, BASE, CHILD), put(core.REF_TAG, CHILD, BASE)])
    call('match-commit', core.txn_commit, tx)
    tx = call('definition-writer', core.txn_begin, repo, core.TXN_WRITE)
    deletes = [(core.REF_HEAD, b'same', CHILD, core.TRACKING_DELETE, None),
               (core.REF_TAG, b'same', BASE, core.TRACKING_DELETE, None)]
    plan('unlisted-tracking', tx, deletes[:1], core.REMOTE_REPLACE, replacement=NEW)
    call('definition-poisoned-commit', core.txn_commit, tx)
    tx = call('replace-writer', core.txn_begin, repo, core.TXN_WRITE)
    call('definition-rolled-back', core.txn_remote_get, tx, b'origin')
    raw('ack-head', tx, remote=b'origin')
    raw('ack-tag', tx, core.REF_TAG, b'origin')
    plan('replace-all', tx, deletes, core.REMOTE_REPLACE, replacement=NEW)
    call('replace-commit', core.txn_commit, tx)
    tx = call('bulk-writer', core.txn_begin, repo, core.TXN_WRITE)
    raw('pruned-head', tx, remote=b'origin')
    raw('pruned-tag', tx, core.REF_TAG, b'origin')
    call('new-definition', core.txn_remote_get, tx, b'origin')
    plan('empty-ack', tx, expected=NEW)
    bulk = [put(core.REF_HEAD, None, BASE, ('n%03d' % i).encode()) for i in range(256)]
    plan('bulk-256', tx, bulk, expected=NEW)
    raw('bulk-last', tx, remote=b'origin', name=b'n255')
    plan('conversion-row', tx, [(1,)], expected=NEW)
    plan('conversion-target', tx, [(1, b'x', None, core.TRACKING_KEEP, BASE)], expected=NEW)
    plan('conversion-guard', tx, [(1, b'x', b'bad', core.TRACKING_PUT, BASE)], expected=NEW)
    plan('conversion-limit', tx, bulk + bulk[:1], expected=NEW)
    plan('conversion-sequence', tx, iter(bulk), expected=NEW)
    call('bulk-commit', core.txn_commit, tx)
    tx = call('final-reader', core.txn_begin, repo, core.TXN_READ)
    raw('final-head', tx)
    raw('final-index', tx, core.REF_INDEX)
    raw('final-bulk', tx, remote=b'origin', name=b'n255')
    raw('invalid-remote-index', tx, core.REF_INDEX, b'origin')
    call('final-abort', core.txn_abort, tx)
    call('close', core.repo_close, repo)
    return attempts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument('rules', type=Path)
    parser.add_argument('--observe-only', action='store_true', help='memory-check mode; no behavioral verdict claimed')
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix='dml-guarded-refs-') as directory:
        work = Path(directory).resolve(strict=True)
        attempts = observe(work)
        observations = [dict(attempts=attempts)]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + '\n', encoding='utf-8')
        if not args.observe_only:
            verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
            requests = [dict(op=a['label'].replace('-', '_'), args=[]) for a in attempts]
            check_verdicts([requests], observations, verdicts)
    print(f'Guarded refs: {len(attempts)} single-call observations' +
          (' (memory-check only)' if args.observe_only else ' accepted by Quint'))


if __name__ == '__main__':
    main()
