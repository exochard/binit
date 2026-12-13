"""Binit's own views: plugins, inspect and why, in a shell and outside one."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from test_wait import PROMPT, Session

ROOT = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get('BINIT_TEST_BINARY', ROOT / 'target/release/binit')).resolve()


class StaticViewTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='cli-surface-', dir=ROOT / 'tmp')
        self.root = Path(self.tmp.name)
        self.state = self.root / 'state'
        self.env = dict(os.environ, HOME=str(self.root), BINIT_STATE=str(self.state), TERM='dumb',
                        NO_COLOR='1', LC_ALL='C.UTF-8')
        self.env.pop('COLUMNS', None)
        for name, manifest in (('one', "load='prompt'\nrequires=['sh', 'binit_absent_tool']\n"),
                               ('two', "load='startup'\ndepends=['one']\n")):
            plugin = self.root / name
            plugin.mkdir()
            (plugin / 'plugin.toml').write_text(f"schema=1\nid='{name}'\nentry='plugin.bash'\n{manifest}")
            (plugin / 'plugin.bash').write_text(':\n')
            self.assertEqual(self.command('add', str(plugin)).returncode, 0)
        self.assertEqual(self.command('disable', 'two').returncode, 0)

    def tearDown(self):
        self.tmp.cleanup()

    def command(self, *args, **env):
        return subprocess.run([str(BINARY), *args], capture_output=True, text=True,
                              env={**self.env, **env}, cwd=self.root, timeout=15)

    def test_plugins_outside_a_shell_says_so(self):
        result = self.command('plugins')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r'^plugins  2 plugins · snapshot [0-9a-f]{7} · outside shell\n')
        self.assertRegex(result.stdout, r'(?m)^  plugin  state +load$')
        self.assertRegex(result.stdout, r'(?m)^✓ one +enabled +first prompt$')
        self.assertRegex(result.stdout, r'(?m)^· two +disabled +startup$')

    def test_inspect_outside_a_shell_resolves_requirements_on_path(self):
        result = self.command('inspect', 'one')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r'(?m)^├─ mode +first prompt$')
        self.assertRegex(result.stdout, r'(?m)^└─ state +outside shell$')
        self.assertRegex(result.stdout, r'(?m)^   ├─ sh +/\S+/sh$')
        self.assertRegex(result.stdout, r'(?m)^   └─ binit_absent_tool +missing$')
        two = self.command('inspect', 'two').stdout
        self.assertRegex(two, r'(?m)^   └─ one +enabled$')

    def test_views_degrade_to_ascii_and_narrow_terminals(self):
        for args in (('plugins',), ('inspect', 'one'), ('why', 'one'), ('why', 'two'), ('doctor',), ()):
            with self.subTest(args=args):
                ascii_run = self.command(*args, LC_ALL='C')
                self.assertEqual(ascii_run.returncode, 1 if args == ('doctor',) else 0, ascii_run.stderr)
                self.assertTrue(ascii_run.stdout.isascii(), ascii_run.stdout)
                narrow = self.command(*args, COLUMNS='40')
                self.assertTrue(all(len(line) <= 40 for line in narrow.stdout.splitlines()),
                                narrow.stdout)
                self.assertNotIn('\x1b', narrow.stdout)
        tree = self.command('inspect', 'one', LC_ALL='C').stdout
        self.assertIn('|- mode', tree)
        self.assertIn('`- state', tree)

    def test_piped_output_keeps_whole_lines(self):
        long_path = self.root / ('x' * 90)
        long_path.mkdir()
        plugin = long_path / 'three'
        plugin.mkdir()
        (plugin / 'plugin.toml').write_text("schema=1\nid='three'\nentry='plugin.bash'\nload='startup'\n")
        (plugin / 'plugin.bash').write_text(':\n')
        self.assertEqual(self.command('add', str(plugin)).returncode, 0)
        self.assertIn(f'  source    {plugin}\n', self.command('inspect', 'three').stdout)

    def test_why_answers_from_static_state(self):
        result = self.command('why', 'one')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r'(?m)^  shell +outside shell$')
        self.assertRegex(result.stdout, r'(?m)^  requires +sh +/\S+/sh$')
        self.assertRegex(result.stdout, r'(?m)^ +binit_absent_tool +missing$')
        disabled = self.command('why', 'two').stdout
        self.assertRegex(disabled, r'(?m)^  state +disabled$')
        self.assertRegex(disabled, r'(?m)^  depends +one +enabled$')
        self.assertRegex(disabled, r'(?m)^  next +binit enable two$')
        missing = self.command('why', 'absent')
        self.assertEqual(missing.returncode, 1)
        self.assertEqual(missing.stderr, 'binit: plugin not installed: absent\n')


    def test_doctor_groups_findings_and_fails_on_a_missing_command(self):
        result = self.command('doctor')
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr, 'binit: doctor: 1 check failed\n')
        self.assertRegex(result.stdout, r'^state\n✓ directory +private\n✓ current +[0-9a-f]{7} verified\n')
        self.assertRegex(result.stdout, r'(?m)^plugins\n✓ one +sh +/\S+/sh$')
        self.assertRegex(result.stdout, r'(?m)^✗ one +binit_absent_tool +missing$')
        plan = self.root / 'checks.toml'
        plan.write_text('schema = 1\n\n[[checks]]\nid = "starts"\nscript = "ok.bash"\nsamples = 2\n\n'
                        '[[checks]]\nid = "greets"\nscript = "fail.bash"\n')
        (self.root / 'ok.bash').write_text(':\n')
        (self.root / 'fail.bash').write_text('false\n')
        checked = self.command('doctor', str(plan), '--no-trace')
        self.assertEqual(checked.returncode, 1, checked.stderr)
        self.assertRegex(checked.stdout, r'(?m)^checks\n✓ starts +2 samples +\S+ (us|ms|s)$')
        self.assertRegex(checked.stdout, r'(?m)^✗ greets +returned a failure$')
        self.assertEqual(checked.stderr, 'binit: doctor: 2 checks failed\n')

    def test_diff_is_candidate_diff(self):
        shortcut = self.command('diff')
        self.assertEqual(shortcut.returncode, 1)
        direct = self.command('candidate', 'diff')
        self.assertEqual((shortcut.stdout, shortcut.stderr), (direct.stdout, direct.stderr))
        self.assertIn('no candidate prepared', shortcut.stderr)


class LiveViewTests(unittest.TestCase):
    def run_in_shell(self, shell, command, mark):
        shell.send(f'{command} > marks/{mark} 2>&1\n')
        shell.wait(lambda: shell.mark(mark) and shell.cursor_line == PROMPT)
        shell.settle(.2)
        return (shell.marks / mark).read_text()

    def test_plugins_inspect_and_why_show_live_state(self):
        startup = 'early_fn() { :; }\nalias early_alias=early_fn\n'
        with Session(':\n', startup, menu=False) as shell:
            shell.wait(lambda: shell.cursor_line == PROMPT)
            shell.send('binit load slow\n')
            shell.wait(lambda: shell.cursor_line == PROMPT)
            view = self.run_in_shell(shell, 'COLUMNS=80 binit plugins', 'plugins')
            self.assertRegex(view, r'^plugins  2 plugins · snapshot [0-9a-f]{7}\n')
            self.assertRegex(view, r'(?m)^  plugin  state +load +time$')
            self.assertRegex(view, r'(?m)^✓ early +loaded +startup +\d+(\.\d)? (us|ms)$')
            self.assertNotIn('\x1b', view)
            inspect = self.run_in_shell(shell, 'COLUMNS=80 binit inspect early', 'inspect')
            self.assertRegex(inspect, r'(?m)^early  loaded · startup$')
            self.assertRegex(inspect, r'(?m)^├─ state +loaded$')
            self.assertRegex(inspect, r'(?m)^├─ functions 1 +early_fn$')
            self.assertRegex(inspect, r'(?m)^└─ aliases 1 +early_alias$')
            why = self.run_in_shell(shell, 'COLUMNS=80 binit why early', 'why')
            self.assertRegex(why, r'(?m)^  state +loaded$')
            self.assertRegex(why, r'(?m)^  trigger +startup$')
            self.assertRegex(why, r'(?m)^  next +binit report early$')
            overview = self.run_in_shell(shell, 'COLUMNS=80 binit', 'overview')
            self.assertRegex(overview, r'(?m)^  plugins +2 loaded$')
            narrow = self.run_in_shell(shell, 'COLUMNS=40 LC_ALL=C binit inspect early', 'narrow')
            self.assertTrue(narrow.isascii(), narrow)
            self.assertTrue(all(len(line) <= 40 for line in narrow.splitlines()), narrow)
            self.assertFalse(re.search(r'binit: |write error', narrow), narrow)


if __name__ == '__main__':
    unittest.main()
