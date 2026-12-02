"""Push, fetch, read a head tip, inspect or apply refs in existing filesystem repositories."""

import argparse
import re
import sys

from daggerml import core
from daggerml._push_receipt import LookupFileError, load_lookup, save_lookup


def commit_id(text):
    if re.fullmatch(r"[0-9a-fA-F]{32}", text):
        return bytes.fromhex(text)
    raise argparse.ArgumentTypeError("expected a 32-digit hexadecimal commit ID")


def expected_tip(text):
    return None if text == "absent" else commit_id(text)


def local(args):
    repo = core.repo_open(args.repository, False)
    try:
        if args.command == "apply":
            core.repo_apply_tracking(repo, args.remote, args.tracking_ref, args.inspected,
                                     args.local_head, args.expected)
            return [args.inspected.hex()]
        txn = core.txn_begin(repo, core.TXN_READ)
        try:
            if args.command == "tip":
                return [core.txn_ref_get(txn, args.ref).hex()]
            tip = core.txn_tracking_ref_get(txn, args.remote, args.tracking_ref)
            packed = core.txn_get_object(txn, core.REC_COMMIT, tip)
            view, _, count = core.object_decode(packed)
            try:
                head = core.txn_ref_get(txn, args.local_head).hex()
            except core.Error as error:
                if error.args[0] != "not_found":
                    raise
                head = "unresolved"
            parents = [core.object_view_parent(view, i).hex() for i in range(count)]
            return [f"tracking {tip.hex()}", f"head {head}", *(f"parent {parent}" for parent in parents)]
        finally:
            core.txn_abort(txn)
    finally:
        core.repo_close(repo)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for direction, target, help_text in (
        ("push", "destination_ref", "publish to a destination head"),
        ("fetch", "remote", "track the source ref under this remote name in the destination"),
    ):
        command = commands.add_parser(direction, help=help_text)
        command.add_argument("source")
        if direction == "push":
            selection = command.add_mutually_exclusive_group(required=True)
            selection.add_argument("source_ref", nargs="?", type=str.encode, help="source head to export")
        else:
            selection = command
            command.add_argument("source_ref", type=str.encode)
        selection.add_argument("--source-id", type=commit_id,
                               help="export this immutable commit" if direction == "push" else "require this source head tip")
        command.add_argument("destination")
        command.add_argument("target", metavar=target, type=str.encode, help=help_text)
        command.add_argument("expected", type=expected_tip, help="expected destination tip ID or 'absent'")
    receipt = commands.add_parser("push-receipt", help="publish an immutable commit with a durable destination receipt")
    receipt.add_argument("source")
    receipt.add_argument("source_id", type=commit_id, help="immutable source commit ID")
    receipt.add_argument("destination")
    receipt.add_argument("target", metavar="destination_ref", type=str.encode)
    receipt.add_argument("expected", type=expected_tip, help="expected destination tip ID or 'absent'")
    receipt.add_argument("operation_id", type=str.encode, help="caller-selected operation ID")
    receipt.add_argument("--save-lookup", metavar="FILE", help="save lookup operands to a new file before pushing")
    lookup = commands.add_parser("lookup-receipt", help="query a historical receiver receipt without publishing")
    lookup.add_argument("destination")
    lookup.add_argument("operands", metavar="FILE", help="lookup operands saved before pushing")
    tip = commands.add_parser("tip", help="read the current peer head without changing any ref")
    tip.add_argument("repository")
    tip.add_argument("ref", type=str.encode)
    for operation, help_text in (
        ("inspect", "read a local tracking tip, parents and destination head"),
        ("apply", "fast-forward a local head from the explicitly inspected tracking tip"),
    ):
        command = commands.add_parser(operation, help=help_text)
        command.add_argument("repository")
        command.add_argument("remote", metavar="remote_label", type=str.encode)
        command.add_argument("tracking_ref", type=str.encode)
        if operation == "apply":
            command.add_argument("inspected", type=commit_id, help="ID actually inspected")
        command.add_argument("local_head", type=str.encode)
        if operation == "apply":
            command.add_argument("expected", type=expected_tip, help="expected local head ID or 'absent'")
    args = parser.parse_args()

    stage = args.command if args.command in ("inspect", "apply") else "source"
    try:
        if args.command in ("tip", "inspect", "apply"):
            print(*local(args), sep="\n")
            return 0
        if args.command == "lookup-receipt":
            operands = load_lookup(args.operands)
        else:
            source = core.repo_open(args.source, False)
            try:
                by_id = args.command != "fetch" and args.source_id is not None
                bundle = (core.repo_export_commit(source, args.source_id) if by_id
                          else core.repo_export_ref(source, args.source_ref))
            finally:
                core.repo_close(source)
            # The selected root is from the same snapshot as the export.
            if args.command == "fetch" and args.source_id is not None and bundle[8:24] != args.source_id:
                print("source: invalid_state", file=sys.stderr)
                return 1
            if args.command == "push-receipt" and args.save_lookup is not None:
                save_lookup(args.save_lookup, args.operation_id, args.target, args.expected, args.source_id, bundle)

        stage = "destination"
        destination = core.repo_open(args.destination, False)
        try:
            if args.command == "lookup-receipt":
                tip = core.repo_lookup_push_receipt(destination, *operands)
            elif args.command == "push-receipt":
                tip = core.repo_import_commit_expected_receipt(destination, bundle, args.target, args.expected,
                                                               args.operation_id)
            elif args.command == "push":
                tip = core.repo_import_commit_expected(destination, bundle, args.target, args.expected)
            else:
                tip = core.repo_import_commit_tracking(destination, bundle, args.target, args.source_ref, args.expected)
        finally:
            core.repo_close(destination)
    except LookupFileError as error:
        print(f"operands: {error}", file=sys.stderr)
        return 1
    except core.Error as error:
        status, _, detail = error.args
        print(f"{stage}: {status}: {detail}", file=sys.stderr)
        return 1
    print(tip.hex())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
