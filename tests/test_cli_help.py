"""CLI help presentation and parser regressions; never execute repository commands."""

import argparse
from contextlib import redirect_stderr, redirect_stdout
import io
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from daggerml import cli


COMMANDS = {
    "version": (), "init": (), "schema": (), "stats": (), "check": (),
    "gc": (), "compact": (), "heads": (), "repack": (), "serve": (),
    "state": ("inspect", "cleanup"), "staging": ("inspect", "cleanup"),
    "receipt": ("list", "inspect", "prune", "ttl"),
    "ref": ("get", "create", "update", "delete"),
    "tracking": ("list", "get", "delete"), "apply": (), "merge": (),
    "pull": (), "log": (),
    "inspect": ("commit", "tree", "dag", "node", "datum", "head", "tracking"),
    "remote": ("add", "list", "show", "remove", "retarget"),
    "push-batch": (), "tip": (), "ls-remote": (), "prepare": (), "push": (),
    "fetch": (), "resume": (), "lookup": (), "completion": (),
}
ID = "0123456789abcdef0123456789abcdef"
TOKEN = "0" * 64


def pages(parser, path=()):
    yield path, parser
    for action in parser._actions:
        if isinstance(action, argparse._SubParsersAction):
            for name, child in action.choices.items():
                yield from pages(child, (*path, name))


def compact(text):
    return " ".join(text.split()).lower()


def rendered_example_lines(parser):
    lines = parser.format_help().splitlines()
    for index, line in enumerate(lines):
        if re.match(r"^\s*(?:recovery )?examples?\b", line, re.IGNORECASE):
            return lines[index + 1:]
    return []


class CliHelpTests(unittest.TestCase):
    def setUp(self):
        self.parser = cli._parser()
        self.pages = dict(pages(self.parser))

    def help(self, *path):
        return self.pages[path].format_help()

    def parse(self, command):
        with redirect_stderr(io.StringIO()):
            args = self.parser.parse_args(command)
            cli._validate(args)
        return args

    def test_complete_command_tree_has_descriptions_and_argument_help(self):
        expected = {(), *((name,) for name in COMMANDS),
                    *((name, child) for name, children in COMMANDS.items() for child in children)}
        self.assertEqual(set(self.pages), expected)
        self.assertEqual(len(self.pages), 58)
        for path, parser in self.pages.items():
            with self.subTest(command=path):
                self.assertTrue(parser.description and parser.description.strip())
                for action in parser._actions:
                    if isinstance(action, argparse._SubParsersAction):
                        self.assertEqual(action.metavar, "COMMAND")
                        rendered = compact(parser.format_help())
                        for name, child in action.choices.items():
                            self.assertTrue(child.description and child.description.strip(), name)
                            self.assertIn(compact(child.description), rendered, name)
                    else:
                        self.assertTrue(action.help and action.help != argparse.SUPPRESS,
                                        (path, action.dest))
                        if action.nargs != 0 and not action.choices:
                            self.assertIsNotNone(action.metavar, (path, action.dest))
                            for metavar in ((action.metavar,) if isinstance(action.metavar, str)
                                            else action.metavar):
                                for part in metavar.split("|"):
                                    if part not in ("absent", "off"):
                                        self.assertRegex(part, r"^[A-Z][A-Z0-9_=.-]*$")

    def test_help_layout_is_bounded_and_independent_of_terminal_width(self):
        for path, parser in self.pages.items():
            with self.subTest(command=path):
                with patch.dict(os.environ, {"COLUMNS": "40"}):
                    narrow = parser.format_help()
                with patch.dict(os.environ, {"COLUMNS": "160"}):
                    wide = parser.format_help()
                self.assertEqual(narrow, wide)
                for line in narrow.splitlines():
                    self.assertLessEqual(len(line), 80, line)

    def test_root_help_lists_every_command_in_groups_without_brace_list(self):
        text = self.help()
        usage = text.split("\n\n", 1)[0]
        self.assertIn("COMMAND", usage)
        self.assertLessEqual(len(usage.splitlines()), 2)
        self.assertNotIn("{version", text)
        for name in COMMANDS:
            self.assertEqual(len(re.findall(rf"(?m)^\s+{re.escape(name)}\s+\S", text)), 1, name)
        # At least three headings distinguish workflows instead of a flat list.
        self.assertGreaterEqual(len(re.findall(r"(?m)^\s*[^\s\n][^\n:]*:\s*$", text)), 4)
        self.assertIn("precede", compact(text))

    def test_every_help_path_exits_before_validation_or_execution(self):
        for path in self.pages:
            with self.subTest(command=path):
                output = io.StringIO()
                with (patch.object(cli, "_validate", side_effect=AssertionError("help validated")),
                      patch.object(cli, "_execute", side_effect=AssertionError("help executed")),
                      redirect_stdout(output), redirect_stderr(io.StringIO())):
                    with self.assertRaises(SystemExit) as raised:
                        cli.main(["--map-size", "1", "--runtime-option", "not-json", *path, "--help"])
                self.assertEqual(raised.exception.code, 0)
                self.assertEqual(output.getvalue(), self.help(*path))

    def test_help_subprocesses_succeed_without_filesystem_effects(self):
        env = dict(os.environ)
        # Meson supplies the current package; make its path independent of cwd.
        env["PYTHONPATH"] = os.pathsep.join(str(Path(path).absolute()) for path in sys.path if path)
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        with tempfile.TemporaryDirectory(prefix="dml-help-") as directory:
            work = Path(directory)
            # Exercise the real module entry point, a group, and important leaves;
            # the in-process check above covers every page without one startup per page.
            for path in ((), ("remote",), ("remote", "add"), ("prepare",), ("pull",), ("gc",),
                         ("completion",)):
                with self.subTest(command=path):
                    child = subprocess.run(
                        [sys.executable, "-B", "-m", "daggerml", "--repo", str(work / "missing"),
                         "--map-size", "1", "--runtime-option", "not-json", "--json",
                         "--ssh-config", str(work / "no-config"), "--pack-cache", str(work / "cache"),
                         *path, "--help"], cwd=work, env=env, capture_output=True,
                        text=True, encoding="utf-8", timeout=15)
                    self.assertEqual(child.returncode, 0, child.stderr)
                    self.assertEqual(child.stderr, "")
                    self.assertEqual(child.stdout, self.help(*path))
                    self.assertEqual(list(work.iterdir()), [])

    def test_usage_shows_required_operands_for_each_mode(self):
        expected = {
            ("push",): ["dml push --state dir", "dml push remote ref --source-id commit_id",
                         "--expected id|absent --operation-id operation_id --state dir"],
            ("fetch",): ["dml fetch remote ref --source-id commit_id",
                          "--expected id|absent --state dir", "dml fetch remote --all --state dir"],
            ("resume",): ["dml resume (dir | --state dir)"],
            ("lookup",): ["dml lookup (dir | --state dir)"],
            ("merge",): ["(source_head | --commit commit_id | --tag name | --tracking remote name)",
                          "[--ff-only | --strict]"],
            ("log",): ["(head | --tracking remote name | --commit commit_id)"],
            ("pull",): ["[--ff-only | --merge [--strict] | --strict]"],
            ("gc",): ["dml gc --remote remote --inspect [--deep]",
                       "dml gc --remote remote --collect",
                       "dml gc --remote remote --expected token --quiescent [--deep]"],
            ("receipt", "prune"): ["operation_id --expected token", "--older-than duration"],
            ("receipt", "ttl"): ["dml receipt ttl --remote remote duration|off"],
            ("remote", "add"): ["remote --backend backend target"],
            ("remote", "retarget"): ["remote --backend backend target [guards]"],
        }
        for path, fragments in expected.items():
            usage = compact(self.pages[path].format_usage())
            for fragment in fragments:
                with self.subTest(command=path, fragment=fragment):
                    self.assertIn(fragment, usage)

    def test_help_documents_defaults_and_public_limits(self):
        expected = {
            (): ["67108864 (64 mib)", "default 120", "default unlimited",
                 "0 pauses before the first", "<repo>/.dml-pack-cache", "unique keys",
                 "finite json", "runtime-only", "1-128 ascii", "start with a letter or digit",
                 "32 hex", "absent is allowed only where shown"],
            ("log",): ["first parents by default", "up to 100", "0 (no traversal)",
                        "16777216", "18446744073709551615"],
            ("completion",): ["bash 4.3+", "older bash omits path matches",
                               "source <(dml completion bash)", "static", "--json"],
        }
        for path, fragments in expected.items():
            for fragment in fragments:
                with self.subTest(command=path, fragment=fragment):
                    self.assertIn(fragment, compact(self.help(*path)))

    def test_help_documents_safety_claims_with_their_negations(self):
        # Check the safety claim, not fragments that also match its opposite
        # (for example, "removes local tracking" without "neither form").
        claims = {
            ("gc",): [r"does not shrink", r"not a lock", r"match inspection depth",
                       r"reinspect while quiescent", r"deletes uncatalogued packs",
                       r"not unreachable records within catalogued packs",
                       r"repack[^.]*without deleting", r"stop all[^\n]*endpoint users"],
            ("repack",): [r"never deletes physical objects", r"no quiescence"],
            ("state", "cleanup"): [r"stop all state users first",
                                     r"--include-unresolved[^.]*recovery evidence",
                                     r"not cancellation or proof of failure", r"reinspect"],
            ("staging", "inspect"): [r"not caller --state", r"does not open lmdb",
                                       r"may open repositories", r"cas staging is unsupported",
                                       r"ssh/repository adapters require server privilege",
                                       r"plain filesystem administration does not"],
            ("staging", "cleanup"): [r"stop all staging users first",
                                       r"not a lock or active-process detector",
                                       r"partial deletion", r"caller recovery state are not deleted"],
            ("receipt", "prune"): [r"inclusive age", r"loses historical acknowledgement",
                                     r"not cancellation", r"never reuse operation ids",
                                     r"missing receipt is not proof"],
            ("receipt", "ttl"): [r"--remote[^.]*cas-store", r"default off",
                                   r"native repository ttl configuration is unsupported"],
            ("ref", "delete"): [r"32 lowercase hexadecimal digits",
                                  r"neither uppercase nor absent",
                                  r"neither form removes local tracking, collects objects or cancels a push"],
            ("push-batch",): [r"for puts[^.]*expected:null[^.]*absence",
                               r"tag puts are create-only",
                               r"delete of either kind requires an exact expected id and target:null"],
            ("fetch",): [r"pins the remote source", r"guards the same-kind local tracking",
                          r"neither mode moves local heads/tags", r"does not prune missing refs",
                          r"up to 256 heads/tags", r"empty selection creates no transfer operation"],
            ("apply",): [r"both the inspected tracking commit", r"expected local head",
                          r"no endpoint is contacted"],
            ("lookup",): [r"historical receipt metadata",
                           r"without opening[^.]*changing saved state or publishing",
                           r"missing receipt is not proof"],
            ("remote", "add"): [r"trusted dml-remote-backend executable",
                                  r"example backend[^.]*dml-remote-example[^.]*illustrative"],
            ("remote", "remove"): [r"definition guards must be paired", r"every tracking head",
                                     r"tracking tags must be pruned separately", r"no blind pruning"],
            ("remote", "retarget"): [r"exact set for the backend", r"without a backend member",
                                       r"definition guards must be paired", r"replacement are atomic"],
        }
        for path, patterns in claims.items():
            for pattern in patterns:
                with self.subTest(command=path, claim=pattern):
                    self.assertRegex(compact(self.help(*path)), pattern)

    def test_packed_push_help_distinguishes_source_binding_and_tracking_effects(self):
        for path in (("prepare",), ("push",)):
            text = compact(self.help(*path))
            for pattern in (r"packed cas[^.]*source[^.]*identity", r"not a payload copy",
                            r"original[^.]*repository", r"selected data", r"-r cannot redirect",
                            r"--expected guards the remote",
                            r"exact non-absent lease", r"tags are create-only"):
                with self.subTest(command=path, claim=pattern):
                    self.assertRegex(text, pattern)
        prepare = compact(self.help("prepare"))
        self.assertRegex(prepare, r"no remote ref is reserved or published")
        self.assertRegex(prepare, r"--force[^.]*negotiates[^.]*ssh")
        push = compact(self.help("push"))
        self.assertRegex(push, r"plans made by prepare[^.]*local tracking unchanged")
        self.assertRegex(push, r"saved python porcelain plans[^.]*tracking[^.]*after remote acknowledgement")
        self.assertRegex(push, r"neither form automatically retries an unknown outcome")
        resume = compact(self.help("resume"))
        self.assertRegex(resume, r"packed cas pushes[^.]*original source repository[^.]*selected data")
        self.assertRegex(resume, r"complete verified pack plan[^.]*recovery without the source")
        self.assertRegex(resume, r"-r cannot redirect")
        self.assertRegex(resume, r"can integrate[^.]*tracking after remote acknowledgement")

    def test_merge_and_pull_help_keep_strict_and_recovery_policies_explicit(self):
        for path in (("merge",), ("pull",)):
            text = compact(self.help(*path))
            with self.subTest(command=path):
                self.assertRegex(text, r"(?:divergence|divergent)[^.]*exactly one merge base")
                self.assertRegex(text, r"--ff-only[^.]*cannot be combined with --strict")
        pull = compact(self.help("pull"))
        for pattern in (r"default policy is fast-forward-only", r"--strict, alone or with --merge",
                        r"may leave tracking updated", r"paused/unknown fetch is never merged",
                        r"state path[^.]*stderr", r"resume completes only that fetch, not the merge",
                        r"--expected and the original policy", r"--ff-only for the default"):
            with self.subTest(claim=pattern):
                self.assertRegex(pull, pattern)
        for path in (("apply",), ("inspect", "tracking")):
            remote = next(action for action in self.pages[path]._actions if action.dest == "remote")
            with self.subTest(command=path):
                self.assertRegex(compact(remote.help), r"local tracking namespace")
                self.assertRegex(compact(remote.help), r"no endpoint")
        merge_expected = next(action for action in self.pages[("merge",)]._actions
                              if action.dest == "expected")
        self.assertNotIn("pull", compact(merge_expected.help))

    def test_examples_cover_remote_setup_and_explicit_sync_workflows(self):
        expected = {
            ("remote", "add"): ["--backend filesystem --repository", "--backend ssh --host",
                                 "--backend s3 --bucket", "--prefix", "--region", "--target-json"],
            ("push",): ["--expected absent", '--expected "$old"', "--operation-id create-main-1",
                         "--operation-id update-main-2"],
            ("fetch",): ["dml fetch", "dml inspect tracking", "dml apply"],
            ("pull",): ["dml inspect tracking", "dml inspect head",
                        'dml merge main --commit "$id" --ff-only --expected "$old"'],
            ("push-batch",): ['"kind":"head"', '"op":"put"', '"expected":null', '"target":'],
            ("gc",): ["--inspect --deep", '--expected "$token" --quiescent --deep', "--collect"],
            ("resume",): ["dml lookup /tmp/", "dml resume /tmp/"],
            ("lookup",): ["dml lookup --state", "dml resume --state"],
        }
        for path, fragments in expected.items():
            text = compact(self.help(*path))
            for fragment in fragments:
                with self.subTest(command=path, fragment=fragment):
                    self.assertIn(fragment, text)

    def test_recovery_and_collection_examples_are_explicitly_guarded(self):
        for path in (("resume",), ("lookup",)):
            text = compact(self.help(*path))
            with self.subTest(command=path):
                self.assertRegex(text, r"independent actions, not a required sequence")
                self.assertRegex(text, r"only when[^#]*intend[^#]*dml resume")
        gc_lines = [compact(line) for line in rendered_example_lines(self.pages[("gc",)])]
        stop = next(index for index, line in enumerate(gc_lines)
                    if line.startswith("#") and "stop all" in line)
        inspect = next(index for index, line in enumerate(gc_lines)
                       if line.startswith("dml ") and "--inspect" in line)
        collect = next(index for index, line in enumerate(gc_lines)
                       if line.startswith("dml ") and "--quiescent" in line)
        self.assertLess(stop, inspect)
        self.assertLess(inspect, collect)

    def test_rendered_shell_examples_parse_and_validate_without_execution(self):
        checked = set()
        count = 0
        for path, parser in self.pages.items():
            # Custom usage also contains indented dml forms with placeholders;
            # only the rendered examples are copyable shell commands.
            lines = iter(rendered_example_lines(parser))
            for line in lines:
                if not re.match(r"^\s+dml ", line):
                    continue
                example = line
                while True:
                    try:
                        command = shlex.split(example, comments=True, posix=True)
                        break
                    except ValueError:
                        continuation = next(lines, None)
                        self.assertIsNotNone(continuation, (path, example))
                        example += "\n" + continuation
                # Shell line continuations disappear before tokenization by a shell.
                command = shlex.split(example.replace("\\\n", ""), comments=True, posix=True)
                substitutions = {"$NEW": ID, "$OLD": ID, "$ID": ID, "$TOKEN": TOKEN}
                command = [substitutions.get(value, value) for value in command]
                with self.subTest(command=path, example=example):
                    self.assertEqual(command[0], "dml")
                    self.parse(command[1:])
                checked.add(path)
                count += 1
        self.assertGreaterEqual(count, 15)
        self.assertTrue({("remote", "add"), ("push",), ("fetch",), ("push-batch",),
                         ("gc",), ("pull",), ("resume",), ("lookup",)} <= checked)

    def test_documented_sync_modes_preserve_parser_contract(self):
        cases = [
            (["push", "--state", "saved"], {"remote": None, "state": "saved"}),
            (["push", "origin", "main", "--source-id", ID, "--expected", "absent",
              "--operation-id", "publish-1", "--state", "new"],
             {"remote": "origin", "ref_kind": "head", "expected": None}),
            (["prepare", "origin", "main", "--source-id", ID, "--expected", ID,
              "--operation-id", "publish-2", "--state", "new", "--force"],
             {"expected": ID, "force": True}),
            (["fetch", "origin", "main", "--source-id", ID, "--expected", "absent", "--state", "new"],
             {"ref_kind": "head", "source_id": ID, "expected": None}),
            (["fetch", "origin", "--all", "--state", "new"], {"all": True, "ref": None}),
            (["resume", "saved"], {"state": "saved"}),
            (["lookup", "--state", "saved"], {"state": "saved"}),
            (["merge", "main", "topic"], {"source": "topic"}),
            (["merge", "main", "--tracking", "origin", "topic"], {"tracking": ["origin", "topic"]}),
            (["merge", "main", "--tag", "v1", "--strict"], {"tag": "v1", "strict": True}),
            (["merge", "main", "topic", "--expected", ID, "--ff-only"],
             {"expected": ID, "ff_only": True, "strict": False}),
            (["log", "--commit", ID, "--max-count", "0"], {"commit": ID, "max_count": 0}),
            (["pull", "origin", "main"], {"ff_only": False, "merge": False, "strict": False}),
            (["pull", "origin", "main", "--ff-only"], {"ff_only": True, "strict": False}),
            (["pull", "origin", "main", "--merge"], {"merge": True, "strict": False}),
            (["pull", "origin", "main", "--strict"], {"merge": False, "strict": True}),
            (["pull", "origin", "main", "--merge", "--strict", "--expected", ID],
             {"merge": True, "strict": True, "expected": ID}),
        ]
        for command, expected in cases:
            with self.subTest(command=command):
                args = self.parse(command)
                for name, value in expected.items():
                    self.assertEqual(getattr(args, name), value)

    def test_invalid_mode_combinations_remain_usage_errors(self):
        commands = [
            ["heads", "--json"], ["--tim", "1", "version"],
            ["push", "--state", "saved", "--ref-kind", "head"],
            ["push", "origin", "main", "--state", "new"],
            ["push", "--state", "saved", "--force"],
            ["push", "--state", "saved", "--source-id", ID],
            ["push", "--state", "saved", "--expected", "absent"],
            ["push", "--state", "saved", "--operation-id", "new-intent"],
            ["prepare", "origin", "main", "--source-id", ID, "--expected", "absent",
             "--operation-id", "p1", "--state", "new", "--force"],
            ["fetch", "origin", "main", "--state", "new"],
            ["fetch", "origin", "--all", "--expected", "absent", "--state", "new"],
            ["fetch", "origin", "--all", "--ref-kind", "head", "--state", "new"],
            ["resume"], ["lookup", "saved", "--state", "other"],
            ["merge", "main"], ["merge", "main", "topic", "--commit", ID],
            ["merge", "main", "topic", "--ff-only", "--strict"],
            ["log"], ["log", "main", "--commit", ID],
            ["pull", "origin", "main", "--ff-only", "--strict"],
            ["pull", "origin", "main", "--ff-only", "--merge"],
            ["gc", "--remote", "origin"], ["gc", "--deep"],
            ["gc", "--remote", "origin", "--inspect", "--expected", TOKEN],
            ["gc", "--remote", "origin", "--collect", "--quiescent"],
            ["gc", "--remote", "origin", "--expected", TOKEN],
            ["receipt", "prune", "publish-1"],
            ["receipt", "prune", "publish-1", "--older-than", "1d"],
            ["receipt", "prune", "--expected", "00", "--older-than", "1d"],
            ["ref", "delete", "main", "--expected", ID.upper()],
            ["ref", "delete", "main", "--expected", "absent"],
            ["remote", "remove", "origin", "--expected-backend", "filesystem"],
            ["remote", "remove", "origin", "--prune-tracking", "main=" + ID,
             "--prune-tracking", "main=" + ID],
            ["remote", "add", "origin", "--backend", "filesystem",
             "--target-json", '{"repository":"/srv/dml"}', "--repository", "/srv/dml"],
            ["remote", "add", "origin", "--backend", "s3", "--bucket", "bucket", "--prefix", "project"],
            ["remote", "add", "origin", "--backend", "plugin"],
        ]
        for command in commands:
            with self.subTest(command=command):
                with self.assertRaises((SystemExit, cli.UsageError)) as raised:
                    self.parse(command)
                if isinstance(raised.exception, SystemExit):
                    self.assertEqual(raised.exception.code, 2)

    def test_maintenance_modes_and_remote_targets_remain_accepted(self):
        commands = [
            ["gc"], ["gc", "--remote", "origin", "--inspect"],
            ["gc", "--remote", "origin", "--collect"],
            ["gc", "--remote", "origin", "--inspect", "--deep"],
            ["gc", "--remote", "origin", "--expected", TOKEN, "--quiescent", "--deep"],
            # Token syntax is validated here, not the existence/content of a receipt.
            ["receipt", "prune", "publish-1", "--expected", "00"],
            ["receipt", "prune", "--older-than", "1d"],
            # Preserve the existing syntax; local TTL remains unsupported at runtime.
            ["receipt", "ttl", "off"],
            ["receipt", "ttl", "--remote", "origin", "off"],
            ["receipt", "ttl", "--remote", "origin", "1h"],
            ["state", "cleanup", "saved", "--expected", TOKEN, "--include-unresolved"],
            ["staging", "cleanup", "--expected", TOKEN, "--quiescent"],
            ["remote", "add", "origin", "--backend", "filesystem", "--repository", "remote-repo"],
            ["remote", "add", "origin", "--backend", "ssh", "--host", "trusted-host"],
            ["remote", "add", "origin", "--backend", "s3", "--bucket", "bucket",
             "--prefix", "project", "--region", "us-east-1"],
            ["remote", "add", "origin", "--backend", "plugin", "--target-json", '{"label":"test"}'],
            ["remote", "remove", "origin", "--expected-backend", "filesystem",
             "--expected-target-json", '{"repository":"/srv/dml"}', "--prune-tracking", "main=" + ID],
        ]
        for command in commands:
            with self.subTest(command=command):
                self.parse(command)

    def test_batch_descriptor_contract_matches_documented_put_force_and_delete(self):
        def descriptor(kind="head", name="main", op="put", expected=None, target=ID):
            return dict(kind=kind, name=name, op=op, expected=expected, target=target)

        def command(updates):
            args = ["push-batch", "origin", "--operation-id", "batch-1", "--state", "new"]
            for row in updates:
                args.extend(["--update", json.dumps(row)])
            return args

        # Head and tag namespaces are distinct. Tag creation is absent-only, but
        # deleting either kind is valid with an exact ID and a null target.
        accepted = [
            [descriptor()],
            [descriptor(expected=ID)],
            [descriptor(kind="tag")],
            [descriptor(op="force_put", expected=ID)],
            [descriptor(op="delete", expected=ID, target=None)],
            [descriptor(kind="tag", op="delete", expected=ID, target=None)],
            [descriptor(), descriptor(kind="tag")],
            [descriptor(name=f"head-{number}") for number in range(256)],
        ]
        for updates in accepted:
            with self.subTest(updates=updates):
                self.assertEqual(self.parse(command(updates)).batch_updates, updates)

        rejected = [
            [descriptor(kind="tag", expected=ID)],
            [descriptor(kind="tag", op="force_put", expected=ID)],
            [descriptor(op="force_put")],
            [descriptor(op="delete", target=None)],
            [descriptor(kind="tag", op="delete", target=None)],
            [descriptor(op="delete", expected=ID)],
            [descriptor(target=None)],
            [descriptor(target=ID.upper())],
            [descriptor(expected=ID.upper())],
            [{**descriptor(), "extra": True}],
            [{key: value for key, value in descriptor().items() if key != "expected"}],
            [descriptor(), descriptor()],
            [descriptor(name=f"head-{number}") for number in range(257)],
        ]
        for updates in rejected:
            with self.subTest(updates=updates), self.assertRaises(cli.UsageError):
                self.parse(command(updates))

        with tempfile.TemporaryDirectory(prefix="dml-help-plan-") as directory:
            plan = Path(directory) / "plan.json"
            for updates in (accepted[5], []):
                plan.write_text(json.dumps(updates), encoding="utf-8")
                args = ["push-batch", "origin", "--operation-id", "batch-1", "--state", "new",
                        "--plan", str(plan)]
                if updates:
                    self.assertEqual(self.parse(args).batch_updates, updates)
                    with self.assertRaises(SystemExit):
                        self.parse([*args, "--update", json.dumps(descriptor())])
                else:
                    with self.assertRaises(cli.UsageError):
                        self.parse(args)

    def test_global_defaults_and_typed_arguments_remain_unchanged(self):
        args = self.parse(["version"])
        for name, expected in {"repo": ".", "map_size": 67108864, "timeout": 120.0,
                               "piece_budget": None, "pack_cache": None,
                               "runtime_option": [], "json": False}.items():
            self.assertEqual(getattr(args, name), expected)
        args = self.parse(["--piece-budget", "0", "--runtime-option", "region=\"test\"", "version"])
        self.assertEqual(args.piece_budget, 0)
        self.assertEqual(args.runtime_options, {"region": "test"})
        self.assertEqual(self.parse(["log", "main"]).max_count, 100)
        for command in (["--runtime-option", "x=1", "--runtime-option", "x=2", "version"],
                        ["--runtime-option", "x=NaN", "version"],
                        ["--timeout", "inf", "version"], ["ref", "get", "_name"],
                        ["receipt", "ttl", "--remote", "origin", "0s"]):
            with self.subTest(command=command), self.assertRaises((SystemExit, cli.UsageError)):
                self.parse(command)


if __name__ == "__main__":
    unittest.main()
