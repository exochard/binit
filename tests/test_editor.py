import fcntl
import os
import re
import select
import shlex
import signal
import struct
import subprocess
import sys
import termios
import textwrap
import time
import unittest

from test_completion import MODULE, Session, terminal

PROMPT = 'READY> '
WRAPPED = 'echo ' + 'a' * 28 + '; ls -l | cat'


def prompt_row(session):
    return max(y for y, row in enumerate(session.screen.display) if PROMPT in row)


def settle(session):
    """The harness resize leaves a doubled prompt under a custom redisplay; start a fresh prompt."""
    session.pump(.3)
    session.send(b'\x03')
    session.pump(.3)


def typed(session):
    """The input as it sits on screen, from the last prompt row up to the cursor."""
    rows, cursor = session.screen.display, session.screen.cursor
    start = prompt_row(session)
    return (''.join(rows[start:cursor.y]) + rows[cursor.y][:cursor.x]).split(PROMPT, 1)[-1]


def foreground(session, offset, prompt_cells=len(PROMPT)):
    """Foreground colour of the input byte at offset, following the 40-column wrap."""
    position = prompt_cells + offset
    cell = session.screen.buffer[prompt_row(session) + position // 40][position % 40]
    return cell.fg


class EditorTests(unittest.TestCase):
    def test_word_and_character_suggestions_keep_end_for_full_acceptance(self):
        for mode, unit, expected in (('emacs', 'word', 'echo naïve'), ('vi', 'character', 'echo n')):
            extra = (f"BINIT_SUGGESTION_ACCEPT={unit}\nhistory -s 'echo naïve example'\n"
                     "binit_complete editor suggestions on\n")
            with self.subTest(unit=unit), Session(extra=extra, mode=mode) as session:
                session.send('echo ')
                session.wait(lambda: 'naïve example' in session.text)
                session.send(b'\x06')
                self.assertEqual(session.capture()[1], expected)
                session.send(b'\x1b[F')
                self.assertEqual(session.capture()[1], 'echo naïve example')

    def test_previous_command_strategy_prefers_the_matching_predecessor(self):
        # The repeated entry must stay twice whatever HISTCONTROL the caller exports.
        extra = ("BINIT_SUGGESTION_STRATEGIES=previous,history\nHISTCONTROL=\n"
                 "history -s 'echo context'\nhistory -s 'git cherry-pick'\n"
                 "history -s 'echo unrelated'\nhistory -s 'git checkout'\n"
                 "history -s 'echo context'\nbinit_complete editor suggestions on\n")
        with Session(extra=extra) as session:
            session.send('git ch')
            session.wait(lambda: 'git cherry-pick' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'git cherry-pick')

    def test_path_strategy_suggests_the_rest_of_file_and_command_names(self):
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        extra = (f"__binit_manager={manager}\nPATH=$PWD/bin:$PATH\nHISTCONTROL=\n"
                 "history -s 'cat fixture.old'\nbinit_complete editor suggestions on\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode, values=0) as session:
                (session.directory / 'fixture.txt').touch()
                (session.directory / 'two words.txt').touch()
                (session.directory / 'folder').mkdir()
                tool = session.directory / 'bin' / 'binit-demo-tool'
                tool.parent.mkdir()
                tool.write_text('#!/bin/sh\n')
                tool.chmod(0o700)
                settle(session)
                for typed, shown, accepted in (
                        ('cat fix', 'cat fixture.old', 'cat fixture.old'),
                        ('less fix', 'less fixture.txt', 'less fixture.txt'),
                        ('cd fol', 'cd folder/', 'cd folder/'),
                        ('cat two', 'cat two\\ words.txt', 'cat two\\ words.txt'),
                        ('binit-demo-t', 'binit-demo-tool', 'binit-demo-tool')):
                    session.send(typed)
                    session.wait(lambda: shown in session.text)
                    session.send(b'\x1b[C')
                    self.assertEqual(session.capture()[1], accepted)
                    session.send(b'\x15')
                    session.pump(.05)

    def test_abbreviations_expand_command_names_on_space_and_enter(self):
        extra = ("declare -A BINIT_ABBREVIATIONS=([gco]='git checkout' [gst]='git status')\n"
                 "git() { printf 'RAN:%s\\n' \"$*\"; }\nHISTCONTROL=\n"
                 "binit_complete editor abbreviations auto\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode, values=0) as session:
                for keys, line in (('gco main', 'git checkout main'), ('echo gco x', 'echo gco x'),
                                   ("'gco' x", "'gco' x"), ('\\gco x', '\\gco x'),
                                   ('true | gco x', 'true | git checkout x'), ('gcox ', 'gcox '),
                                   ('echo x >&gco ', 'echo x >&gco '), ('echo a\\;gco x', 'echo a\\;gco x'),
                                   ('echo $(( gco ', 'echo $(( gco ')):
                    session.send(keys)
                    self.assertEqual(session.capture()[1], line)
                    session.send(b'\x15')
                    session.pump(.05)
                # A here-document body is text, not a command.
                session.send(b'cat <<EOF\rgco x\rEOF\r')
                session.wait(lambda: re.search(r'(?m)^gco x *$', session.text))
                session.send(b'gst\r')
                session.wait(lambda: 'RAN:status' in session.text)
                session.send(b'history 2\r')
                session.wait(lambda: re.search(r'\d+  git status', session.text))
        with Session(extra=extra.replace('declare -A', 'declare -a'), values=0) as session:
            session.send(b'binit_complete editor status\r')
            session.wait(lambda: re.search(r'highlighting +', session.text))
            self.assertNotIn('abbreviations', session.text)

    def test_word_keys_accept_a_suggestion_one_word_at_a_time(self):
        extra = "HISTCONTROL=\nhistory -s 'git commit --amend'\nbinit_complete editor suggestions on\n"
        for mode, keys in (('emacs', (b'\x1bf', b'\x1b[1;5C')), ('vi', (b'\x1b[1;5C', b'\x1b[1;3C'))):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                session.send('git c')
                session.wait(lambda: 'git commit --amend' in session.text)
                session.send(keys[0])
                self.assertEqual(session.capture()[1], 'git commit')
                session.send(keys[1])
                self.assertEqual(session.capture()[1], 'git commit --amend')

    def test_completion_suggestion_uses_only_an_isolated_registered_provider(self):
        python = shlex.quote(sys.executable)
        provider = shlex.quote("import sys; sys.stdout.buffer.write(b'answer\\0')")
        extra = "BINIT_SUGGESTION_STRATEGIES=completion\nbinit_complete editor suggestions on\n"
        with Session(extra=extra, framework=True) as session:
            session.send(f"binit completions register suggest_demo {python} -c {provider}\n")
            session.pump(.15)
            session.send('suggest_demo an')
            session.wait(lambda: 'suggest_demo answer' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'suggest_demo answer')

    def test_suggestion_ignore_and_style_apply_under_the_input_limit(self):
        extra = ("BINIT_SUGGESTION_LIMIT=6\nBINIT_SUGGESTION_IGNORE='echo secret*'\n"
                 "BINIT_SUGGESTION_STYLE=underline\nhistory -s 'echo safe'\n"
                 "history -s 'echo secret'\nbinit_complete editor suggestions on\n")
        with Session(extra=extra) as session:
            session.send('echo ')
            session.wait(lambda: 'echo safe' in session.text)
            self.assertIn(b'\x1b[4m', session.transcript)
            session.send('sec')
            session.pump(.12)
            self.assertNotIn('echo secret', session.text)

    def test_default_suggestion_uses_dim_italic_and_supports_dim_and_italic(self):
        for style, expected in ((None, b'\x1b[2;3m'), ('dim', b'\x1b[2m'), ('italic', b'\x1b[3m')):
            assign = f'BINIT_SUGGESTION_STYLE={style}\n' if style else ''
            extra = f"{assign}history -s 'echo signal-ghost'\nbinit_complete editor suggestions on\n"
            with self.subTest(style=style or 'default'), Session(extra=extra) as session:
                session.send('echo ')
                session.wait(lambda: 'echo signal-ghost' in session.text)
                self.assertIn(expected, session.transcript)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_highlighting_respects_no_color_and_signal_defaults(self):
        with Session(extra="BINIT_HIGHLIGHT_EXTENDED=1\nbinit_complete editor highlighting on\n") as session:
            session.send('git status # note')
            session.wait(lambda: b'\x1b[1;34mstatus' in session.transcript)
            self.assertIn(b'\x1b[2;3m# note', session.transcript)
            session.send(b'\x03')
            session.pump(.06)
        with Session(extra="NO_COLOR=1\nbinit_complete editor highlighting on\n") as session:
            session.transcript.clear()
            session.send('echo plain')
            session.wait(lambda: 'echo plain' in session.text)
            self.assertNotRegex(bytes(session.transcript), rb'\x1b\[[0-9;]*m')

    def test_completion_suggestion_is_cancelled_by_typing(self):
        python = shlex.quote(sys.executable)
        provider = shlex.quote(
            "import sys, time\nfrom pathlib import Path\n"
            "if sys.stdin.buffer.read().split(b'\\0')[1].endswith(b' an'):\n"
            "    Path('preview-started').touch()\n    time.sleep(.6)\n"
            "    Path('preview-finished').touch()\n    sys.stdout.buffer.write(b'answer\\0')\n"
        )
        extra = "BINIT_SUGGESTION_STRATEGIES=completion\nbinit_complete editor suggestions on\n"
        with Session(extra=extra, framework=True) as session:
            session.send(f"binit completions register suggest_demo {python} -c {provider}\n")
            session.pump(.15)
            session.send('suggest_demo an')
            session.wait(lambda: (session.directory / 'preview-started').exists())
            session.send('x')
            self.assertEqual(session.capture()[1], 'suggest_demo anx')
            session.pump(.65)
            self.assertFalse((session.directory / 'preview-finished').exists())

    def test_prompt_worker_has_no_terminal_and_results_go_only_to_binit_names(self):
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        start = f"binit_complete prompt-worker start {manager} /bin/sh -c"
        probe = shlex.quote("if (: > /dev/tty) 2>/dev/null; then printf tty; else printf none; fi")
        with Session() as session:
            # A worker cannot reach the user's terminal, so it cannot write escapes to it or inject keys.
            session.send(f"{start} {probe}; binit_complete prompt-worker wait 500; __binit_r=; "
                         "binit_complete prompt-worker take __binit_r; printf 'TTY:%s\\n' \"$__binit_r\"\n")
            session.wait(lambda: b"\rTTY:" in session.transcript)
            self.assertIn(b"\rTTY:none", session.transcript)
            # A result never lands in a variable the shell interprets, and the refused take frees the slot.
            session.send(f"saved=$PS1; {start} 'printf x'; binit_complete prompt-worker wait 500; "
                         "binit_complete prompt-worker take PS1; s=$?; [[ $PS1 == \"$saved\" ]] && same=1; "
                         f"{start} 'printf y'; t=$?; printf 'NAME:%s:%s:%s\\n' \"$s\" \"$same\" \"$t\"\n")
            session.wait(lambda: b"\rNAME:" in session.transcript)
            self.assertIn(b"\rNAME:2:1:0", session.transcript)

    def test_prompt_worker_cannot_open_a_network_socket(self):
        executable = shlex.quote(sys.executable)
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        program = shlex.quote(
            "import socket\n"
            "try:\n"
            "    sock = socket.socket()\n"
            "except PermissionError:\n"
            "    print('offline', end='')\n"
            "else:\n"
            "    sock.close()\n"
            "    print('online', end='')\n"
        )
        with Session() as session:
            session.send(
                f"binit_complete prompt-worker start {manager} {executable} -c {program} && "
                "binit_complete prompt-worker wait 1000 && "
                "__binit_result= && binit_complete prompt-worker take __binit_result; "
                "status=$?; printf 'WORKER:%s:%s\\n' \"$status\" \"${__binit_result-}\"\n"
            )
            session.wait(lambda: b"\rWORKER:" in session.transcript)
            self.assertIn(b"\rWORKER:0:offline", session.transcript)

    def test_prompt_worker_is_cancelled_by_input_in_both_editing_modes(self):
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        worker = "touch started; (sleep .6; touch late) & wait"
        command = f"binit_complete prompt-worker start {manager} /bin/bash -c {shlex.quote(worker)}"
        for mode in ("emacs", "vi"):
            with self.subTest(mode=mode), Session(extra=command + "\n", mode=mode) as session:
                session.wait(lambda: (session.directory / "started").exists(), seconds=.5)
                session.send("witness")
                self.assertEqual(session.capture()[1], "witness")
                session.pump(.7)
                self.assertFalse((session.directory / "late").exists())

    def test_prompt_worker_wait_is_bounded_and_keeps_a_slow_worker(self):
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        start = f"binit_complete prompt-worker start {manager} /bin/bash -c"
        with Session() as session:
            session.send(f"{start} 'printf fast'; binit_complete prompt-worker wait 500; s=$?; __binit_r=; "
                         "binit_complete prompt-worker take __binit_r; r=$__binit_r; printf 'FAST:%s:%s\\n' \"$s\" \"$r\"\n")
            session.wait(lambda: b"\rFAST:" in session.transcript)
            self.assertIn(b"\rFAST:0:fast", session.transcript)
            # A timed-out wait leaves the worker running for a later prompt.
            session.send(f"{start} 'sleep .4; printf slow'; binit_complete prompt-worker wait 50; printf 'SLOW:%s\\n' $?\n")
            session.wait(lambda: b"\rSLOW:" in session.transcript)
            self.assertIn(b"\rSLOW:1", session.transcript)
            session.pump(.6)
            session.send("__binit_r=; binit_complete prompt-worker take __binit_r; r=$__binit_r; printf 'LATE:%s\\n' \"$r\"\n")
            session.wait(lambda: b"\rLATE:" in session.transcript)
            self.assertIn(b"\rLATE:slow", session.transcript)
            for argument in ("abc", "1001", "", "5x"):
                session.send(f"binit_complete prompt-worker wait '{argument}'; printf 'USAGE:%s\\n' $?\n")
                session.wait(lambda: b"\rUSAGE:" in session.transcript)
                self.assertIn(b"\rUSAGE:2", session.transcript)
                session.transcript.clear()
            # A request cancelled just before the next start, as when a command is typed quickly, still
            # lets that start run once its group has stopped.
            session.send(f"{start} 'sleep .4; printf old'; __binit_r=; binit_complete prompt-worker take __binit_r; "
                         f"{start} 'printf new'; s=$?; binit_complete prompt-worker wait 500; "
                         "binit_complete prompt-worker take __binit_r; printf 'NEXT:%s:%s\\n' \"$s\" \"$__binit_r\"\n")
            session.wait(lambda: b"\rNEXT:" in session.transcript)
            self.assertIn(b"\rNEXT:0:new", session.transcript)
            # The terminal settings a command sees are the same after a wait.
            session.send(f"a=$(stty -g); {start} 'sleep .3'; binit_complete prompt-worker wait 100; "
                         "b=$(stty -g); [[ $a == \"$b\" ]] && printf 'TTY:same\\n' || printf 'TTY:changed\\n'\n")
            session.wait(lambda: b"\rTTY:" in session.transcript)
            self.assertIn(b"\rTTY:same", session.transcript)
        # A key typed during a prompt hook's wait ends it and reaches Readline unchanged, including keys the
        # terminal would otherwise consume while it is still in canonical mode.
        hook = (f"__hook() {{ {start} 'sleep 2'; binit_complete prompt-worker wait 1000; }}\n"
                "history -s 'echo typed-ahead-witness'\n")
        for mode in ("emacs", "vi"):
            for key, shown in ((b"x", "READY> x"), (b"\x12", "(reverse-i-search)")):
                with self.subTest(mode=mode, key=key), Session(extra=hook, mode=mode) as session:
                    settle(session)
                    session.send("PROMPT_COMMAND=__hook\n")
                    session.pump(.3)
                    started = time.monotonic()
                    session.send(key)
                    session.wait(lambda: shown in session.text, seconds=3)
                    self.assertLess(time.monotonic() - started, .6)
                    self.assertNotIn("^R", session.text)
        # Return typed during the wait reaches Readline as Ctrl-M, as it does at an idle prompt.
        distinct = "bind -m emacs '\"\\C-j\": \"ctrl-j\"'; bind -m vi-insert '\"\\C-j\": \"ctrl-j\"'\n"
        for mode in ("emacs", "vi"):
            with self.subTest(mode=mode, key=b"\r"), Session(extra=hook + distinct, mode=mode) as session:
                settle(session)
                session.send("PROMPT_COMMAND=__hook\r")
                session.pump(.3)
                prompts = session.text.count("READY>")
                session.send(b"\r")
                session.wait(lambda: session.text.count("READY>") > prompts, seconds=3)
                self.assertNotIn("ctrl-j", session.text)
        # Typed input ends the wait early.
        with Session() as session:
            session.send(f"{start} 'sleep 2'; s=$EPOCHREALTIME; binit_complete prompt-worker wait 1000; "
                         "e=$EPOCHREALTIME; printf 'WAITED:%s\\n' $(( (${e/./} - ${s/./}) / 1000 ))\nx")
            session.wait(lambda: b"\rWAITED:" in session.transcript)
            waited = int(bytes(session.transcript).split(b"\rWAITED:")[1].split(b"\r")[0])
            self.assertLess(waited, 500)

    def test_prompt_worker_rejects_output_over_its_limit(self):
        executable = shlex.quote(sys.executable)
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        program = shlex.quote("print('x' * 513, end='')")
        with Session(extra=f"binit_complete prompt-worker start {manager} {executable} -c {program}\n") as session:
            session.pump(.3)
            session.send("__binit_result=empty; binit_complete prompt-worker take __binit_result; result=$__binit_result; printf 'WORKER:%s\\n' \"$result\"\n")
            session.wait(lambda: b"\rWORKER:" in session.transcript)
            self.assertIn(b"\rWORKER:empty", session.transcript)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_highlighting_never_executes_input_and_preserves_line(self):
        with Session(extra='binit_complete editor highlighting on\n') as session:
            marker = session.directory / 'highlight-executed'
            line = 'echo $(touch highlight-executed)'
            session.send(line)
            session.wait(lambda: '\x1b[36m' in bytes(session.transcript).decode(errors='replace'))
            self.assertEqual(session.capture()[1], line)
            self.assertFalse(marker.exists())

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_styles_shell_tokens_and_git_arguments(self):
        extra = (
            "BINIT_HIGHLIGHT_EXTENDED=1\n"
            "BINIT_HIGHLIGHT_STYLES='alias=91,function=92,builtin=93,option=94,"
            "git=95,redirection=96,substitution=97,expansion=33;4'\n"
            "alias entry='if true; then'\n"
            "operation() { :; }\n"
            "binit_complete editor highlighting on\n"
        )
        with Session(extra=extra) as session:
            for line, painted in (
                ('entry', b'\x1b[91mentry'),
                ('operation', b'\x1b[92moperation'),
                ('echo', b'\x1b[93mecho'),
                ('git -C . status --short', b'\x1b[95mstatus'),
                ('printf foo > ./missing', b'\x1b[96m>'),
                ('echo "$(echo hi) ${TERM:-none}"', b'\x1b[97m$('),
            ):
                with self.subTest(line=line):
                    session.transcript.clear()
                    session.send(line)
                    session.wait(lambda: painted in session.transcript)
                    self.assertEqual(session.capture()[1], line)
                    session.send(b'\x03')
                    session.pump(.06)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_resolves_external_commands_and_literal_paths_on_idle(self):
        extra = (
            "BINIT_HIGHLIGHT_EXTENDED=1\n"
            "BINIT_HIGHLIGHT_STYLES='external=92,missing=91,path=94,missing-path=95'\n"
            "binit_complete editor highlighting on\n"
        )
        for mode in ('emacs', 'vi'):
            # An argument is underlined when it names a file and stays plain otherwise; only a file
            # read, or a file written into a missing directory, is marked missing.
            for line, painted, plain in (
                    ('ls', b'\x1b[92mls', None),
                    ('binit-no-such-command-781', b'\x1b[91mbinit-no-such-command-781', None),
                    ('echo ./present ./absent present', b'\x1b[94mpresent', b'./absent'),
                    ('cat < ./absent', b'\x1b[95m./absent', None),
                    ('echo x > ./new.txt; echo x > ./absent/new.txt', b'\x1b[95m./absent/new.txt', b'./new.txt'),
                    ('cat pres', b'\x1b[94mpres', None)):
                with self.subTest(line=line, mode=mode), Session(extra=extra, framework=True, mode=mode) as session:
                    (session.directory / 'present').touch()
                    session.send(line)
                    session.wait(lambda: painted in session.transcript)
                    if 'present' in line:
                        self.assertIn(b'\x1b[94m./present', session.transcript)
                    if plain:
                        session.pump(.2)
                        styled = re.compile(rb'\x1b\[(?!0m)[0-9;]*m' + re.escape(plain))
                        self.assertIsNone(styled.search(bytes(session.transcript)))
                    self.assertEqual(session.capture()[1], line)
                    session.send(b'\x03')
                    session.wait(lambda: session.screen.cursor.x == len(PROMPT) and
                                 session.screen.display[session.screen.cursor.y].rstrip() == PROMPT.rstrip())

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_resolves_every_word_of_a_long_line(self):
        extra = "BINIT_HIGHLIGHT_STYLES='path=94'\nbinit_complete editor highlighting on\n"
        line = 'ls ' + ' '.join(f'absent-{index}' for index in range(40)) + ' present'
        with Session(extra=extra, framework=True) as session:
            (session.directory / 'present').touch()
            session.send(line)
            session.wait(lambda: b'\x1b[94mpresent' in session.transcript)
            self.assertEqual(session.capture()[1], line)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_keeps_a_word_color_while_it_is_typed(self):
        # Each key repaints a word with its last resolved color until its own lookup answers, so a
        # missing command stays red as it grows and a word that becomes valid changes color once. The
        # word being typed is not missing while a command begins with it: `sha256su` has the command color.
        extra = (
            "BINIT_HIGHLIGHT_EXTENDED=1\n"
            "BINIT_HIGHLIGHT_STYLES='command=96,external=92,missing=91'\n"
            "binit_complete editor highlighting on\n"
        )
        for mode in ('emacs', 'vi'):
            for typed, first, more, painted in (
                    ('binit-no-such', b'\x1b[91m', '-command-783', b'\x1b[91mbinit-no-such-command-783'),
                    ('sha256su', b'\x1b[96m', 'm', b'\x1b[92msha256sum')):
                with self.subTest(mode=mode, word=typed + more), Session(extra=extra, framework=True, mode=mode) as session:
                    session.send(typed)
                    session.wait(lambda: first + typed.encode() in session.transcript)
                    session.transcript.clear()
                    for key in more:
                        session.send(key)
                        session.pump(.03)
                    session.wait(lambda: painted in session.transcript)
                    if first == b'\x1b[91m':
                        self.assertNotIn(b'\x1b[96m', session.transcript)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_starts_a_different_word_unresolved(self):
        # A word that replaces another at the same place, as after recalling history, must not borrow
        # the old word's color.
        extra = ("BINIT_HIGHLIGHT_EXTENDED=1\nBINIT_HIGHLIGHT_STYLES='external=92,missing=91'\n"
                 "history -s 'ls'\nbinit_complete editor highlighting on\n")
        for mode, recall in (('emacs', b'\x10'), ('vi', b'\x1b[A'), ('emacs', b'\x15ls'), ('vi', b'\x15ls')):
            with self.subTest(mode=mode, recall=recall), Session(extra=extra, framework=True, mode=mode) as session:
                session.send('binit-no-such-cmd')
                session.wait(lambda: b'\x1b[91mbinit-no-such-cmd' in session.transcript)
                session.transcript.clear()
                session.send(recall)
                session.wait(lambda: b'\x1b[92mls' in session.transcript)
                self.assertNotIn(b'\x1b[91ml', session.transcript)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_interrupt_right_after_a_lookup_answer_keeps_the_shell(self):
        # Ctrl-C runs Readline's signal handling inside its key loop; a hook removed there would be called
        # as a null pointer when the loop resumes.
        extra = ("BINIT_HIGHLIGHT_EXTENDED=1\nBINIT_HIGHLIGHT_STYLES='missing=91,missing-path=95'\n"
                 "binit_complete editor highlighting on\n")
        for mode in ('emacs', 'vi'):
            for line, painted in (('binit-no-such-cmd', b'\x1b[91mbinit-no-such-cmd'),
                                  ('cat < ./absent', b'\x1b[95m./absent')):
                with self.subTest(mode=mode, line=line), Session(extra=extra, framework=True, mode=mode) as session:
                    settle(session)
                    session.send(line)
                    session.wait(lambda: painted in session.transcript)
                    session.send(b'\x03')
                    session.pump(.2)
                    session.send("echo still-$((40 + 2))\n")
                    session.wait(lambda: 'still-42' in session.text)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_answers_within_a_few_frames(self):
        # Readline's idle hook runs every 0.1 s; a pending lookup polls faster, so the provisional
        # color of a new word is replaced almost at once.
        extra = ("BINIT_HIGHLIGHT_EXTENDED=1\nBINIT_HIGHLIGHT_STYLES='missing=91'\n"
                 "binit_complete editor highlighting on\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, framework=True, mode=mode) as session:
                settle(session)
                delays = []
                for attempt in range(5):
                    word = f'binit-no-such-{attempt}'
                    session.transcript.clear()
                    started = time.monotonic()
                    session.send(word)
                    # A tight loop: Session.wait checks every 20 ms and keeps reading after a match.
                    while b'\x1b[91m' + word.encode() not in session.transcript and time.monotonic() - started < 2:
                        session.pump(.002)
                    delays.append(time.monotonic() - started)
                    session.send(b'\x03')
                    session.wait(lambda: session.screen.cursor.x == len(PROMPT) and
                                 session.screen.display[session.screen.cursor.y].rstrip() == PROMPT.rstrip())
                self.assertLess(sorted(delays)[2], .06, delays)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_cancels_path_lookup_on_typing(self):
        fixture = textwrap.dedent("""
            from pathlib import Path
            import socket
            connection = socket.socket(fileno=0)
            connection.settimeout(4)
            source = connection.makefile("rb")
            def read_frame():
                hdr = source.read(4)
                if len(hdr) < 4:
                    return None
                size = int.from_bytes(hdr, "little")
                body = source.read(size)
                if len(body) < size:
                    return None
                req_id = int.from_bytes(body[0:4], "little")
                channel = body[4]
                return req_id, channel
            first = read_frame()
            if first:
                Path("lookup-started").touch()
                nxt = read_frame()
                if nxt is None or nxt[1] == 0xff:
                    Path("lookup-cancelled").touch()
        """)
        extra = ('__binit_manager="$PWD/path-worker"\nBINIT_HIGHLIGHT_EXTENDED=1\n'
                 'binit_complete editor highlighting on\n')
        for mode in ('emacs', 'vi'):
            for key, expected in ((b'd', 'echo ./food'), (b'\x03', '')):
                with self.subTest(mode=mode, key=key), Session(extra=extra, mode=mode) as session:
                    worker = session.directory / 'path-worker'
                    worker.write_text(f'#!{sys.executable}\n' + fixture)
                    worker.chmod(0o700)
                    session.send('echo ./foo')
                    session.wait(lambda: (session.directory / 'lookup-started').exists())
                    session.send(key)
                    session.wait(lambda: (session.directory / 'lookup-cancelled').exists())
                    self.assertEqual(session.capture()[1], expected)

    @staticmethod
    def scripted_daemon(session, behaviour):
        """A stand-in editor daemon that logs each highlight request and answers as `behaviour` says."""
        script = textwrap.dedent("""
            import socket, sys, time
            log = open("highlight-requests", "a", buffering=1)
            connection = socket.socket(fileno=0)
            source = connection.makefile("rb")
            behaviour = sys.argv[-1]
            held = None
            def frame():
                header = source.read(4)
                if len(header) < 4:
                    return None
                body = source.read(int.from_bytes(header, "little"))
                cwd = int.from_bytes(body[5:7], "little")
                return int.from_bytes(body[:4], "little"), body[4], body[7 + cwd:]
            def reply(request, channel, status, payload):
                header = len(payload).to_bytes(4, "little") + request.to_bytes(4, "little")
                connection.sendall(header + bytes([channel, status]) + payload)
            while (item := frame()) is not None:
                request, channel, payload = item
                if channel == 0xff:
                    log.write(f"cancel {request}\\n")
                    continue
                if channel != 0:
                    reply(request, channel, 1, b"")
                    continue
                count = payload.count(b"\\0") - 3
                log.write(f"request {request} {time.monotonic()}\\n")
                if behaviour == "stale" and held is None:
                    held = (request, count)
                    continue
                if held is not None:
                    reply(held[0], 0, 0, b"e" * held[1])
                    held = None
                reply(request, 0, 0, b"m" * count)
        """)
        worker = session.directory / 'path-worker'
        worker.write_text(f'#!/bin/sh\nexec {shlex.quote(sys.executable)} -I -c {shlex.quote(script)} {behaviour}\n')
        worker.chmod(0o700)
        return session.directory / 'highlight-requests'

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_sends_one_lookup_for_a_burst_of_typing(self):
        # Keys that arrive together are drawn before any lookup starts, so a pasted word costs one request.
        extra = ('__binit_manager="$PWD/path-worker"\nBINIT_HIGHLIGHT_EXTENDED=1\n'
                 "BINIT_HIGHLIGHT_STYLES='missing=91'\nbinit_complete editor highlighting on\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                requests = self.scripted_daemon(session, 'answer')
                settle(session)
                word = 'binit-burst-' + 'x' * 40
                session.send(word)
                session.wait(lambda: b'\x1b[91m' + word.encode() in session.transcript)
                session.pump(.1)
                sent = [line for line in requests.read_text().splitlines() if line.startswith('request')]
                self.assertLessEqual(len(sent), 2, sent)
                self.assertEqual(session.capture()[1], word)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_ignores_a_reply_for_an_earlier_word(self):
        # The daemon holds its answer for the first word and sends it after the word changed;
        # only the answer for the current word may color the line.
        extra = ('__binit_manager="$PWD/path-worker"\nBINIT_HIGHLIGHT_EXTENDED=1\n'
                 "BINIT_HIGHLIGHT_STYLES='external=92,missing=91'\nbinit_complete editor highlighting on\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                requests = self.scripted_daemon(session, 'stale')
                settle(session)
                session.send('binit-stale')
                session.wait(lambda: requests.exists() and 'request' in requests.read_text())
                session.transcript.clear()
                session.send('-word')
                session.wait(lambda: b'\x1b[91mbinit-stale-word' in session.transcript)
                session.pump(.1)
                self.assertNotIn(b'\x1b[92m', session.transcript)
                self.assertIn('cancel', requests.read_text())
                self.assertEqual(session.capture()[1], 'binit-stale-word')

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_paints_a_reply_without_waiting_for_the_poll_interval(self):
        # The lookup starts while the key is drawn and its reply wakes the editor, so a missing command
        # turns red sooner than Readline's 2 ms fast-poll interval would allow.
        if os.getloadavg()[0] > (os.cpu_count() or 1) / 2:
            self.skipTest('host too busy for a latency check')
        extra = (f"__binit_manager={shlex.quote(str(terminal.BINARY.resolve()))}\nBINIT_HIGHLIGHT_EXTENDED=1\n"
                 "BINIT_HIGHLIGHT_STYLES='missing=91'\nbinit_complete editor highlighting on\n")
        with Session(extra=extra) as session:
            settle(session)
            delays = []
            for attempt in range(15):
                word = f'binit-no-such-{attempt}'.encode()
                started = time.perf_counter()
                session.send(word)
                buffered = b''
                while b'\x1b[91m' + word not in buffered and time.perf_counter() - started < 2:
                    if select.select([session.terminal.fd], [], [], .5)[0]:
                        buffered += os.read(session.terminal.fd, 65536)
                delays.append(time.perf_counter() - started)
                session.stream.feed(session.decoder.decode(buffered))
                session.send(b'\x03')
                session.pump(.05)
            self.assertLess(sorted(delays)[len(delays) // 2], .002, delays)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_matches_brackets_and_preserves_long_lines(self):
        extra = "BINIT_HIGHLIGHT_EXTENDED=1\nBINIT_HIGHLIGHT_STYLES='bracket=7;95'\nbinit_complete editor highlighting on\n"
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode, rows=60, columns=100) as session:
                settle(session)
                line = "echo '" + "x" * 3960 + "]' && [[ -n x ]]"
                session.send(line)
                session.wait(lambda: b'\x1b[7;95m[[' in session.transcript)
                self.assertIn(b'\x1b[7;95m]]', session.transcript)
                self.assertEqual(session.capture()[1], line)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_alias_command_is_left_uncolored(self):
        with Session(extra="alias magic='if true; then'\nbinit_complete editor highlighting on\n") as session:
            session.send('magi')
            session.pump(.2)
            session.transcript.clear()
            session.send('c')
            session.pump(.2)
            self.assertEqual(session.capture()[1], 'magic')
            self.assertNotIn('\x1b[36m', bytes(session.transcript).decode(errors='replace'))

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_extended_highlighting_keeps_literal_paths_after_simple_aliases(self):
        manager = shlex.quote(str(terminal.BINARY.resolve()))
        extra = (f'__binit_manager={manager}\n'
                 "alias ls='eza --color=auto --git'\nalias ll='ls -lah'\n"
                 "alias branch='if true; then'\nalias complex='branch'\n"
                 "BINIT_HIGHLIGHT_EXTENDED=1\nBINIT_HIGHLIGHT_STYLES='alias=93,path=92,option=94'\n"
                 "binit_complete editor highlighting on\n")
        for mode in ('emacs', 'vi'):
            for alias, simple in (('ls', True), ('ll', True), ('complex', False)):
                with self.subTest(mode=mode, alias=alias), Session(extra=extra, mode=mode) as session:
                    (session.directory / 'fixture').touch()
                    session.send(f'{alias} --all ./fixture')
                    session.wait(lambda: b'\x1b[93m' + alias.encode() in session.transcript)
                    if simple:
                        session.wait(lambda: b'\x1b[92m./fixture' in session.transcript)
                        self.assertIn(b'\x1b[94m--all', session.transcript)
                    else:
                        session.pump(.2)
                        self.assertNotIn(b'\x1b[92m./fixture', session.transcript)
                        self.assertNotIn(b'\x1b[94m--all', session.transcript)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_suggestions_continue_after_highlighting_is_disabled(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor highlighting on\nbinit_complete editor suggestions on\nbinit_complete editor highlighting off\n") as session:
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo sample-suggestion')

    def test_history_suggestion_is_visible_and_accepted(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n") as session:
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo sample-suggestion')

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_opt_in_syntax_error_color_keeps_the_unexecuted_line(self):
        extra = 'BINIT_HIGHLIGHT_ERRORS=1\nbinit_complete editor highlighting on\n'
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                session.send('echo x | | cat')
                session.wait(lambda: foreground(session, 9) == 'red')
                self.assertEqual(session.capture()[1], 'echo x | | cat')

    def test_path_suggestion_appears_without_waiting_for_the_idle_timer(self):
        # Without highlighting nothing shortens Readline's 0.1 s idle timeout, so a lookup started from
        # the idle hook showed its suggestion a tenth of a second after the key.
        extra = (f"__binit_manager={shlex.quote(str(terminal.BINARY.resolve()))}\n"
                 "BINIT_SUGGESTION_STRATEGIES=path\nbinit_complete editor suggestions on\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                for name in range(5):
                    (session.directory / f'probe-target-{name}.txt').write_text('x')
                settle(session)
                delays = []
                for name in range(5):
                    session.send(f'cat ./probe-target-{name}')
                    session.pump(.05)
                    started = time.perf_counter()
                    session.send('.')
                    buffered = b''
                    while b'txt' not in buffered and time.perf_counter() - started < 2:
                        if select.select([session.terminal.fd], [], [], .5)[0]:
                            buffered += os.read(session.terminal.fd, 65536)
                    delays.append(time.perf_counter() - started)
                    session.stream.feed(session.decoder.decode(buffered))
                    session.send(b'\x03')
                    session.pump(.05)
                self.assertLess(sorted(delays)[2], .05, delays)

    def test_directory_suggestions_prefer_current_directory_then_fall_back(self):
        extra = ("HISTCONTROL=ignorespace; BINIT_HISTORY_CONTEXT=1; "
                 "BINIT_SUGGESTION_STRATEGIES=directory,history\n"
                 "binit_complete editor history on\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                (session.directory / 'seed').write_text(
                    "history -c; binit_complete history record 0 \"$PWD\"\n"
                    "history -s 'echo scoped-local'; binit_complete history record 0 /\n"
                    "history -s 'echo scoped-remote'; binit_complete history record 0 /\n")
                session.send(" source ./seed; printf 'seeded\\n'\n")
                session.wait(lambda: '\nseeded' in session.text)
                session.send('echo scoped')
                session.wait(lambda: 'echo scoped-local' in session.text)
                session.send(b'\x06')
                self.assertEqual(session.capture()[1], 'echo scoped-local')
                session.send(b'\x15echo scoped-rem')
                session.wait(lambda: 'echo scoped-remote' in session.text)

    def test_history_suggestion_can_be_disabled(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\nbinit_complete editor suggestions off\n") as session:
            session.send('echo sam')
            session.pump(.2)
            self.assertNotIn('echo sample-suggestion', session.text)
            self.assertEqual(session.capture()[1], 'echo sam')

    def test_changing_to_an_unmatched_prefix_clears_the_suggestion(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n") as session:
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send('z')
            session.wait(lambda: 'echo samz' in session.text)
            self.assertNotIn('sample-suggestion', session.text)
            self.assertEqual(session.capture()[1], 'echo samz')

    def test_control_characters_in_history_are_not_rendered(self):
        with Session(extra="history -s $'echo sam\\033[31mple'\nbinit_complete editor suggestions on\n") as session:
            session.send('echo sam')
            session.pump(.2)
            self.assertNotIn('\x1b[31m', bytes(session.transcript).decode(errors='replace'))
            self.assertEqual(session.capture()[1], 'echo sam')

    def test_moving_cursor_hides_the_suggestion(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n") as session:
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send(b'\x02')
            session.wait(lambda: 'sample-suggestion' not in session.text)
            self.assertEqual(session.capture(), (7, 'echo sam'))

    def test_unicode_history_suggestion_preserves_input(self):
        with Session(extra="history -s 'echo caffè'\nbinit_complete editor suggestions on\n") as session:
            session.send('echo caf')
            session.wait(lambda: 'echo caffè' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo caffè')

    def test_read_e_does_not_display_shell_history(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n") as session:
            session.send("read -e -p 'SECRET> ' reply\n")
            session.wait(lambda: 'SECRET> ' in session.text)
            session.send('echo sam')
            session.pump(.2)
            self.assertNotIn('sample-suggestion', session.text)
            session.send(b'\x06\n')
            session.wait(lambda: 'READY> ' in session.text.split('SECRET>')[-1])
            session.send("printf 'READ_RESULT:%s\\n' \"$reply\"\n")
            session.wait(lambda: 'READ_RESULT:echo sam' in session.text)
            self.assertNotIn('READ_RESULT:echo sample-suggestion', session.text)

    def test_colored_prompt_shows_unicode_suggestion(self):
        with Session(extra="history -s 'echo café-suggestion'\nbinit_complete editor suggestions on\n") as session:
            session.send("PS1=$'\\[\\e[31m\\]READY\\[\\e[0m\\]> '\n")
            session.pump(.2)
            session.send('echo café')
            session.wait(lambda: 'echo café-suggestion' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo café-suggestion')

    def test_foreign_hook_chaining_old_callback_does_not_recurse(self):
        fixture = MODULE.parent / 'binit_redisplay_test.so'
        if not fixture.is_file():
            self.skipTest('native redisplay fixture not built')
        extra = (f"enable -f '{fixture}' binit_redisplay_test\n"
                 "history -s 'echo sample-suggestion'\n"
                 "binit_complete editor suggestions on\n"
                 "binit_redisplay_test on\n"
                 "binit_complete editor suggestions off\n"
                 "binit_complete editor suggestions on\n")
        with Session(extra=extra) as session:
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo sample-suggestion')

    def test_idle_poll_waits_until_input_is_empty(self):
        extra = ("__binit_dispatch_pending=0\n"
                 "__binit_event_dispatch() { : > .poll-marker; __binit_dispatch_pending=0; __binit_event_changed=1; }\n"
                 "bind -x '\"\\C-x\\C-p\": __binit_dispatch_pending=1'\n"
                 "binit_complete poll\n")
        with Session(extra=extra) as session:
            marker = session.directory / '.poll-marker'
            session.send(b'echo holding\x18\x10')
            session.pump(.4)
            self.assertFalse(marker.exists())
            session.send(b'\x15')
            session.wait(marker.exists)

    def test_idle_poll_does_not_run_during_read_e(self):
        extra = ("__binit_dispatch_pending=0\n"
                 "__binit_event_dispatch() { : > .poll-marker; __binit_dispatch_pending=0; __binit_event_changed=1; }\n"
                 "binit_complete poll\n")
        with Session(extra=extra) as session:
            marker = session.directory / '.poll-marker'
            session.send("__binit_dispatch_pending=1; read -e -p 'POLL_READ> ' reply\n")
            session.wait(lambda: 'POLL_READ> ' in session.text)
            session.pump(.4)
            self.assertFalse(marker.exists())
            session.send('done\n')
            session.wait(marker.exists)

    def test_idle_poll_chains_the_previous_event_hook(self):
        fixture = MODULE.parent / 'binit_redisplay_test.so'
        if not fixture.is_file():
            self.skipTest('native redisplay fixture not built')
        extra = f"enable -f '{fixture}' binit_redisplay_test\nbinit_redisplay_test event\nbinit_complete poll\n"
        with Session(extra=extra) as session:
            session.pump(.4)
            session.send('binit_redisplay_test count\n')
            session.wait(lambda: bool(re.search(r'EVENT_COUNT:[1-9][0-9]*', session.text)))

    def test_poll_off_from_key_binding_stops_poll_only_dispatch(self):
        fixture = MODULE.parent / 'binit_redisplay_test.so'
        if not fixture.is_file():
            self.skipTest('native redisplay fixture not built')
        extra = (f"enable -f {shlex.quote(str(fixture))} binit_redisplay_test\n"
                 "__binit_dispatch_pending=0\n"
                 "__binit_event_dispatch() { : > .poll-marker; __binit_dispatch_pending=0; __binit_event_changed=0; }\n"
                 "__stop_poll() { binit_complete poll-off; __binit_dispatch_pending=1; : > .poll-off; }\n"
                 "bind -x '\"\\C-x\\C-p\": __stop_poll'\n"
                 "binit_complete poll\n")
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                marker = session.directory / '.poll-marker'
                session.send(b'\x18\x10')
                session.wait((session.directory / '.poll-off').exists)
                session.pump(.4)
                self.assertFalse(marker.exists())
                start = len(session.transcript)
                session.send(b'\x03')
                session.wait(lambda: b'READY> ' in session.transcript[start:])
                session.send('binit_redisplay_test event-status\n')
                session.wait(lambda: b'\rEVENT_HOOK:unset' in session.transcript)
                session.send('binit_complete poll\n')
                session.wait(marker.exists)

    def test_contextual_history_toggles_beneath_a_foreign_pre_input_hook(self):
        fixture = MODULE.parent / 'binit_redisplay_test.so'
        if not fixture.is_file():
            self.skipTest('native redisplay fixture not built')
        extra = (f"enable -f {shlex.quote(str(fixture))} binit_redisplay_test\n"
                 "BINIT_HISTORY_CONTEXT=1\nBINIT_SUGGESTION_STRATEGIES=history\n"
                 "binit_complete editor history on\n"
                 "__replace_poll() { binit_complete poll-off; binit_redisplay_test pre-input; }\n"
                 "bind -x '\"\\C-x\\C-p\": __replace_poll'\n"
                 "binit_complete poll\n")
        with Session(extra=extra) as session:
            session.send(b'\x18\x10\n')
            session.send('binit_complete editor history off\nbinit_complete editor history on\n')
            session.send('binit_redisplay_test pre-input-count\n')
            session.wait(lambda: b'\rPRE_INPUT_COUNT:3\r\n' in session.transcript)

    def test_idle_poll_is_rate_limited(self):
        extra = ("__binit_dispatch_pending=1\n"
                 "__binit_event_dispatch() { printf x >> .poll-count; __binit_event_changed=0; }\n"
                 "binit_complete poll\n")
        with Session(extra=extra) as session:
            session.pump(1.1)
            calls = (session.directory / '.poll-count').read_text()
            self.assertGreaterEqual(len(calls), 1)
            self.assertLessEqual(len(calls), 5)

    def test_idle_poll_waits_for_secondary_prompt_to_finish(self):
        extra = ("__binit_dispatch_pending=0\n"
                 "__binit_event_dispatch() { : > .poll-marker; __binit_dispatch_pending=0; __binit_event_changed=1; }\n"
                 "bind -x '\"\\C-x\\C-p\": __binit_dispatch_pending=1'\n"
                 "binit_complete poll\n")
        with Session(extra=extra) as session:
            marker = session.directory / '.poll-marker'
            session.send('if true; then\n')
            session.pump(.3)
            session.send(b'\x18\x10')
            session.pump(.4)
            self.assertFalse(marker.exists())
            session.send(':\nfi\n')
            session.wait(marker.exists)

    def test_wait_hook_avoids_secondary_prompt(self):
        extra = ("__binit_wait_pending=0\n"
                 "__binit_wait_dispatch() { : > .wait-marker; __binit_wait_pending=0; }\n"
                 "bind -x '\"\\C-x\\C-p\": __binit_wait_pending=1'\n"
                 "binit_complete wait\n")
        with Session(extra=extra) as session:
            marker = session.directory / '.wait-marker'
            session.send('if true; then\n')
            session.pump(.3)
            session.send(b'\x18\x10')
            session.send(':\n')
            session.pump(.4)
            self.assertFalse(marker.exists())
            session.send('fi\n')
            session.wait(marker.exists)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_colored_prompt_highlights_unicode_input(self):
        with Session(extra='binit_complete editor highlighting on\n') as session:
            session.send("PS1=$'\\[\\e[31m\\]READY\\[\\e[0m\\]> '\n")
            session.pump(.2)
            session.transcript.clear()
            session.send('echo café')
            session.wait(lambda: '36mecho' in bytes(session.transcript).decode(errors='replace'))
            self.assertEqual(session.capture()[1], 'echo café')

    def test_wrapped_input_keeps_a_truncated_suggestion_and_accepts_the_full_text(self):
        entry = 'echo ' + 'x' * 30 + '-suggestion-' + 'y' * 60
        with Session(extra=f"history -s '{entry}'\nbinit_complete editor suggestions on\n", columns=40) as session:
            settle(session)
            session.send('echo ' + 'x' * 30)
            session.wait(lambda: '-suggestion-' in session.text)
            row = session.screen.display[session.screen.cursor.y]
            self.assertEqual(row[session.screen.cursor.x:].rstrip(), entry[35:35 + 36] + '…')
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], entry)

    def test_cursor_and_suggestion_stay_right_across_the_right_margin(self):
        entry = 'abcdefghij' * 8
        with Session(extra=f"history -s '{entry}'\nbinit_complete editor suggestions on\n", columns=40) as session:
            settle(session)
            start = prompt_row(session)
            sent = 0
            for length in range(30, 37):
                session.send(entry[sent:length])
                sent = length
                position = len(PROMPT) + length
                row, column = divmod(position, 40)
                suffix, available = entry[length:], 40 - column - 1
                ghost = '' if available < 1 else suffix if len(suffix) <= available else suffix[:available - 1] + '…'
                session.wait(lambda: (session.screen.cursor.y, session.screen.cursor.x) == (start + row, column) and
                             session.screen.display[start + row][column:].rstrip() == ghost)
                self.assertEqual(typed(session), entry[:length])

    def test_suggestion_keys_keep_their_action_when_the_margin_hides_the_ghost(self):
        prefix = 'echo ' + 'x' * 27
        extra = f"history -s '{prefix} hidden'\nbinit_complete editor suggestions on\n"
        for mode in ('emacs', 'vi'):
            for key in (b'\x1b[C', b'\x1b[F'):
                with self.subTest(mode=mode, key=key), Session(extra=extra, mode=mode, columns=40) as session:
                    settle(session)
                    session.send(prefix)
                    session.wait(lambda: typed(session) == prefix)
                    self.assertEqual(session.screen.display[session.screen.cursor.y][39:], ' ')
                    session.send(key)
                    self.assertEqual(session.capture(), (len(prefix), prefix))

    def test_suggestion_keys_keep_their_action_when_the_input_exceeds_the_screen(self):
        prefix = 'echo ' + 'x' * 100
        extra = f"history -s '{prefix} hidden'\nbinit_complete editor suggestions on\n"
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode, rows=3, columns=40) as session:
                settle(session)
                session.send(prefix)
                session.pump(.2)
                self.assertNotIn('hidden', session.text)
                session.send(b'\x1b[C')
                self.assertEqual(session.capture(), (len(prefix), prefix))

    def test_repeated_term_assignment_keeps_suggestions_visible(self):
        extra = "history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n"
        with Session(extra=extra) as session:
            settle(session)
            for attempt in range(2):
                with self.subTest(attempt=attempt):
                    session.send('TERM=xterm-256color\n')
                    session.pump(.2)
                    session.send('echo sam')
                    session.wait(lambda: 'echo sample-suggestion' in session.screen.display[prompt_row(session)])
                    session.send(b'\x03')
                    session.pump(.2)

    def test_multiline_prompt_shows_the_suggestion(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n") as session:
            settle(session)
            session.send("PS1=$'top line\\nREADY> '\n")
            session.pump(.2)
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo sample-suggestion')

    def test_marked_title_in_prompt_shows_the_suggestion(self):
        with Session(extra="history -s 'echo sample-suggestion'\nbinit_complete editor suggestions on\n") as session:
            settle(session)
            session.send("PS1='\\[\\e]0;t\\a\\]READY> '\n")
            session.pump(.2)
            session.send('echo sam')
            session.wait(lambda: 'echo sample-suggestion' in session.text)
            session.send(b'\x06')
            self.assertEqual(session.capture()[1], 'echo sample-suggestion')

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_wrapped_input_is_colored_on_every_row(self):
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra='binit_complete editor highlighting on\n', mode=mode, columns=40) as session:
                settle(session)
                start = prompt_row(session)
                session.send(WRAPPED)
                session.wait(lambda: foreground(session, WRAPPED.index('cat')) != 'default')
                command = foreground(session, 0)
                self.assertNotEqual(command, 'default')
                self.assertEqual(foreground(session, WRAPPED.index('ls')), command)
                self.assertEqual(foreground(session, WRAPPED.index('cat')), command)
                self.assertEqual(typed(session), WRAPPED)
                self.assertEqual((session.screen.cursor.y, session.screen.cursor.x), (start + 1, 13))
                # The repaint is one run the terminal wraps itself; cursor moves between rows would
                # end the terminal's soft wrap and copying the command would insert a line break.
                plain = re.sub(r'\x1b\[[0-9;]*m', '', bytes(session.transcript).decode(errors='replace'))
                self.assertTrue(plain[plain.rindex('echo '):].startswith(WRAPPED), plain[-200:])

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_pasted_lines_are_colored_where_readline_draws_them(self):
        # Readline starts a row at each newline and pads a tab with spaces to the next multiple of eight,
        # continuing on the next row when the tab crosses the margin.
        full = 'echo ' + 'c' * 34 + ';'
        cases = (
            (40, '\n'.join(('echo one', '\tls | cat', full, 'echo four')),
             ['READY> echo one', '        ls | cat', full, '', 'echo four'],
             [(0, 7), (1, 8), (1, 13), (2, 0), (4, 0)], (4, 9)),
            (42, 'true\n' + full + '\tls',
             ['READY> true', full, '      ls'], [(0, 7), (1, 0), (2, 6)], (2, 8)),
        )
        for mode in ('emacs', 'vi'):
            for columns, pasted, rows, commands, cursor in cases:
                with self.subTest(mode=mode, columns=columns), Session(
                        extra='binit_complete editor highlighting on\n', mode=mode, columns=columns) as session:
                    settle(session)
                    start = prompt_row(session)
                    session.send(b'\x1b[200~' + pasted.encode() + b'\x1b[201~')
                    row, column = commands[-1]
                    session.wait(lambda: session.screen.buffer[start + row][column].fg != 'default')
                    color = session.screen.buffer[start][7].fg
                    self.assertNotEqual(color, 'default')
                    for row, column in commands:
                        self.assertEqual(session.screen.buffer[start + row][column].fg, color, (row, column))
                    shown = [line.rstrip() for line in session.screen.display[start:start + len(rows)]]
                    self.assertEqual(shown, rows)
                    self.assertEqual((session.screen.cursor.y - start, session.screen.cursor.x), cursor)
                    self.assertEqual(session.capture()[1], pasted)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_multiline_prompt_is_highlighted(self):
        with Session(extra='binit_complete editor highlighting on\n') as session:
            settle(session)
            session.send("PS1=$'top line\\nREADY> '\n")
            session.pump(.2)
            session.send('echo $(true)')
            session.wait(lambda: foreground(session, 0) != 'default')
            self.assertEqual(typed(session), 'echo $(true)')

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_mode_string_in_prompt_keeps_colors_aligned(self):
        for mode, label in (('vi', '(ins)'), ('emacs', '@')):
            with self.subTest(mode=mode), Session(extra="bind 'set show-mode-in-prompt on'\nbinit_complete editor highlighting on\n",
                                                  mode=mode, columns=40) as session:
                settle(session)
                cells = len(label + PROMPT)
                session.send(WRAPPED)
                session.wait(lambda: foreground(session, WRAPPED.index('cat'), cells) != 'default')
                command = foreground(session, 0, cells)
                self.assertNotEqual(command, 'default')
                self.assertEqual(foreground(session, WRAPPED.index('ls'), cells), command)
                self.assertEqual(foreground(session, WRAPPED.index('cat'), cells), command)
                self.assertEqual(typed(session), WRAPPED)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_input_taller_than_the_screen_is_plain(self):
        with Session(extra='binit_complete editor highlighting on\n', rows=6, columns=40) as session:
            settle(session)
            session.send('echo hi ')
            session.wait(lambda: foreground(session, 0) != 'default')
            line = 'echo hi ' + 'a' * 192
            session.send(line[8:])
            session.pump(.4)
            colors = {cell.fg for row in session.screen.buffer.values() for cell in row.values()}
            self.assertEqual(colors, {'default'})
            self.assertEqual(session.capture()[1], line)

SUGGEST = "history -s 'echo sample-suggestion'\n"
GHOST = 'sample-suggestion'


def input_row(session):
    return next(row for row in session.screen.display if row.startswith(PROMPT + 'echo sam'))


class SuggestionLifecycleTests(unittest.TestCase):
    CONFIGS = (('suggestions', 'binit_complete editor suggestions on\n'),
               ('history', 'binit_complete editor history on\n'))

    def test_enter_erases_the_ghost(self):
        for mode in ('vi', 'emacs'):
            for name, setup in self.CONFIGS:
                with self.subTest(mode=mode, config=name), Session(extra=SUGGEST + setup, mode=mode) as session:
                    session.send('echo sam')
                    session.wait(lambda: GHOST in session.text)
                    session.send(b'\r')
                    session.pump(.3)
                    self.assertNotIn(GHOST, session.text)
                    self.assertEqual(session.screen.display[session.screen.cursor.y].rstrip(), PROMPT.rstrip())

    def test_enter_erases_the_ghost_on_a_blank_wrap_row(self):
        entry = ': ' + 'x' * 31 + '-suggestion-tail'
        for mode in ('vi', 'emacs'):
            for name, setup in self.CONFIGS:
                with self.subTest(mode=mode, config=name), Session(
                        extra=f"history -s '{entry}'\n" + setup, mode=mode, columns=40) as session:
                    settle(session)
                    session.send(': ' + 'x' * 31)
                    session.wait(lambda: '-suggestion-' in session.text)
                    session.send(b'\r')
                    session.pump(.3)
                    # The next prompt may overwrite the first cells of a leftover; the tail still shows.
                    self.assertNotIn('tail', session.text)

    def test_ctrl_j_erases_the_ghost(self):
        with Session(extra=SUGGEST + 'binit_complete editor suggestions on\n') as session:
            session.send('echo sam')
            session.wait(lambda: GHOST in session.text)
            session.send(b'\n')
            session.pump(.3)
            self.assertNotIn(GHOST, session.text)

    def test_interrupt_leaves_only_the_caret_echo(self):
        for mode in ('vi', 'emacs'):
            for name, setup in self.CONFIGS:
                with self.subTest(mode=mode, config=name), Session(extra=SUGGEST + setup, mode=mode) as session:
                    session.send('echo sam')
                    session.wait(lambda: GHOST in session.text)
                    session.send(b'\x03')
                    session.pump(.3)
                    self.assertEqual(input_row(session).rstrip(), PROMPT + 'echo sam^C')
                    self.assertNotIn(GHOST, session.text)
                    self.assertNotIn('history', session.text)

    def test_interrupt_in_the_middle_keeps_the_text_after_the_cursor(self):
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=SUGGEST + 'binit_complete editor history live\n', mode=mode) as session:
                session.send('echo sample')
                session.wait(lambda: 'history' in session.text)
                session.send(b'\x1b[D' * 3)
                session.pump(.2)
                session.send(b'\x03')
                session.pump(.3)
                self.assertEqual(input_row(session).rstrip(), PROMPT + 'echo sam^Ce')
                self.assertNotIn('history', session.text)
                self.assertNotIn(GHOST, session.text)


class AcceptKeyTests(unittest.TestCase):
    KEYS = (b'\x06', b'\x1b[C', b'\x1bOC', b'\x1b[F', b'\x1bOF')

    def test_every_accept_key_inserts_the_suggestion(self):
        for mode in ('vi', 'emacs'):
            keys = self.KEYS + ((b'\x05',) if mode == 'emacs' else ())
            for key in keys:
                with self.subTest(mode=mode, key=key), Session(extra=SUGGEST + 'binit_complete editor suggestions on\n', mode=mode) as session:
                    session.send('echo sam')
                    session.wait(lambda: GHOST in session.text)
                    session.send(key)
                    self.assertEqual(session.capture()[1], 'echo sample-suggestion')

    def test_keys_keep_their_meaning_without_a_suggestion(self):
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=SUGGEST + 'binit_complete editor suggestions on\n', mode=mode) as session:
                session.send('abc\x1b[D\x1b[D\x1b[C')
                self.assertEqual(session.capture(), (2, 'abc'))
        with Session(extra=SUGGEST + 'binit_complete editor suggestions on\n', mode='vi') as session:
            session.send(b'abc\x06')
            self.assertEqual(session.capture(), (4, 'abc\x06'))

    def test_disable_restores_every_binding(self):
        extra = (SUGGEST + "binit_complete editor suggestions on\nbinit_complete editor suggestions off\n"
                 "bind -m vi-insert -p > .binds-vi\nbind -m emacs-standard -p > .binds-emacs\n")
        with Session(extra=extra) as session:
            session.pump(.3)
            vi = (session.directory / '.binds-vi').read_text()
            emacs = (session.directory / '.binds-emacs').read_text()
        self.assertIn('"\\C-f": self-insert', vi)
        self.assertIn('"\\C-f": forward-char', emacs)
        self.assertIn('"\\e[C": forward-char', emacs)
        self.assertIn('"\\C-e": end-of-line', emacs)
        for text in (vi, emacs):
            self.assertIn('"\\e[C": forward-char', text)
            self.assertRegex(text, r'"\\e\[F": end-of-line')

    def test_history_owned_suggestions_restore_bindings_on_disable(self):
        extra = (SUGGEST + "binit_complete editor history on\nbinit_complete editor history off\n"
                 "bind -m vi-insert -p > .binds-vi\n")
        with Session(extra=extra) as session:
            session.pump(.3)
            self.assertIn('"\\C-f": self-insert', (session.directory / '.binds-vi').read_text())
            session.send('echo sam')
            session.pump(.2)
            self.assertNotIn(GHOST, session.text)

    def test_unload_restores_bindings(self):
        extra = (SUGGEST + "binit_complete editor suggestions on\nenable -d binit_complete\n"
                 "bind -m vi-insert -p > .binds-vi\n")
        with Session(extra=extra) as session:
            session.pump(.3)
            self.assertIn('"\\C-f": self-insert', (session.directory / '.binds-vi').read_text())

    def test_user_binding_made_before_enable_is_kept(self):
        extra = (SUGGEST + "bind '\"\\e[C\": backward-char'\nbinit_complete editor suggestions on\n")
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                session.send('echo sam')
                session.wait(lambda: GHOST in session.text)
                session.send(b'\x1b[C')
                self.assertEqual(session.capture(), (7, 'echo sam'))
                session.send(b'\x15binit_complete editor suggestions off\n')
                session.wait(lambda: session.text.count(PROMPT) >= 2)
                session.send(b'abc\x1b[C')
                self.assertEqual(session.capture(), (2, 'abc'))

    def test_user_binding_made_after_enable_is_kept(self):
        extra = (SUGGEST + "binit_complete editor suggestions on\nbind '\"\\e[C\": backward-char'\n"
                 "binit_complete editor suggestions off\n")
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode) as session:
                session.send(b'abc\x1b[C')
                self.assertEqual(session.capture(), (2, 'abc'))

    def resize(self, session, rows, columns):
        session.screen.resize(rows, columns)
        fcntl.ioctl(session.terminal.fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, columns, 0, 0))
        os.kill(session.terminal.pid, signal.SIGWINCH)
        session.pump(.3)

    def test_resizing_keeps_a_single_prompt(self):
        extra = SUGGEST + "binit_complete editor suggestions on\n"
        for line in ('', 'echo sam'):
            with self.subTest(line=line), Session(extra=extra) as session:
                settle(session)
                session.send(line)
                session.wait(lambda: typed(session) == line)
                for columns in (60, 70):
                    self.resize(session, 24, columns)
                    row = session.screen.display[prompt_row(session)]
                    self.assertEqual(row.count(PROMPT), 1, row)
                    self.assertEqual(typed(session), line)

    def test_resize_with_a_cleared_signal_state_returns_to_the_prompt_start(self):
        self.check_resize_replay('resize-clobbered')

    def test_ordinary_redisplay_with_a_pending_resize_keeps_the_prompt(self):
        self.check_resize_replay('resize-pending')

    def check_resize_replay(self, command):
        fixture = MODULE.parent / 'binit_redisplay_test.so'
        if not fixture.is_file():
            self.skipTest('native redisplay fixture not built')
        extra = SUGGEST + f"binit_complete editor suggestions on\nenable -f '{fixture}' binit_redisplay_test\n"
        with Session(extra=extra) as session:
            settle(session)
            session.screen.resize(24, 60)
            session.send(f'binit_redisplay_test {command}\n')
            session.wait(lambda: session.screen.title == 'resize replay complete')
            row = session.screen.display[session.screen.cursor.y]
            self.assertEqual(row.rstrip(), PROMPT.rstrip(), row)
            self.assertEqual(session.screen.cursor.x, len(PROMPT))

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_term_assignment_keeps_wrapped_input_aligned(self):
        extra = 'binit_complete editor highlighting on\nbinit_complete editor suggestions on\n'
        with Session(extra=extra, columns=40) as session:
            settle(session)
            session.send('TERM=xterm-256color\n')
            session.pump(.3)
            start = prompt_row(session)
            session.send(WRAPPED)
            session.wait(lambda: typed(session) == WRAPPED)
            session.send(b'\x01X')
            session.pump(.3)
            rows = session.screen.display
            self.assertEqual(rows[start], (PROMPT + 'X' + WRAPPED)[:40])
            self.assertEqual(rows[start + 1].rstrip(), (PROMPT + 'X' + WRAPPED)[40:])
            self.assertEqual(session.capture(), (1, 'X' + WRAPPED))

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_horizontal_scroll_mode_leaves_long_lines_to_readline(self):
        extra = "bind 'set horizontal-scroll-mode on'\nbinit_complete editor highlighting on\n"
        with Session(extra=extra, columns=40) as session:
            settle(session)
            start = prompt_row(session)
            session.send(WRAPPED)
            session.pump(.3)
            session.send(b'\x01')
            session.pump(.3)
            rows = session.screen.display
            self.assertEqual(rows[start + 1].strip(), '')
            self.assertEqual(session.screen.cursor.y, start)
            self.assertEqual(session.capture(), (0, WRAPPED))

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_edited_history_line_keeps_its_mark_and_alignment(self):
        extra = "bind 'set mark-modified-lines on'\nhistory -s 'echo ab'\nbinit_complete editor highlighting on\n"
        with Session(extra=extra) as session:
            session.send(b'\x1b[A')
            session.wait(lambda: 'echo ab' in session.text)
            session.send('cdefg')
            session.wait(lambda: 'abcdefg' in session.text)
            session.pump(.2)
            row = session.screen.display[session.screen.cursor.y]
            self.assertEqual(row.rstrip(), '*READY> echo abcdefg')
            self.assertEqual(session.screen.cursor.x, len('*READY> echo abcdefg'))


KEYS_ON = 'binit_complete editor keys on\n'
CTRL_BACKSPACE, CTRL_DELETE, ALT_BACKSPACE = b'\x08', b'\x1b[3;5~', b'\x1b\x7f'


def status(session, command='binit_complete editor status'):
    """Runs the status command and waits for a sentinel printed after its last line."""
    session.send(b'\x15' + command.encode() + b'; echo STATUS-$((1))-DONE\n')
    session.wait(lambda: 'STATUS-1-DONE' in session.text)
    return session.text


def edited(session, line, left, *keys):
    """Types line, moves the cursor left `left` characters, sends each key and returns (point, line)."""
    session.send(line.encode() + b'\x1b[D' * left)
    session.pump(.1)
    for key in keys:
        session.send(key)
        session.pump(.05)
    return session.capture()


class WordKeyTests(unittest.TestCase):
    # (line, characters left of the end, key, point, result); words are Readline's letters and digits.
    CASES = (
        ('echo one two three', 0, CTRL_BACKSPACE, 13, 'echo one two '),
        ('echo one two three', 3, CTRL_BACKSPACE, 13, 'echo one two ree'),
        ('echo one two three', 6, CTRL_BACKSPACE, 9, 'echo one  three'),
        ('git commit -m fix-bug_x', 0, CTRL_BACKSPACE, 22, 'git commit -m fix-bug_'),
        ('cd /usr/local/share/', 0, CTRL_BACKSPACE, 14, 'cd /usr/local/'),
        ('echo caffè 雪', 0, CTRL_BACKSPACE, 11, 'echo caffè '),
        ('echo one two three', 9, CTRL_DELETE, 9, 'echo one  three'),
        ('echo one two three', 7, CTRL_DELETE, 11, 'echo one tw three'),
        ('echo one two three', 0, b'\x7f', 17, 'echo one two thre'),
    )

    def test_word_boundaries_in_both_modes(self):
        for mode in ('vi', 'emacs'):
            for line, left, key, point, result in self.CASES:
                with self.subTest(mode=mode, line=line, left=left, key=key), \
                        Session(extra=KEYS_ON, mode=mode) as session:
                    self.assertEqual(edited(session, line, left, key), (point, result))

    def test_ctrl_backspace_matches_alt_backspace_and_undoes_in_one_step(self):
        with Session(extra=KEYS_ON) as session:
            expected = edited(session, 'echo caffè 雪 x-y', 2, ALT_BACKSPACE)
        with Session(extra=KEYS_ON) as session:
            self.assertEqual(edited(session, 'echo caffè 雪 x-y', 2, CTRL_BACKSPACE), expected)
            session.send(b'\x1f')
            self.assertEqual(session.capture()[1], 'echo caffè 雪 x-y')
            session.send(b'\x05\x19')
            self.assertEqual(session.capture()[1], 'echo caffè 雪 x-yx')

    def test_home_end_and_delete_keep_readline_meaning_with_every_feature(self):
        extra = SUGGEST + KEYS_ON + 'binit_complete editor history on\n'
        for mode in ('vi', 'emacs'):
            for home in (b'\x1b[H', b'\x1bOH'):
                with self.subTest(mode=mode, home=home), Session(extra=extra, mode=mode) as session:
                    self.assertEqual(edited(session, 'echo one two', 4, home), (0, 'echo one two'))
                    session.send(b'\x1b[3~')
                    self.assertEqual(session.capture(), (0, 'cho one two'))
                    session.send(b'\x1b[F')
                    self.assertEqual(session.capture(), (11, 'cho one two'))

    def test_vi_command_mode_keeps_home_end_and_ctrl_delete(self):
        with Session(extra=KEYS_ON, mode='vi') as session:
            session.send(b'echo one two\x1b')
            session.pump(.1)
            session.send(b'\x1b[Hi')
            self.assertEqual(session.capture(), (0, 'echo one two'))
            session.send(b'\x1b')
            session.pump(.1)
            session.send(b'\x1b[3;5~i')
            self.assertEqual(session.capture(), (0, ' one two'))
            session.send(b'\x1b')
            session.pump(.1)
            session.send(b'\x1b[FA')
            self.assertEqual(session.capture(), (8, ' one two'))

    def test_wrapped_line_and_first_input_after_interrupt(self):
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=KEYS_ON, mode=mode, columns=40) as session:
                settle(session)
                session.send(WRAPPED + ' tail')
                session.pump(.15)
                session.send(CTRL_BACKSPACE)
                session.pump(.15)
                self.assertEqual(typed(session), WRAPPED + ' ')
                self.assertEqual(session.capture(), (len(WRAPPED) + 1, WRAPPED + ' '))
                session.send(b'\x1b[H')
                session.pump(.15)
                self.assertEqual((session.screen.cursor.y, session.screen.cursor.x), (prompt_row(session), len(PROMPT)))
                session.send(b'\x03')
                session.pump(.2)
                session.send(CTRL_BACKSPACE + b'echo ok one' + CTRL_BACKSPACE)
                self.assertEqual(session.capture(), (8, 'echo ok '))

    def test_unknown_or_ctrl_h_erase_key_is_left_alone(self):
        # Readline repairs the erase key in the active keymap at each prompt, so the other keymap shows the guard.
        dump = "bind -m vi-insert -p > .binds-vi\n"
        for name, setup in (('ctrl-h erase', "stty erase '^H'\n" + KEYS_ON),
                            ('unreadable terminal', "stty erase '^H'\nbinit_complete editor keys on </dev/null\n"),
                            ('stdin redirected, erase DEL', "binit_complete editor keys on </dev/null\n")):
            with self.subTest(case=name), Session(extra=setup + dump) as session:
                session.pump(.3)
                self.assertIn('"\\C-h": backward-delete-char', (session.directory / '.binds-vi').read_text())
                self.assertEqual(edited(session, 'echo one two', 0, CTRL_BACKSPACE), (11, 'echo one tw'))
                self.assertNotIn('Ctrl-Backspace', status(session))

    def test_erase_key_set_after_enable_takes_effect_at_the_next_prompt(self):
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=KEYS_ON, mode=mode) as session:
                session.send(b"stty erase '^H'\n")
                session.wait(lambda: session.text.count(PROMPT) >= 2)
                self.assertEqual(edited(session, 'echo one two', 0, CTRL_BACKSPACE), (11, 'echo one tw'))
                self.assertNotIn('Ctrl-Backspace', status(session))

    def test_custom_binding_is_kept_and_status_lists_only_owned_keys(self):
        extra = "bind -m vi-insert '\"\\C-h\": unix-word-rubout'\n" + KEYS_ON
        for mode in ('vi', 'emacs'):
            with self.subTest(mode=mode), Session(extra=extra, mode=mode, framework=True) as session:
                result = edited(session, 'echo a/b-c', 0, CTRL_BACKSPACE)
                self.assertEqual(result, (5, 'echo ') if mode == 'vi' else (9, 'echo a/b-'))
                text = status(session, 'binit editor')
                self.assertIn('tab complete', text)
                self.assertEqual('ctrl-backspace word' in text, mode == 'emacs')

    def test_framework_activation_takes_the_key_and_off_and_unload_restore_it(self):
        dump = "bind -m vi-insert -p > .binds-vi\nbind -m emacs-standard -p > .binds-emacs\n"
        with Session(framework=True) as session:
            self.assertEqual(edited(session, 'echo one two', 0, CTRL_BACKSPACE), (9, 'echo one '))
            text = status(session, 'binit editor')
            self.assertIn('ctrl-backspace word', text)
            self.assertIn('tab complete', text)
        for release in ('binit_complete editor keys off\n', 'enable -d binit_complete\n'):
            with self.subTest(release=release), Session(extra=KEYS_ON + release + dump) as session:
                session.pump(.3)
                for name in ('.binds-vi', '.binds-emacs'):
                    self.assertIn('"\\C-h": backward-delete-char', (session.directory / name).read_text())
                if release.startswith('binit_complete'):
                    self.assertEqual(edited(session, 'echo one two', 0, CTRL_BACKSPACE), (11, 'echo one tw'))

    def test_disabled_native_menu_leaves_the_key_alone(self):
        with Session(framework=True, menu=False) as session:
            self.assertEqual(edited(session, 'echo one two', 0, CTRL_BACKSPACE), (11, 'echo one tw'))


class DaemonAndPromptWorkerTests(unittest.TestCase):
    def test_prompt_worker_named_slots_run_concurrently(self):
        extra = (
            "run_slots() {\n"
            "  local __binit_a='' __binit_b='' __binit_d=''\n"
            "  binit_complete prompt-worker --slot alpha start \"$__binit_manager\" /bin/sh -c 'printf alpha-val'\n"
            "  binit_complete prompt-worker start --slot beta \"$__binit_manager\" /bin/sh -c 'printf beta-val'\n"
            "  binit_complete prompt-worker start \"$__binit_manager\" /bin/sh -c 'printf default-val'\n"
            "  binit_complete prompt-worker --slot alpha wait 1000\n"
            "  binit_complete prompt-worker wait --slot beta 1000\n"
            "  binit_complete prompt-worker wait 1000\n"
            "  binit_complete prompt-worker --slot alpha take __binit_a\n"
            "  binit_complete prompt-worker take --slot beta __binit_b\n"
            "  binit_complete prompt-worker take __binit_d\n"
            "  printf 'SLOTS:%s|%s|%s\\n' \"$__binit_a\" \"$__binit_b\" \"$__binit_d\"\n"
            "}\n"
        )
        with Session(extra=extra, framework=True) as session:
            session.send(b'run_slots\n')
            session.wait(lambda: 'SLOTS:alpha-val|beta-val|default-val' in session.text)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_persistent_daemon_tracks_cwd_across_cd_and_subshells(self):
        extra = (
            'BINIT_HIGHLIGHT_EXTENDED=1\n'
            'BINIT_SUGGESTION_STRATEGIES=path\n'
            'binit_complete editor highlighting on\n'
            'binit_complete editor suggestions on\n'
        )
        with Session(extra=extra, framework=True) as session:
            (session.directory / 'dir_a').mkdir()
            (session.directory / 'dir_b').mkdir()
            (session.directory / 'dir_a' / 'alpha-unique.txt').write_text('a')
            (session.directory / 'dir_b' / 'beta-unique.txt').write_text('b')
            session.send(b'cd dir_a\n')
            session.wait(lambda: session.text.count(PROMPT) >= 2)
            session.send('cat ./alpha-')
            session.wait(lambda: 'unique.txt' in session.text)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 3)
            # Forking a subshell must leave the parent daemon intact across cd.
            session.send(b'( true ) && cd ../dir_b\n')
            session.wait(lambda: session.text.count(PROMPT) >= 4)
            session.send('cat ./beta-')
            session.wait(lambda: 'unique.txt' in session.text)
            self.assertEqual(session.capture()[1], 'cat ./beta-')
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 5)
            # In dir_b, ./alpha-unique.txt must not suggest anything.
            session.send('cat ./alpha-')
            session.pump(.25)
            self.assertNotIn('alpha-unique.txt', session.screen.display[prompt_row(session)])
            self.assertEqual(session.capture()[1], 'cat ./alpha-')

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_general_subcommands_patterns_and_sgr_ghost_style(self):
        extra = (
            'HOME="$PWD/fakehome"\n'
            'PATH="$PWD/fakebin:$PATH"\n'
            'BINIT_HIGHLIGHT_EXTENDED=1\n'
            'BINIT_HIGHLIGHT_ERRORS=1\n'
            'BINIT_HIGHLIGHT_STYLES="subcommand=1;35,syntax-error=1;31"\n'
            'BINIT_HIGHLIGHT_PATTERNS="rm -rf *=1;37;41"\n'
            'BINIT_SUBCOMMANDS="mycli:deploy"\n'
            'BINIT_SUGGESTION_STYLE="38;5;242"\n'
            'history -s "echo ghost-sgr-test"\n'
            'binit_complete editor highlighting on\n'
            'binit_complete editor suggestions on\n'
        )
        with Session(extra=extra, framework=True) as session:
            (session.directory / 'fakehome').mkdir()
            (session.directory / 'fakehome' / '.gitconfig').write_text('[alias]\n  lg = log --oneline\n')
            (session.directory / 'fakebin').mkdir()
            ext = session.directory / 'fakebin' / 'cargo-nextest'
            ext.write_text('#!/bin/sh\n')
            ext.chmod(0o755)
            # Built-in non-git CLI subcommand (docker compose)
            session.send('docker compose')
            session.wait(lambda: b'\x1b[1;35mcompose' in session.transcript)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 2)
            # User BINIT_SUBCOMMANDS
            session.send('mycli deploy')
            session.wait(lambda: b'\x1b[1;35mdeploy' in session.transcript)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 3)
            # Dynamic Git alias from ~/.gitconfig via persistent daemon
            session.send('git lg')
            session.wait(lambda: b'\x1b[1;35mlg' in session.transcript)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 4)
            # Dynamic <cmd>-<sub> on PATH via persistent daemon
            session.send('cargo nextest')
            session.wait(lambda: b'\x1b[1;35mnextest' in session.transcript)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 5)
            # Custom highlight pattern (rm -rf *)
            session.send('rm -rf /tmp/demo')
            session.wait(lambda: b'\x1b[1;37;41mrm -rf /tmp/demo' in session.transcript)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 6)
            # Tree-sitter syntax error with quotes
            session.send('echo "hi" | | cat')
            session.wait(lambda: b'\x1b[1;31m|' in session.transcript)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 7)
            # Raw 256-color SGR suggestion style
            session.send('echo ghost-s')
            session.wait(lambda: b'\x1b[38;5;242mgr-test' in session.transcript)

    def test_abbreviations_anywhere_and_cursor_placement(self):
        extra = (
            "declare -gA BINIT_ABBREVIATIONS=([gco]='git checkout' [gcmsg]='git commit -m \"%\"' [pct]='printf \"%%s\"')\n"
            "declare -gA BINIT_ABBREVIATIONS_ANYWHERE=([L]='| less')\n"
            "BINIT_ABBREVIATION_CURSOR=%\nbinit_complete editor abbreviations on\n"
        )
        with Session(extra=extra, framework=True) as session:
            # Expansion after precommand
            session.send('sudo gco ')
            session.pump(.15)
            self.assertEqual(session.capture()[1], 'sudo git checkout ')
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 2)
            # Anywhere expansion in argument position
            session.send('cat foo L ')
            session.pump(.15)
            self.assertEqual(session.capture()[1], 'cat foo | less ')
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 3)
            # Cursor placement token suppresses trailing space and places cursor inside quotes
            session.send('gcmsg hi')
            session.pump(.15)
            self.assertEqual(session.capture(), (17, 'git commit -m "hi"'))
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 4)
            # Escaped %% produces a literal %
            session.send('pct ')
            session.pump(.15)
            self.assertEqual(session.capture()[1], 'printf "%s" ')

    def test_abbreviations_keep_percent_signs_and_refuse_a_cut_expansion(self):
        extra = ("declare -A BINIT_ABBREVIATIONS=([today]='date +%F' [long]=\"echo $(printf '%05000d' 0)\")\n"
                 "HISTCONTROL=\nbinit_complete editor abbreviations on\n")
        with Session(extra=extra, values=0) as session:
            session.send('today ')
            self.assertEqual(session.capture(), (9, 'date +%F '))
            session.send(b'\x15')
            session.pump(.05)
            session.send('long ')
            self.assertEqual(session.capture()[1], 'long ')

    def test_path_suggestions_inside_quotes_are_plain_names(self):
        extra = 'BINIT_SUGGESTION_STRATEGIES=path\nbinit_complete editor suggestions on\n'
        with Session(extra=extra, values=0, framework=True) as session:
            for name in ('My Documents', "it's here", 'cost $5'):
                (session.directory / name).mkdir()
            for typed, accepted in (('ls "My', 'ls "My Documents/'), ("ls 'My", "ls 'My Documents/"),
                                    ('ls "it', 'ls "it\'s here/'), ("ls 'it", "ls 'it"),
                                    ("ls 'cost", "ls 'cost $5/"), ('ls "cost', 'ls "cost')):
                with self.subTest(typed=typed):
                    session.send(typed)
                    if accepted != typed:
                        session.wait(lambda: accepted in session.text)
                    else:
                        session.pump(.4)
                    session.send(b'\x1b[C')
                    self.assertEqual(session.capture()[1], accepted)
                    session.send(b'\x15')
                    session.pump(.05)

    def test_a_path_strategy_does_not_let_history_silence_completion(self):
        python = shlex.quote(sys.executable)
        provider = shlex.quote("import sys; sys.stdout.buffer.write(b'answer\\0')")
        extra = ("BINIT_SUGGESTION_STRATEGIES=path,completion\nHISTCONTROL=\n"
                 "history -s 'suggest_demo another'\nbinit_complete editor suggestions on\n")
        with Session(extra=extra, framework=True) as session:
            session.send(f"binit completions register suggest_demo {python} -c {provider}\n")
            session.pump(.15)
            session.send('suggest_demo an')
            session.wait(lambda: 'suggest_demo answer' in session.text)

    def test_plugin_hooks_leave_the_background_pid_alone(self):
        extra = ("spawn_hook() { local fd; exec {fd}< <(:); exec {fd}<&-; }\n"
                 "binit_on prompt spawn_hook; binit_on directory spawn_hook\n")
        with Session(extra=extra, framework=True, values=0) as session:
            session.send('sleep 3 & want=$!\n')
            session.pump(.2)
            session.send('cd /; cd - >/dev/null\n')
            session.pump(.2)
            session.send('[[ $! == "$want" ]] && printf "pid-%s\\n" kept || printf "pid-%s\\n" lost; kill $want\n')
            session.wait(lambda: 'pid-kept' in session.text or 'pid-lost' in session.text)
            self.assertIn('pid-kept', session.text)

    def test_context_aware_path_suggestions_dirs_flags_and_quotes(self):
        extra = (
            'BINIT_SUGGESTION_STRATEGIES=path\n'
            'binit_complete editor suggestions on\n'
        )
        with Session(extra=extra, values=0, framework=True) as session:
            (session.directory / 'alpha.txt').write_text('f')
            (session.directory / 'alphadir').mkdir()
            (session.directory / 'My Docs').mkdir()
            (session.directory / 'My Docs' / 'report.txt').write_text('r')
            # cd suggests only directories (skips shorter file alpha.txt)
            session.send('cd alp')
            session.wait(lambda: 'hadir/' in session.text)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 2)
            # --flag=path suggests after '='
            session.send('tool --config=./alphad')
            session.wait(lambda: 'ir/' in session.text)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 3)
            # Quoted path with space suggests dir and closes quote on file
            session.send('cat "My Do')
            session.wait(lambda: 'cs/' in session.text)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 4)
            session.send('cat "My Docs/rep')
            session.wait(lambda: 'ort.txt"' in session.text)

    def test_unified_cross_shell_and_persistent_history_context(self):
        # 1. Cross-shell HISTFILE lines appear in Ctrl-R history search
        extra_shared = (
            'HISTFILE="$PWD/shared_hist"\n'
            'binit_complete editor history on\n'
        )
        with Session(extra=extra_shared, values=0, framework=True) as session:
            (session.directory / 'shared_hist').write_text('echo from-other-terminal-42\n')
            session.send(b'\x12other-terminal')
            session.wait(lambda: 'echo from-other-terminal-42' in session.text)
            session.send(b'\x1b')
            session.pump(.15)
        # 2. Persistent history context survives shell restart for directory scope
        with Session(values=0, framework=True) as first:
            state_dir = first.directory / 'xdg_state'
            work_dir = first.directory / 'project_dir'
            work_dir.mkdir()
            first.send(
                f'export XDG_STATE_HOME={shlex.quote(str(state_dir))}\n'
                f'BINIT_HISTORY_CONTEXT=1\n'
                f'binit_complete editor history on\n'
                f'cd {shlex.quote(str(work_dir))}\n'
            )
            first.wait(lambda: first.text.count(PROMPT) >= 5)
            first.send('echo persisted-dir-marker-99\n')
            first.wait(lambda: 'persisted-dir-marker-99' in first.text and first.text.count(PROMPT) >= 6)
            # Trigger prompt history recording via binit_complete history record if needed, or prompt hook
            first.send('binit_complete history record 0 "$PWD"\n')
            first.wait(lambda: first.text.count(PROMPT) >= 7)
            self.assertTrue((state_dir / 'binit' / 'history-context.jsonl').is_file())
            extra_second = (
                f'export XDG_STATE_HOME={shlex.quote(str(state_dir))}\n'
                f'cd {shlex.quote(str(work_dir))}\n'
                'BINIT_HISTORY_CONTEXT=1\n'
                'BINIT_HISTORY_SCOPE=directory\n'
                'binit_complete editor history on\n'
            )
            with Session(extra=extra_second, values=0, framework=True) as second:
                second.send(b'\x12persisted-dir')
                second.wait(lambda: 'echo persisted-dir-marker-99' in second.text)

    @unittest.skipUnless(os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1', 'grammar-enabled native build required')
    def test_declarative_config_and_editor_enable_disable_reload(self):
        with Session(values=0, framework=True) as session:
            cfg = session.directory / 'binit-user.toml'
            cfg.write_text(
                '[editor]\n'
                'highlighting = true\n'
                'abbreviations = true\n'
                '[abbreviations.commands]\n'
                'demoabbr = "echo from-config-v1"\n'
            )
            cfg.chmod(0o600)
            session.send(f'binit editor reload --path {shlex.quote(str(cfg))}\n')
            session.wait(lambda: session.text.count(PROMPT) >= 2)
            session.send('demoabbr ')
            session.pump(.15)
            self.assertEqual(session.capture()[1], 'echo from-config-v1 ')
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 3)
            # Update config.toml and hot-reload without restarting Bash
            cfg.write_text(
                '[editor]\n'
                'highlighting = true\n'
                'abbreviations = true\n'
                '[abbreviations.commands]\n'
                'demoabbr = "echo from-config-v2"\n'
            )
            session.send(f'binit editor reload --path {shlex.quote(str(cfg))}\n')
            session.wait(lambda: session.text.count(PROMPT) >= 4)
            session.send('demoabbr ')
            session.pump(.15)
            self.assertEqual(session.capture()[1], 'echo from-config-v2 ')
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= 5)
            # First-class `binit editor disable/enable` commands
            session.send('binit editor disable highlighting\n')
            session.wait(lambda: 'highlighting  off' in session.text)
            session.send('binit editor enable highlighting\n')
            session.wait(lambda: 'highlighting  on' in session.text)






def probe_plugin(delay, prompt=None):
    """A prompt hook whose worker result arrives after the prompt is drawn, read from ./value."""
    worker = f'sleep {delay}; cat value 2>/dev/null || printf none'
    return (
        (f'PS1={shlex.quote(prompt)}\n' if prompt else '') +
        '__probe_deliver() {\n'
        '    local __binit_probe_value=\'\'\n'
        '    binit_complete prompt-worker take __binit_probe_value || return 0\n'
        '    binit_segment probe "$__binit_probe_value"\n'
        '}\n'
        '__probe_prompt() {\n'
        f'    if binit_complete prompt-worker start "$__binit_manager" /bin/sh -c {shlex.quote(worker)}; then\n'
        '        binit_complete prompt-worker notify __probe_deliver\n'
        '    fi\n'
        '}\n'
        'binit_on prompt __probe_prompt\n'
    )


class PromptRefreshTests(unittest.TestCase):
    """A prompt segment that arrives after the prompt is drawn replaces it in place."""

    def prompt_line(self, session):
        return session.screen.display[prompt_row(session)].rstrip()

    def test_a_late_segment_redraws_the_prompt_and_keeps_the_typed_line(self):
        for mode in ('emacs', 'vi'):
            with self.subTest(mode=mode), Session(extra=probe_plugin(.4), framework=True, mode=mode) as session:
                session.wait(lambda: self.prompt_line(session).startswith('[none] READY>'))
                rows = session.text.count(PROMPT)
                (session.directory / 'value').write_text('two')
                session.send(b'\n')
                session.wait(lambda: session.text.count(PROMPT) == rows + 1)
                # The earlier segment shows at once; typing continues while the worker runs.
                self.assertTrue(self.prompt_line(session).startswith('[none] READY>'))
                session.send('echo kept')
                session.wait(lambda: self.prompt_line(session) == '[two] READY> echo kept')
                self.assertEqual(session.text.count(PROMPT), rows + 1)
                self.assertEqual(session.capture(), (9, 'echo kept'))
                session.send(' more\n')
                session.wait(lambda: 'kept more' in session.screen.display[prompt_row(session) - 1])

    def test_a_multiline_prompt_is_redrawn_without_extra_rows(self):
        with Session(extra=probe_plugin(.4, 'top line\nREADY> '), framework=True) as session:
            session.wait(lambda: '[none] top line' in session.text)
            (session.directory / 'value').write_text('two')
            session.send(b'\n')
            session.wait(lambda: '[two] top line' in session.text)
            session.send('echo kept')
            session.wait(lambda: self.prompt_line(session) == 'READY> echo kept')
            row = prompt_row(session)
            self.assertEqual(session.screen.display[row - 1].rstrip(), '[two] top line')
            self.assertEqual([line.rstrip() for line in session.screen.display].count('[two] top line'), 1)
            self.assertNotIn('[none]', session.screen.display[row - 1])

    def test_a_result_for_an_earlier_directory_is_never_drawn(self):
        with Session(extra=probe_plugin(.4), framework=True) as session:
            for name in ('a', 'b'):
                (session.directory / name).mkdir()
                (session.directory / name / 'value').write_text(f'in-{name}')
            session.wait(lambda: self.prompt_line(session).startswith('[none] READY>'))
            start = len(session.transcript)
            # The second line is read before the first directory's worker finishes.
            session.send(b'cd a\ncd ../b\n')
            session.wait(lambda: self.prompt_line(session).startswith('[in-b] READY>'))
            session.pump(.6)
            self.assertNotIn(b'in-a', bytes(session.transcript[start:]))
            self.assertTrue(self.prompt_line(session).startswith('[in-b] READY>'))

    def test_the_menu_holds_the_redraw_until_it_closes(self):
        # A bare Esc reads one more key to tell Esc from Esc Tab and pastes, so the redraw waits for it.
        for close, after in ((b'\x07', b''), (b'\x1b', b'x')):
            with self.subTest(close=close), Session(extra=probe_plugin(.5), framework=True) as session:
                session.wait(lambda: self.prompt_line(session).startswith('[none] READY>'))
                (session.directory / 'value').write_text('two')
                rows = session.text.count(PROMPT)
                session.send(b'\n')
                session.wait(lambda: session.text.count(PROMPT) == rows + 1)
                session.open()
                session.pump(.9)
                self.assertTrue(session.panel)
                self.assertNotIn('[two]', session.text)
                session.send(close)
                session.wait(lambda: not session.panel)
                session.send(after)
                line = 'printf "%s" al' + after.decode()
                session.wait(lambda: self.prompt_line(session) == '[two] READY> ' + line)
                self.assertEqual(session.capture()[1], line)

    def test_a_running_command_is_never_drawn_over(self):
        with Session(extra=probe_plugin(.3), framework=True) as session:
            session.wait(lambda: self.prompt_line(session).startswith('[none] READY>'))
            (session.directory / 'value').write_text('two')
            start = len(session.transcript)
            # Accepting the next line before the worker finishes drops its result.
            session.send(b'\nsleep .6; echo finished\n')
            session.wait(lambda: 'finished' in session.text, seconds=3)
            output = bytes(session.transcript[start:])
            self.assertNotIn(b'[two]', output[:output.index(b'finished\r\n')])
            session.wait(lambda: self.prompt_line(session).startswith('[two] READY>'))

    def test_the_debug_trap_sees_only_the_commands_the_user_ran(self):
        # Shell integrations run their preexec step from the DEBUG trap; a redraw is not a command.
        trap = "trap 'printf \"%s\\n\" \"$BASH_COMMAND\" >> \"$__debug_log\"' DEBUG\n"
        with Session(extra=probe_plugin(.3) + '__debug_log=$PWD/debug.log\n' + trap, framework=True) as session:
            session.wait(lambda: self.prompt_line(session).startswith('[none] READY>'))
            (session.directory / 'value').write_text('two')
            session.send(b'\n')
            session.send('echo typed')
            session.wait(lambda: self.prompt_line(session) == '[two] READY> echo typed')
            session.send(b'\n')
            session.wait(lambda: 'typed' in session.screen.display[prompt_row(session) - 1])
            log = (session.directory / 'debug.log').read_text()
            self.assertIn('echo typed', log)
            self.assertNotIn('__binit_prompt_refresh', log)
            session.send(b'trap -p DEBUG\n')
            session.wait(lambda: "trap -- 'printf" in session.text)

    def test_an_interrupted_refresh_leaves_later_refreshes_working(self):
        # Ctrl-C during a slow callback jumps to the top level; the next prompt still updates in place.
        slow = ('__probe_deliver() {\n'
                "    local __binit_probe_value=''\n"
                '    binit_complete prompt-worker take __binit_probe_value || return 0\n'
                '    [[ ! -f slow ]] || sleep 3\n'
                '    binit_segment probe "$__binit_probe_value"\n'
                '}\n')
        with Session(extra=probe_plugin(.2) + slow, framework=True) as session:
            session.wait(lambda: self.prompt_line(session).startswith('[none] READY>'))
            (session.directory / 'slow').touch()
            (session.directory / 'value').write_text('two')
            rows = session.text.count(PROMPT)
            session.send(b'\n')
            session.wait(lambda: session.text.count(PROMPT) == rows + 1)
            session.pump(.6)
            session.send(b'\x03')
            session.wait(lambda: session.text.count(PROMPT) >= rows + 2)
            (session.directory / 'slow').unlink()
            (session.directory / 'value').write_text('three')
            session.send(b'\n')
            session.wait(lambda: self.prompt_line(session).startswith('[three] READY>'), seconds=3)

    def test_a_notified_status_scan_leaves_the_shell_idle(self):
        # Waiting with a zero keyboard timeout is right only while a reply can still arrive.
        def cpu(pid):
            with open(f'/proc/{pid}/stat') as stat:
                fields = stat.read().rsplit(')', 1)[1].split()
            return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')

        extra = ('__status_deliver() {\n'
                 "    local __binit_status_value=''\n"
                 '    binit_complete prompt-worker take __binit_status_value || return 0\n'
                 '    binit_segment status "${__binit_status_value# }"\n'
                 '}\n'
                 '__status_prompt() {\n'
                 '    binit_complete prompt-worker start --git-status "$__binit_manager" &&\n'
                 '        binit_complete prompt-worker notify __status_deliver\n'
                 '}\n'
                 'binit_on prompt __status_prompt\n')
        with Session(extra=extra, framework=True) as session:
            subprocess.run(['git', 'init', '-q', '-b', 'trunk', str(session.directory)], check=True)
            for i in range(50):
                (session.directory / f'file-{i}').write_text('x')
            # Each state is entered in the same write as the command, so the scan ends inside it.
            for state, keys, leave in (('key prefix', b'\x18', b'\x07'), ('search', b'\x12', b'\x07'),
                                       ('read -e', b'read -e reply\n', b'\n')):
                with self.subTest(state=state):
                    rows = session.text.count(PROMPT)
                    session.send(b'cd .\n' + keys)
                    session.wait(lambda: session.text.count(PROMPT) > rows or 'i-search' in session.text)
                    session.pump(.4)
                    before = cpu(session.terminal.pid)
                    session.pump(1)
                    self.assertLess(cpu(session.terminal.pid) - before, .3)
                    session.send(leave)
                    session.pump(.3)
                    session.send(b'\x03')
                    session.pump(.3)

    def test_notify_needs_a_plugin_callback_and_a_running_worker(self):
        with Session(framework=True) as session:
            session.send(b'binit_complete prompt-worker notify "bad name"; echo "usage=$?"\n')
            session.send(b'binit_complete prompt-worker notify __none; echo "owner=$?"\n')
            session.send(b'__binit_callback_owner=test binit_complete prompt-worker notify __none; echo "idle=$?"\n')
            session.wait(lambda: all(word in session.text for word in ('usage=2', 'owner=1', 'idle=1')))
