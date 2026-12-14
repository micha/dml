"""Generate completion once, then exercise its installed hook in real Bash."""

import argparse
from contextlib import redirect_stderr, redirect_stdout
import io
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from daggerml import cli


def pages(parser, path=()):
    yield path, parser
    for action in parser._actions:
        if isinstance(action, argparse._SubParsersAction):
            for name, child in action.choices.items():
                yield from pages(child, (*path, name))


# No eval: discover and invoke the actual registered completion function by name.
# An empty PATH makes accidental runtime commands fail, including dml/Python.
DRIVER = r'''
source "$1"
shift
if [[ ${DML_TEST_DISABLE_COMPOPT:-} == 1 ]]; then
    enable -n compopt 2>/dev/null || :
fi
COMP_CWORD=$1
shift
COMP_WORDS=("$@")
COMP_LINE=${DML_TEST_LINE}
COMP_POINT=${#COMP_LINE}
COMPREPLY=()
read -r -a registration <<< "$(complete -p dml)"
function_name=
for ((i=0; i<${#registration[@]}-1; i++)); do
    if [[ ${registration[i]} == -F ]]; then
        function_name=${registration[i+1]}
    fi
done
[[ -n $function_name ]] || exit 91
"$function_name" dml "${COMP_WORDS[COMP_CWORD]}" "${COMP_WORDS[COMP_CWORD-1]}"
if ((${#COMPREPLY[@]})); then
    printf '%s\0' "${COMPREPLY[@]}"
fi
'''


class CliCompletionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bash = None
        env = {key: value for key, value in os.environ.items() if key not in ('BASH_ENV', 'ENV')}
        # Some Nix toolchains put a deliberately minimal Bash (without
        # programmable completion) first on PATH. Use a completion-capable Bash.
        for candidate in dict.fromkeys((shutil.which('bash'), '/bin/bash')):
            if candidate and Path(candidate).is_file():
                probe = subprocess.run([candidate, '--noprofile', '--norc', '-c',
                                        'type complete >/dev/null && '
                                        '(( BASH_VERSINFO[0] > 4 || '
                                        '(BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] >= 3) )) && '
                                        '[[ $(type -t compopt) == builtin ]]'],
                                       env=env, capture_output=True, timeout=10)
                if probe.returncode == 0:
                    cls.bash = candidate
                    break
        if cls.bash is None:
            raise RuntimeError('cli-completion requires Bash 4.3+ with programmable completion; do not skip')
        cls.parser = cli._parser()
        cls.pages = dict(pages(cls.parser))
        output = io.StringIO()
        with redirect_stdout(output):
            status = cli.main(['completion', 'bash'])
        if status != 0:
            raise AssertionError(f'completion generation returned {status}')
        cls.script = output.getvalue()

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='dml-completion-')
        self.addCleanup(self.temporary.cleanup)
        self.work = Path(self.temporary.name)
        self.script_path = self.work / 'completion.bash'
        self.script_path.write_text(self.script, encoding='utf-8')

    def complete(self, *words, cword=None, script=None, line=None, without_compopt=False, bash=None):
        if script is not None:
            self.script_path.write_text(script, encoding='utf-8')
        if cword is None:
            cword = len(words) - 1
        env = {key: value for key, value in os.environ.items()
               if key not in ('BASH_ENV', 'ENV', 'SHELLOPTS', 'BASHOPTS', 'CDPATH')}
        env.update(PATH='', HOME=str(self.work), LC_ALL='C',
                   DML_TEST_LINE=shlex.join(words) if line is None else line)
        if without_compopt:
            env.update(PATH=str(self.work / 'bin'), DML_TEST_DISABLE_COMPOPT='1')
        child = subprocess.run(
            [bash or self.bash, '--noprofile', '--norc', '-c', DRIVER, 'completion-test',
             str(self.script_path), str(cword), *words],
            cwd=self.work, env=env, capture_output=True, timeout=10)
        self.assertEqual(child.returncode, 0, child.stderr.decode('utf-8', 'replace'))
        self.assertEqual(child.stderr, b'')
        return [value.decode('utf-8') for value in child.stdout.split(b'\0') if value]

    def options(self, parser):
        return {option for action in parser._actions for option in action.option_strings
                if action.help != argparse.SUPPRESS}

    def test_every_parser_path_and_command_specific_option_is_generated(self):
        for path, parser in self.pages.items():
            with self.subTest(path=path):
                self.assertEqual(set(self.complete('dml', *path, '-')), self.options(parser))
                children = {name for action in parser._actions
                            if isinstance(action, argparse._SubParsersAction)
                            for name in action.choices}
                if children:
                    self.assertTrue(children <= set(self.complete('dml', *path, '')))
        self.assertEqual(self.complete('dml', 'remote', 're'), ['remove', 'retarget'])
        self.assertEqual(self.complete('dml', 'completion', 'ba'), ['bash'])
        self.assertNotIn('--json', self.complete('dml', 'heads', '-'))
        self.assertNotIn('remote', self.complete('dml', 'remote', ''))

    def test_globals_and_their_values_preserve_command_context(self):
        root = self.options(self.parser)
        for prefix in (('-R', 'remote'), ('--repo', 'remote'), ('-Rremote',),
                       ('--repo=remote',),
                       ('--json', '--timeout', '3', '--runtime-option', 'x="remote"')):
            with self.subTest(prefix=prefix):
                self.assertEqual(set(self.complete('dml', *prefix, '-')), root)
                self.assertEqual(self.complete('dml', *prefix, 'remote', 'sh'), ['show'])
        for prefix in (('--map-size',), ('--runtime-option',), ('--timeout',)):
            with self.subTest(prefix=prefix):
                self.assertEqual(self.complete('dml', *prefix, ''), [])
        self.assertEqual(set(self.complete('dml', '--repo', '=', 'remote', '-',
                                          line='dml --repo=remote -')), root)
        self.assertEqual(self.complete('dml', '--repo', '=', 'remote', 'sh',
                                       line='dml --repo = remote sh'), ['show'])
        self.assertEqual(self.complete('dml', '--repo', 'remote', 'remote', 'show', '-'),
                         ['-h', '--help'])

    def test_all_fixed_option_choices_come_from_argparse(self):
        for path, parser in self.pages.items():
            for action in parser._actions:
                if not action.option_strings or not action.choices:
                    continue
                for option in action.option_strings:
                    with self.subTest(path=path, option=option):
                        expected = [str(choice) for choice in action.choices]
                        self.assertEqual(self.complete('dml', *path, option, ''), expected)
                        if option.startswith('--'):
                            self.assertEqual(self.complete('dml', *path, option + '='),
                                             [option + '=' + choice for choice in expected])
                            self.assertEqual(self.complete('dml', *path, option, '=', '',
                                             line=shlex.join(('dml', *path)) + ' ' + option + '='), expected)
        self.assertEqual(self.complete('dml', 'ls-remote', '--ref-kind', 't'), ['tag'])
        self.assertEqual(self.complete('dml', 'ls-remote', '--ref-kind=t'), ['--ref-kind=tag'])
        self.assertEqual(self.complete('dml', 'ls-remote', '--ref-kind', '=', 't',
                                       line='dml ls-remote --ref-kind=t'), ['tag'])

    def test_option_arity_and_end_of_options_do_not_guess_dynamic_names(self):
        for word in ('--not-an-option=x', '--json=x', '-Zunknown'):
            with self.subTest(word=word):
                self.assertEqual(self.complete('dml', word), [])
        for prefix in (('merge', 'main', '--tracking', 'remote'),
                       ('merge', 'main', '--tracking'), ('push', '--source-id'),
                       ('remote', 'add', '--backend')):
            with self.subTest(prefix=prefix):
                self.assertEqual(self.complete('dml', *prefix, ''), [])
        self.assertIn('--expected', self.complete('dml', 'merge', 'main', '--tracking',
                                                'origin', 'main', '-'))
        self.assertEqual(self.complete('dml', 'remote', 'add', 'origin', ''),
                         self.complete('dml', 'remote', 'add', 'different-name', ''))
        for words in (('heads', '--', '-'), ('remote', 'show', '--', '-'),
                      ('inspect', 'head', ''), ('tip', 'origin', '')):
            with self.subTest(words=words):
                replies = self.complete('dml', *words)
                self.assertFalse(any(value in replies for value in ('origin', 'main', 'completion.bash')))
                if words[-1] == '-':
                    self.assertEqual(replies, [])

    def test_annotated_paths_complete_files_or_directories_with_spaces(self):
        (self.work / 'space dir').mkdir()
        (self.work / 'plain-dir').mkdir()
        (self.work / 'plan file.json').write_text('[]', encoding='utf-8')
        (self.work / 'space dir' / 'nested').mkdir()
        checked = {'file': 0, 'directory': 0}
        for path, parser in self.pages.items():
            for action in parser._actions:
                kind = getattr(action, 'completion', None)
                if kind is None:
                    continue
                checked[kind] += 1
                # All current annotated positional paths are the first positional.
                prefix = ('dml', *path, *((action.option_strings[-1],) if action.option_strings else ()))
                with self.subTest(path=path, argument=action.dest):
                    self.assertIn('space dir', self.complete(*prefix, 'space'))
                    self.assertIn('space dir/nested', self.complete(*prefix, 'space dir/n'))
                    replies = self.complete(*prefix, 'plan')
                    self.assertEqual(replies, ['plan file.json'] if kind == 'file' else [])
        self.assertGreaterEqual(checked['directory'], 8)
        self.assertGreaterEqual(checked['file'], 2)
        self.assertEqual(self.complete('dml', '-Rsp'), ['-Rspace dir/'])
        self.assertEqual(self.complete('dml', '--repo=sp'), ['--repo=space dir/'])
        self.assertEqual(self.complete('dml', '--repo', '=', 'sp', line='dml --repo=sp'), ['space dir'])

    def test_quoted_escaped_home_and_wordbreak_paths(self):
        (self.work / 'space dir').mkdir()
        (self.work / 'foo:bar').mkdir()
        for word, line in (('"space d', 'dml --repo "space d'),
                           ("'space d", "dml --repo 'space d"),
                           ('space\\ d', 'dml --repo space\\ d')):
            with self.subTest(word=word):
                self.assertEqual(self.complete('dml', '--repo', word, line=line), ['space dir'])
        self.assertEqual(self.complete('dml', '--repo', '~/sp', line='dml --repo ~/sp'),
                         ['~/space dir'])
        absolute = str(self.work / 'space dir')
        for word in ('-R~/sp', '--repo=~/sp'):
            with self.subTest(word=word):
                prefix = '-R' if word.startswith('-R') else '--repo='
                self.assertEqual(self.complete('dml', word, line='dml ' + word),
                                 [prefix + absolute + '/'])
        self.assertEqual(self.complete('dml', '--repo', '=', '~/sp', line='dml --repo=~/sp'),
                         [absolute])
        self.assertEqual(self.complete('dml', '--repo', 'foo', ':', 'b',
                                       line='dml --repo foo:b'), ['bar/'])
        self.assertEqual(self.complete('dml', '--repo', '"foo:bar"', 'remote', 'sh',
                                       line='dml --repo "foo:bar" remote sh'), ['show'])
        # Bash 4.3 attaches an opening quote to '=' and can split its quoted
        # value into several COMP_WORDS. Preserve gaps and stop at a closing quote.
        for quote in ('"', "'"):
            with self.subTest(legacy_quote=quote):
                self.assertEqual(self.complete('dml', '--repo', '=' + quote, 'sp',
                                               line='dml --repo=' + quote + 'sp'), ['space dir'])
                self.assertEqual(self.complete('dml', '--repo', '=' + quote, 'space', 'd',
                                               line='dml --repo=' + quote + 'space d'), ['space dir'])
                self.assertEqual(self.complete('dml', '--repo', '=' + quote, 'space',
                                               'dir' + quote, 'remote', 'sh',
                                               line='dml --repo=' + quote + 'space dir' + quote +
                                               ' remote sh'), ['show'])
                self.assertEqual(self.complete('dml', '--repo', '=' + quote, 'space',
                                               'dir' + quote + ' remote sh',
                                               line='dml --repo=' + quote + 'space dir' + quote +
                                               ' remote sh'), ['show'])
        (self.work / 'double  spaced\tdir').mkdir()
        self.assertEqual(self.complete('dml', '--repo', '="', 'double', 'spaced', 'd',
                                       line='dml --repo="double  spaced\td'), ['double  spaced\tdir'])

    def test_completion_never_evaluates_user_input_or_filename_candidates(self):
        names = ['literal$(touch PWNED)', 'literal$(>PWNED)', 'literal`touch PWNED`',
                 'literal space', 'literal\nnewline', 'literal[glob]', 'literal;touch PWNED']
        for name in names:
            (self.work / name).write_text('', encoding='utf-8')
        self.assertEqual(set(self.complete('dml', '--ssh-config', 'literal')), set(names))
        for current in ('$(touch PWNED)', '$(>PWNED)', '`touch PWNED`', '${x[$(>PWNED)]}',
                        'literal[', 'literal*', 'literal;touch PWNED'):
            with self.subTest(current=current):
                self.complete('dml', '--ssh-config', current)
                self.complete('dml', '-R', current, 'remote', 'sh')
        self.assertFalse((self.work / 'PWNED').exists())

    def test_pre_43_version_gate_keeps_static_completion_without_paths(self):
        (self.work / 'space dir').mkdir()
        # Exercise all version-gate branches on the available interpreter. The
        # version array is readonly, so substitute only its two reads in the
        # generated script; this does not claim old-interpreter syntax coverage.
        self.assertEqual(self.script.count('BASH_VERSINFO[0]'), 2)
        self.assertEqual(self.script.count('BASH_VERSINFO[1]'), 1)
        for major, minor in ((3, 2), (4, 0), (4, 1), (4, 2), (4, 3), (5, 0)):
            script = self.script.replace('BASH_VERSINFO[0]', str(major)).replace(
                'BASH_VERSINFO[1]', str(minor))
            with self.subTest(version=(major, minor)):
                expected = ['space dir'] if (major, minor) >= (4, 3) else []
                self.assertEqual(self.complete('dml', '--repo', 'sp', script=script), expected)
                self.assertEqual(self.complete('dml', 'remote', 'sh'), ['show'])
                self.assertIn('--ref-kind', self.complete('dml', 'tip', '-'))
                self.assertEqual(self.complete('dml', 'tip', '--ref-kind', 't'), ['tag'])

    def test_system_bash_without_compopt_keeps_safe_reduced_completion(self):
        # Bash 3.2 has complete but no compopt. An executable of that name must
        # not be consulted. Also exercise macOS's system Bash when available.
        (self.work / 'bin').mkdir()
        executable = self.work / 'bin' / 'compopt'
        executable.write_text('#!/bin/sh\n: > PWNED\n', encoding='utf-8')
        executable.chmod(0o755)
        (self.work / 'space dir').mkdir()
        bash = '/bin/bash' if Path('/bin/bash').is_file() else self.bash
        self.assertEqual(self.complete('dml', '--repo', 'sp', without_compopt=True, bash=bash), [])
        self.assertEqual(self.complete('dml', 'remote', 'sh', without_compopt=True, bash=bash), ['show'])
        self.assertIn('--ref-kind', self.complete('dml', 'tip', '-', without_compopt=True, bash=bash))
        self.assertEqual(self.complete('dml', 'tip', '--ref-kind', 't',
                                       without_compopt=True, bash=bash), ['tag'])
        self.assertFalse((self.work / 'PWNED').exists())

    @unittest.skipIf(os.name == 'nt', 'Readline PTY integration requires a Unix terminal')
    def test_readline_inserts_paths_with_correct_shell_argument_values(self):
        import pty
        import select
        import signal
        import termios
        import time

        (self.work / 'remote').mkdir()
        (self.work / 'space dir').mkdir()
        for name in ('plain-dir', 'repo-dir1', 'repo-dir2', 'ambiguous one', 'ambiguous two',
                     'café one', 'café two', "quote'one", "quote'two", 'double  spaces'):
            (self.work / name).mkdir()
        special_files = ('literal$(>PWNED)', 'back\\slash', 'line\nfile', 'plain-file')
        for name in special_files:
            (self.work / name).write_text('', encoding='utf-8')
        # Exercise quoting in HOME itself, including after a second Tab.
        home = self.work / "homecafé'$(>PWNED) space"
        home.mkdir()
        (home / 'space dir').mkdir()
        (home / 'space dir' / 'nested dir').mkdir()
        (home / 'similar one').mkdir()
        (home / 'similar two').mkdir()
        (home / 'ssh config').write_text('', encoding='utf-8')
        absolute = str(home / 'space dir') + '/'
        config = str(home / 'ssh config')
        # Inspect both Readline's text and argv after Bash parses it. shlex.split
        # alone cannot detect a quoted/escaped tilde reaching dml literally.
        cases = [
            (b'dml rem\t', ['remote'], ['remote'], True),
            (b'dml --repo plain\t', ['--repo', 'plain-dir/'], ['--repo', 'plain-dir/'], False),
            (b'dml --repo repo-d\t\t', ['--repo', 'repo-dir'], ['--repo', 'repo-dir'], False),
            (b'dml --repo repo-d\t\t1\t', ['--repo', 'repo-dir1/'], ['--repo', 'repo-dir1/'], False),
            (b'dml --repo=repo-d\t\t1\t', ['--repo=repo-dir1/'], ['--repo=repo-dir1/'], False),
            (b'dml -Rrepo-d\t\t1\t', ['-Rrepo-dir1/'], ['-Rrepo-dir1/'], False),
            (b'dml --repo "repo-d\t\t1\t', ['--repo', 'repo-dir1/'], ['--repo', 'repo-dir1/'], False),
            (b"dml --repo 'repo-d\t\t1\t", ['--repo', 'repo-dir1/'], ['--repo', 'repo-dir1/'], False),
            (b'dml --repo amb\t\tone\t', ['--repo', 'ambiguous one/'], ['--repo', 'ambiguous one/'], False),
            (b'dml --repo "amb\t\tone\t', ['--repo', 'ambiguous one/'], ['--repo', 'ambiguous one/'], False),
            (b"dml --repo 'amb\t\tone\t", ['--repo', 'ambiguous one/'], ['--repo', 'ambiguous one/'], False),
            (b'dml --repo caf\t\tone\t', ['--repo', 'café one/'], ['--repo', 'café one/'], False),
            (b'dml --repo quo\t\tone\t', ['--repo', "quote'one/"], ['--repo', "quote'one/"], False),
            (b'dml --repo "quo\t\tone\t', ['--repo', "quote'one/"], ['--repo', "quote'one/"], False),
            (b'dml --ssh-config plain-f\t', ['--ssh-config', 'plain-file'], ['--ssh-config', 'plain-file'], True),
            (b'dml --repo sp\t', ['--repo', 'space dir/'], ['--repo', 'space dir/'], False),
            (b'dml --repo "space d\t', ['--repo', 'space dir/'], ['--repo', 'space dir/'], False),
            (b"dml --repo 'space d\t", ['--repo', 'space dir/'], ['--repo', 'space dir/'], False),
            (b'dml --repo space\\ d\t', ['--repo', 'space dir/'], ['--repo', 'space dir/'], False),
            (b'dml --repo="sp\t', ['--repo=space dir/'], ['--repo=space dir/'], False),
            (b'dml --repo="space d\t', ['--repo=space dir/'], ['--repo=space dir/'], False),
            (b"dml --repo='space d\t", ['--repo=space dir/'], ['--repo=space dir/'], False),
            (b'dml --repo="double  sp\t', ['--repo=double  spaces/'], ['--repo=double  spaces/'], False),
            (b'dml --repo="space dir" remote sh\t', ['--repo=space dir', 'remote', 'show'],
             ['--repo=space dir', 'remote', 'show'], True),
            (b'dml -R"sp\t', ['-Rspace dir/'], ['-Rspace dir/'], False),
            (b'dml -R ~/sp\t', ['-R', '~/space dir/'], ['-R', absolute], False),
            (b'dml --repo ~/sp\t', ['--repo', '~/space dir/'], ['--repo', absolute], False),
            (b'dml -R~/sp\t', ['-R' + absolute], ['-R' + absolute], False),
            (b'dml --repo=~/sp\t', ['--repo=' + absolute], ['--repo=' + absolute], False),
            (b'dml -R"~/sp\t', ['-R' + absolute], ['-R' + absolute], False),
            (b'dml --repo="~/sp\t', ['--repo=' + absolute], ['--repo=' + absolute], False),
            (b'dml -R "~/sp\t', ['-R', absolute], ['-R', absolute], False),
            (b"dml -R '~/sp\t", ['-R', absolute], ['-R', absolute], False),
            (b'dml -R \\~/sp\t', ['-R', absolute], ['-R', absolute], False),
            (b'dml --ssh-config ~/ssh\t', ['--ssh-config', '~/ssh config'],
             ['--ssh-config', config], True),
            (b'dml --ssh-config=~/ssh\t', ['--ssh-config=' + config],
             ['--ssh-config=' + config], True),
            (b'dml --ssh-config="~/ssh\t', ['--ssh-config=' + config],
             ['--ssh-config=' + config], True),
            (b'dml -R ~/sp\tne\t', ['-R', '~/space dir/nested dir/'],
             ['-R', absolute + 'nested dir/'], False),
            (b'dml -R"~/sp\tne\t', ['-R' + absolute + 'nested dir/'],
             ['-R' + absolute + 'nested dir/'], False),
            (b'dml --repo="~/sp\tne\t', ['--repo=' + absolute + 'nested dir/'],
             ['--repo=' + absolute + 'nested dir/'], False),
            (b'dml -R"~/simi\tone\t', ['-R' + str(home / 'similar one') + '/'],
             ['-R' + str(home / 'similar one') + '/'], False),
            (b'dml --repo=~/simi\tone\t', ['--repo=' + str(home / 'similar one') + '/'],
             ['--repo=' + str(home / 'similar one') + '/'], False),
        ]
        for name in special_files[:-1]:
            prefix = name[:4].encode('utf-8')
            for quote in (b'', b'"', b"'"):
                cases.append((b'dml --ssh-config ' + quote + prefix + b'\t',
                              ['--ssh-config', name], ['--ssh-config', name], True))
        pid, terminal = pty.fork()
        if pid == 0:
            # Preserve literal filename newlines in capture/argv output rather
            # than translating them to terminal CRLF sequences.
            settings = termios.tcgetattr(0)
            settings[1] &= ~termios.ONLCR
            termios.tcsetattr(0, termios.TCSANOW, settings)
            os.chdir(self.work)
            env = {key: value for key, value in os.environ.items()
                   if key not in ('BASH_ENV', 'ENV', 'SHELLOPTS', 'BASHOPTS', 'CDPATH', 'PROMPT_COMMAND')}
            env.update(PS1='DML_TEST> ', PS2='', HOME=str(home), HISTFILE='/dev/null',
                       INPUTRC='/dev/null', TERM='dumb', LC_ALL='C')
            os.execve(self.bash, [self.bash, '--noprofile', '--norc', '-i'], env)

        pending = b''

        def receive(marker):
            nonlocal pending
            deadline = time.monotonic() + 10
            while marker not in pending:
                remaining = deadline - time.monotonic()
                self.assertGreater(remaining, 0, repr(pending))
                ready, _, _ = select.select([terminal], [], [], remaining)
                self.assertTrue(ready, repr(pending))
                chunk = os.read(terminal, 65536)
                self.assertTrue(chunk, repr(pending))
                pending += chunk
            end = pending.index(marker) + len(marker)
            output, pending = pending[:end], pending[end:]
            return output

        try:
            receive(b'DML_TEST> ')
            setup = ('source ' + shlex.quote(str(self.script_path)) + '; PATH=; '
                     '_dml_test_capture() { printf "\\036%s\\037" "$READLINE_LINE"; }; '
                     'dml() { printf "\\034"; printf "%s\\0" "$@"; printf "\\035"; }; '
                     'bind -x \'"\\C-x\\C-p":_dml_test_capture\'\n')
            os.write(terminal, setup.encode('utf-8'))
            receive(b'DML_TEST> ')
            # Capture each ambiguous state without executing it: an active
            # input quote may intentionally remain open until a name is chosen.
            # Repeated Tabs must list candidates without growing quote syntax.
            ambiguous_inputs = (
                (b'dml -R ', b'repo-dir1/'),
                (b'dml -R ./', b'repo-dir1/'),
                (b'dml -R repo-d', b'repo-dir1/'),
                (b'dml -R amb', b'one/'),
                (b'dml -R "amb', b'one/'),
                (b"dml -R 'amb", b'one/'),
            )
            for typed, listed_candidate in ambiguous_inputs:
                first_line = second_line = None
                for tabs in range(1, 5):
                    # Keep Tabs consecutive: the capture binding itself resets
                    # Readline's previous-command state for showing a listing.
                    os.write(terminal, typed + b'\t' * tabs + b'\x18\x10')
                    output = receive(b'\x1f')
                    captured = output.rsplit(b'\x1e', 1)[-1][:-1].decode('utf-8')
                    with self.subTest(ambiguous=typed, tabs=tabs):
                        if first_line is None:
                            first_line = captured
                        if tabs == 2:
                            second_line = captured
                        self.assertEqual(shlex.split(captured), shlex.split(first_line), captured)
                        self.assertLessEqual(len(captured), len(first_line), captured)
                        if tabs >= 2:
                            self.assertEqual(captured, second_line, captured)
                        # Quoted inputs normalize on Tab 2; Readline may need
                        # another Tab before treating the next as a list request.
                        if tabs == 4:
                            self.assertIn(listed_candidate, output.split(b'\x1e', 1)[0])
                    os.write(terminal, b'\x15')
            for typed, expected_text, expected_arguments, trailing_space in cases:
                # Execute only these fixed test commands normally, never eval
                # a captured line. dml is the builtin-only argv recorder above.
                # Protocol failures abort this test rather than continue with
                # an unfinished shell command and cause cascading timeouts.
                os.write(terminal, typed + b'\x18\x10\n')
                captured = receive(b'\x1f').rsplit(b'\x1e', 1)[-1][:-1].decode('utf-8')
                argument_bytes = receive(b'\x1d').rsplit(b'\x1c', 1)[-1][:-1]
                arguments = [value.decode('utf-8') for value in argument_bytes.split(b'\0')[:-1]]
                receive(b'DML_TEST> ')
                with self.subTest(typed=typed):
                    self.assertEqual(shlex.split(captured), ['dml', *expected_text], captured)
                    self.assertEqual(arguments, expected_arguments, captured)
                    self.assertEqual(captured.endswith(' '), trailing_space, captured)
                    if typed in (b'dml --repo plain\t', b'dml --repo repo-d\t\t',
                                 b'dml --repo repo-d\t\t1\t', b'dml --ssh-config plain-f\t'):
                        self.assertEqual(captured, 'dml ' + ' '.join(expected_text) +
                                         (' ' if trailing_space else ''))
            self.assertFalse((self.work / 'PWNED').exists(), 'completed filename was evaluated as shell code')
        finally:
            os.close(terminal)
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.waitpid(pid, 0)

    def test_help_saved_script_sources_without_searching_path(self):
        help_text = self.pages[('completion',)].format_help()
        self.assertIn('dml completion bash > ~/.dml-completion.bash', help_text)
        source_command = 'source ~/.dml-completion.bash'
        self.assertIn(source_command, help_text)
        (self.work / '.dml-completion.bash').write_text(self.script, encoding='utf-8')
        env = {key: value for key, value in os.environ.items() if key not in ('BASH_ENV', 'ENV')}
        env.update(PATH='', HOME=str(self.work))
        child = subprocess.run(
            [self.bash, '--noprofile', '--norc', '-c', source_command + '\ncomplete -p dml'],
            cwd=self.work, env=env, capture_output=True, text=True, encoding='utf-8', timeout=10)
        self.assertEqual(child.returncode, 0, child.stderr)
        self.assertEqual(child.stderr, '')
        self.assertIn(' -F ', child.stdout)
        self.assertTrue(child.stdout.endswith(' dml\n'), child.stdout)

    def test_generation_is_deterministic_standalone_and_parser_driven(self):
        from daggerml import _completion
        output = io.StringIO()
        with redirect_stdout(output):
            self.assertEqual(cli.main(['completion', 'bash']), 0)
        self.assertEqual(self.script, output.getvalue())
        self.assertTrue(self.script.endswith('\n'))
        # A new parser node, alias, option, nargs=2 and unusual choice must be
        # reflected without adding command/option names in the generator.
        parser = argparse.ArgumentParser(prog='dml', allow_abbrev=False)
        commands = parser.add_subparsers(dest='command')
        custom = commands.add_parser('future-command', aliases=['future-alias'])
        custom.add_argument('--pair', nargs=2)
        choices = ['plain', "quote'and space", '$(touch PWNED)', '`touch PWNED`', '*[x]']
        custom.add_argument('--new-choice', choices=choices)
        script = _completion.bash(parser)
        self.assertIn('future-command', self.complete('dml', '', script=script))
        self.assertIn('--new-choice', self.complete('dml', 'future-alias', '-'))
        self.assertEqual(self.complete('dml', 'future-command', '--new-choice', ''), choices)
        self.assertEqual(self.complete('dml', 'future-command', '--pair', 'one', ''), [])
        self.assertIn('--new-choice', self.complete('dml', 'future-command', '--pair', 'one', 'two', '-'))
        self.assertFalse((self.work / 'PWNED').exists())

    def test_cli_generation_bypasses_repository_and_semantic_validation(self):
        output = io.StringIO()
        with (patch.object(cli, '_validate', side_effect=AssertionError('completion validated')),
              patch.object(cli, '_execute', side_effect=AssertionError('completion executed')),
              redirect_stdout(output), redirect_stderr(io.StringIO())):
            status = cli.main(['--repo', str(self.work / 'missing'), '--map-size', '1',
                               '--runtime-option', 'not-json', '--ssh-config', str(self.work / 'missing-config'),
                               '--pack-cache', str(self.work / 'missing-cache'), 'completion', 'bash'])
        self.assertEqual(status, 0)
        self.assertEqual(output.getvalue(), self.script)
        self.assertEqual(list(self.work.iterdir()), [self.script_path])

    def test_invalid_completion_invocations_are_usage_errors_without_stdout(self):
        for command in (['completion'], ['completion', 'fish'], ['completion', 'bash', 'extra'],
                        ['completion', 'bash', '--json'], ['--json', 'completion', 'bash']):
            with self.subTest(command=command), redirect_stdout(io.StringIO()) as output, \
                    redirect_stderr(io.StringIO()) as errors:
                with self.assertRaises(SystemExit) as raised:
                    cli.main(command)
                self.assertEqual(raised.exception.code, 2)
                self.assertEqual(output.getvalue(), '')
                self.assertIn('invalid_argument', errors.getvalue())

    def test_real_module_output_sources_via_process_substitution(self):
        # Generation needs the current built Python package once; the resulting
        # hook still works after PATH is cleared. No installed/stale .venv CLI.
        env = {key: value for key, value in os.environ.items() if key not in ('BASH_ENV', 'ENV')}
        env['PYTHONPATH'] = os.pathsep.join(str(Path(path).absolute()) for path in sys.path if path)
        env['PYTHONDONTWRITEBYTECODE'] = '1'
        child = subprocess.run(
            [self.bash, '--noprofile', '--norc', '-c',
             'source <("$1" -B -m daggerml completion bash)\n'
             'PATH=\nCOMP_WORDS=(dml remote sh)\nCOMP_CWORD=2\nCOMP_LINE="dml remote sh"\n'
             'COMP_POINT=${#COMP_LINE}\n_dml_completion\nprintf "%s\\n" "${COMPREPLY[@]}"',
             'completion-source-test', sys.executable], cwd=self.work, env=env,
            capture_output=True, text=True, encoding='utf-8', timeout=15)
        self.assertEqual(child.returncode, 0, child.stderr)
        self.assertEqual(child.stderr, '')
        self.assertEqual(child.stdout, 'show\n')
        self.assertEqual(list(self.work.iterdir()), [self.script_path])


if __name__ == '__main__':
    unittest.main()
