"""Single-call native history observations; Quint supplies the behavioral verdicts."""
import argparse
import gc
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def observe(directory):
    attempts, names = [], {}

    def call(label, function, *args):
        status, value, result = 'ok', '', None
        try:
            result = function(*args)
            if label.endswith('-next') or label == 'copied-row':
                state, row = result
                value = state if row is None else '|'.join((state, names[row['id']], names[row['tree']],
                                                          ','.join(names[p] for p in row['parents'])))
        except core.Error as error:
            status = error.args[0]
            value = '|'.join((error.cause, error.stage)) if hasattr(error, 'cause') else ''
        except (TypeError, ValueError, OverflowError, RuntimeError) as error:
            status = type(error).__name__
        attempts.append(dict(label=label, status=status, value=value))
        return result

    repo = core.repo_open(str(directory / 'repo'), True)
    tx = core.txn_begin(repo, core.TXN_WRITE)
    tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE))
    names[tree] = 'tree'
    ids = {}
    for name, parents in [('root', ()), ('first', ('root',)), ('side', ('first',)), ('merge', ('first', 'side'))]:
        ids[name] = core.txn_put_object(tx, core.REC_COMMIT,
                                      core.object_encode(core.REC_COMMIT, tree, *(ids[p] for p in parents)))
        names[ids[name]] = name
    core.txn_commit(tx)
    tx = core.txn_begin(repo, core.TXN_READ)
    saved = None
    for prefix, all_parents, limit, steps in [('first', False, None, 5), ('all', True, None, 6),
                                            ('zero', True, 0, 2), ('finite', True, 2, 4),
                                            ('exact', True, 4, 6)]:
        cursor = call(prefix + '-open', core.history_open, tx, ids['merge'], all_parents, limit)
        for i in range(steps):
            row = call(f'{prefix}-{i}-next', core.history_next, cursor)
            if prefix == 'all' and i == 0:
                saved = row
        if prefix == 'first':
            call('live-abort', core.txn_abort, tx)
            call('live-commit', core.txn_commit, tx)
            for label, function in [('foreign-next', core.history_next), ('foreign-close', core.history_close)]:
                worker = Thread(target=call, args=(label, function, cursor))
                worker.start()
                worker.join()
        call(prefix + '-close', core.history_close, cursor)
        call(prefix + '-close-again', core.history_close, cursor)
        if prefix == 'first':
            call('closed-next', core.history_next, cursor)
    for label, args in [('bad-mode', (tx, ids['root'], 1, None)),
                        ('bad-limit', (tx, ids['root'], True, -1)),
                        ('bool-limit', (tx, ids['root'], True, True)),
                        ('huge-limit', (tx, ids['root'], True, 1 << 64)),
                        ('finite-bound', (tx, ids['root'], True, (1 << 24) + 1)),
                        ('bad-root', (tx, b'x', True, None)),
                        ('bad-txn', (None, ids['root'], True, None))]:
        call(label, core.history_open, *args)
    cursor = call('missing-open', core.history_open, tx, bytes(16), True, None)
    call('missing-next', core.history_next, cursor)
    call('missing-again-next', core.history_next, cursor)
    call('missing-close', core.history_close, cursor)
    # Dropping an open capsule must release scratch and its parent transaction ref.
    forgotten = [core.history_open(tx, ids['merge'], True, None)]
    saved = call('foreign-owned-next', core.history_next, forgotten[0])
    worker = Thread(target=forgotten.clear)
    worker.start()
    worker.join()
    gc.collect()
    call('abort', core.txn_abort, tx)
    call('close', core.repo_close, repo)
    # This observation performs no native call: all row bytes must already be copied.
    attempts.append(dict(label='copied-row', status='ok', value='|'.join(
        (saved[0], names[saved[1]['id']], names[saved[1]['tree']],
         ','.join(names[p] for p in saved[1]['parents'])))))
    return attempts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument('rules', type=Path)
    parser.add_argument('--observe-only', action='store_true', help='memory check only, no behavioral verdict')
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix='dml-history-replay-') as directory:
        work = Path(directory).resolve(strict=True)
        attempts = observe(work)
        observations = [dict(attempts=attempts)]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + '\n', encoding='utf-8')
        if not args.observe_only:
            verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
            check_verdicts([[dict(op=a['label'].replace('-', '_'), args=[]) for a in attempts]], observations, verdicts)
    print(f'Native history: {len(attempts)} observations' +
          (' (memory check only)' if args.observe_only else ' accepted by Quint'))


if __name__ == '__main__':
    main()
