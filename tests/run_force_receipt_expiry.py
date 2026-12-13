"""Observe M2 application workflows; independent Quint rules own verdicts."""
import argparse
import json
import os
from pathlib import Path
import shutil
from tempfile import TemporaryDirectory
from types import SimpleNamespace

from daggerml import _incremental_sync as sync
from daggerml._sync_files import encoded
from operation_fixtures import alter_scalar
from run_cli_workflow import Observer, repo, seed, DEFAULT_MAP_SIZE
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def workflow(o, backend):
    work = o.directory / backend
    work.mkdir()
    source, destination = work / 'source', work / 'remote'
    ids, _ = seed(source)
    native = backend != 'testcas'
    if native:
        with repo(destination, True):
            pass
    target = {'backend': backend, **({'repository': str(destination)} if backend == 'filesystem' else
              {'host': 'cli-fixture'} if backend == 'ssh' else {'directory': str(destination)})}
    from daggerml import remotes
    with repo(source) as handle:
        remotes.add_remote(handle, b'origin', backend.encode(), {k: v for k, v in target.items() if k != 'backend'})
    o.env['DML_TEST_CLI_SSH_REPO'] = str(destination)
    o.env['DML_TEST_CLI_SSH_LOG'] = str(work / 'ssh.jsonl')
    options = ('--runtime-option', f'map_size={DEFAULT_MAP_SIZE}') if backend == 'testnative' else ()
    args = SimpleNamespace(map_size=DEFAULT_MAP_SIZE, timeout=30, ssh_config=None, manifest_cache=None,
                           runtime_options={'map_size': DEFAULT_MAP_SIZE} if backend == 'testnative' else {})
    def inspect():
        # Filesystem inspection is a test observer, not a wire fallback.
        if native:
            remote = sync.LocalEndpoint(destination, DEFAULT_MAP_SIZE)
            return remote.tip('review'), remote.list_receipts()
        state = json.loads((destination / 'objects/metadata.json').read_bytes())
        from daggerml._push_receipts import inspection
        return state['heads']['review']['root'], [inspection(name, encoded(value)) for name, value in sorted(state['receipts'].items())]
    rows = []
    def call(label, operands, globals=()):
        observed = o.observe(backend + '-' + label, operands, source, globals=(*options, *globals), inspect_native=False, watch=[])
        print(json.dumps({'backend': backend, 'label': label, 'status': observed['status'], 'code': observed['code']}), flush=True)
        tip, receipts = inspect()
        rows.append({'backend': backend, 'label': label, 'status': observed['status'], 'code': observed['code'],
                     'tip': next((name for name, value in ids.items() if value.hex() == tip), 'other'),
                     'receipts': [row['operation_id'] for row in receipts],
                     'force': next((row['updates'][0]['op'] == 'force_put' for row in receipts if row['operation_id'] == 'forced'), False),
                     'timestamps': all(type(row['created_at']) is int and row['created_at'] > 0 for row in receipts)})
    def push(label, root, expected, force=False, extra=()):
        call(label, ['push', 'origin', 'review', '--source-id', ids[root].hex(), '--expected',
                     'absent' if expected is None else ids[expected].hex(), '--operation-id', label,
                     '--state', work / label, *(['--force'] if force else []), *extra])
    push('initial', 'base', None)
    push('nonff', 'side', 'base')
    push('stale', 'side', 'side', True)
    push('forced', 'side', 'base', True)
    alternate = work / 'alternate'
    alternate.mkdir()
    intent = sync.load_state(work / 'forced')
    sync.save_state(alternate, alter_scalar(intent, force=False))
    call('force-collision', ['lookup', '--state', alternate])
    call('tag-force', ['prepare', 'origin', 'review', '--ref-kind', 'tag', '--force', '--expected', ids['side'].hex(),
                       '--source-id', ids['base'].hex(), '--operation-id', 'badtag', '--state', work / 'badtag'])
    call('no-lease', ['prepare', 'origin', 'review', '--force', '--expected', 'absent', '--source-id', ids['base'].hex(),
                      '--operation-id', 'badlease', '--state', work / 'badlease'])
    if backend == 'testnative':
        call('missing-capability', ['prepare', 'origin', 'review', '--force', '--expected', ids['side'].hex(),
             '--source-id', ids['base'].hex(), '--operation-id', 'nocap', '--state', work / 'nocap'],
             ('--runtime-option', 'force_push=false'))
    if backend == 'ssh':
        from daggerml import core
        from daggerml._incremental_files import Manifest
        from daggerml._sync_files import Files
        saved = sync.load_state(work / 'forced')
        captured = Files(work / 'forced/data')
        manifest = Manifest(captured.path('manifests', saved['manifest_sha256']))
        stream = work / 'ancient.dmll'
        manifest.assemble(captured, stream)
        with repo(destination) as handle:
            core.repo_import_incremental_file_expected_receipt(handle, stream, work / 'ancient-index',
                b'review', ids['side'], b'ancient', False, 0, 0)
        o.env['DML_TEST_CLI_RECEIPT_TTL'] = '1d'
        push('native-ttl-publish', 'side', 'side')
        del o.env['DML_TEST_CLI_RECEIPT_TTL']
    call('age-none', ['receipt', 'prune', '--remote', 'origin', '--older-than', '36500d'])
    call('bad-duration', ['receipt', 'prune', '--remote', 'origin', '--older-than', '0s'])
    call('age-mixed', ['receipt', 'prune', 'forced', '--remote', 'origin', '--older-than', '1d'])
    # Inclusive exact cutoff, before/after historical recovery; no sleeping or
    # clock inference. This is one application API call, not native replay.
    if native:
        remote = sync.LocalEndpoint(destination, DEFAULT_MAP_SIZE)
        cutoff = max(row['created_at'] for row in remote.list_receipts())
        remote.prune_receipts_older_than(cutoff)
    else:
        # Backdate only fixture-owned metadata, then exercise opt-in TTL through
        # the real shared CAS engine and adapter, not a mocked publication.
        metadata = destination / 'objects/metadata.json'
        state = json.loads(metadata.read_bytes())
        for receipt in state['receipts'].values():
            receipt['created_at'] = 0
        metadata.write_bytes(encoded(state))
        call('ttl-on', ['receipt', 'ttl', '--remote', 'origin', '1s'])
        push('ttl-publish', 'side', 'side')
    call('expired-lookup', ['lookup', '--state', work / 'forced'])
    if backend == 'testcas':
        call('ttl-off', ['receipt', 'ttl', '--remote', 'origin', 'off'])
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument('scanner', type=Path)
    parser.add_argument('rules', type=Path)
    for name in ('testnative', 'testcas', 'ssh'):
        parser.add_argument('--' + name + '-exe', type=Path, required=True)
    parser.add_argument('--dml', type=Path)
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    args.scanner = args.scanner.absolute()
    args.dml = args.dml.absolute() if args.dml else None
    with TemporaryDirectory(prefix='dml-m2-workflow-') as tmp:
        work = Path(tmp).resolve(strict=True)
        binpath = work / 'bin'
        binpath.mkdir()
        for name in ('testnative', 'testcas', 'ssh'):
            shutil.copy2(getattr(args, name + '_exe'), binpath / ('ssh' if name == 'ssh' else 'dml-remote-' + name))
        o = Observer(work, args)
        o.env.update(PATH=str(binpath) + os.pathsep + os.environ['PATH'], DML_TEST_ADAPTER_PYTHON=os.sys.executable,
                     DML_TEST_PYTHON=os.sys.executable,
                     DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name('cli_ssh_fixture.py').absolute()))
        rows = []
        for backend in ('filesystem', 'ssh', 'testnative', 'testcas'):
            o.env['DML_TEST_ADAPTER_FIXTURE'] = str(Path(__file__).with_name(
                'remote_adapter_native_fixture.py' if backend == 'testnative' else 'remote_adapter_fixture.py').absolute())
            rows.extend(workflow(o, backend))
        observations = [{'attempts': rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + '\n')
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{'op': row['label'], 'args': []} for row in rows]], observations, verdicts)
    print(f'M2 force/receipt expiry: {len(rows)} observations accepted by Quint')


if __name__ == '__main__':
    main()
