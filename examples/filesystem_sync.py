"""Push or fetch one ref between existing filesystem repositories."""

import argparse
import re
import sys

from daggerml import core


def expected_tip(text):
    if text == "absent":
        return None
    if re.fullmatch(r"[0-9a-fA-F]{32}", text):
        return bytes.fromhex(text)
    raise argparse.ArgumentTypeError("expected 'absent' or a 32-digit hexadecimal commit ID")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for direction, target, help_text in (
        ("push", "destination_ref", "publish to a destination head"),
        ("fetch", "remote", "track the source ref under this remote name in the destination"),
    ):
        command = commands.add_parser(direction, help=help_text)
        command.add_argument("source")
        command.add_argument("source_ref", type=str.encode)
        command.add_argument("destination")
        command.add_argument("target", metavar=target, type=str.encode, help=help_text)
        command.add_argument("expected", type=expected_tip, help="expected destination tip ID or 'absent'")
    args = parser.parse_args()

    stage = "source"
    try:
        source = core.repo_open(args.source, False)
        try:
            bundle = core.repo_export_ref(source, args.source_ref)
        finally:
            core.repo_close(source)

        stage = "destination"
        destination = core.repo_open(args.destination, False)
        try:
            if args.command == "push":
                tip = core.repo_import_commit_expected(destination, bundle, args.target, args.expected)
            else:
                tip = core.repo_import_commit_tracking(destination, bundle, args.target, args.source_ref, args.expected)
        finally:
            core.repo_close(destination)
    except core.Error as error:
        status, _, detail = error.args
        print(f"{stage}: {status}: {detail}", file=sys.stderr)
        return 1
    print(tip.hex())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
