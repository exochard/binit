"""Guard against banned output patterns across CLI commands and native panels."""
import os
from pathlib import Path
import pty
import re
import select
import shutil
import subprocess
import tempfile
import unittest

import pyte

from test_completion import Session as NativeSession

ROOT = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get('BINIT_TEST_BINARY', ROOT / 'target/release/binit')).resolve()
REAL_GIT = shutil.which('git') or '/usr/bin/git'
ANSI_RE = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]')

BANNED_PATTERNS = (
    ('64-hex hash', re.compile(r'\b[0-9a-f]{64}\b')),
    ('40-hex hash', re.compile(r'\b[0-9a-f]{40}\b')),
    # Any UPPER_SNAKE name carrying a unit, and any line made only of
    # capitalised column words, whatever the words are.
    ('UPPER_SNAKE unit header', re.compile(r'\b[A-Z][A-Z0-9]*_(?:US|MS|NS|SEC|SECS|BYTES|KB|MB)\b')),
    ('CAPS table header', re.compile(r'^[ \t]*[A-Z][A-Z0-9_]{1,}(?:[ \t]{2,}[A-Z][A-Z0-9_]{1,})+[ \t]*$', re.M)),
    ('raw epoch timestamp', re.compile(r'\b1[6-9]\d{8}\b')),
    ('banned phrase: re-snapshotted', re.compile(r'\bre-snapshotted\b', re.I)),
    ('banned phrase: new shells use it', re.compile(r'new shells use it', re.I)),
    ('banned phrase: entry sha256', re.compile(r'\bentry sha256\b', re.I)),
    ('banned phrase: unknown command or argument count', re.compile(r'unknown command or argument count', re.I)),
)

PANEL_ONLY_PATTERNS = (
    ('noise field: exit 0', re.compile(r'\bexit 0\b')),
    ('unexplained standalone ?', re.compile(r'\d+/\d+\s+\?(?:\s|$)(?!keys)')),
)


def encode_declared(lines):
    parts = []
    for line in lines:
        parts.append(str(len(line)).encode())
        for arg in line:
            parts.append(arg.encode())
    return b'\0'.join(parts) + b'\0' if parts else b''


def strip_ansi(text):
    return ANSI_RE.sub('', text)


REPEATED_STATUS_LINES = 3
NATIVE = os.environ.get('BINIT_NATIVE') != '0'
# Shell commands that need the native module; without it they fail on purpose.
NEEDS_NATIVE = {'editor', 'completions'}


def repeated_status(plain):
    """The same explanatory status on several rows: a parenthesis, a semicolon
    or a long phrase in the last column, repeated instead of said once."""
    counts = {}
    for line in plain.splitlines():
        fields = re.split(r'\s{2,}', line.strip())
        if len(fields) < 2:
            continue
        status = fields[-1]
        if '(' in status or ';' in status or len(status) > 24:
            counts[status] = counts.get(status, 0) + 1
    return [status for status, count in counts.items() if count >= REPEATED_STATUS_LINES]


def find_banned(text, *, panel=False):
    plain = strip_ansi(text)
    hits = [f'repeated status: {status!r}' for status in repeated_status(plain)]
    for label, pattern in BANNED_PATTERNS:
        match = pattern.search(plain)
        if match:
            hits.append(f'{label}: {match.group(0)!r}')
    if panel:
        for label, pattern in PANEL_ONLY_PATTERNS:
            match = pattern.search(plain)
            if match:
                hits.append(f'{label}: {match.group(0)!r}')
    return hits


class IdentityGuardTests(unittest.TestCase):
    def setUp(self):
        (ROOT / 'tmp').mkdir(exist_ok=True)
        self.tmp = tempfile.TemporaryDirectory(prefix='identity-guard-', dir=ROOT / 'tmp')
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.home = self.root / 'home'
        self.home.mkdir(mode=0o700)
        self.state = self.root / 'state'
        self.env = dict(
            os.environ,
            HOME=str(self.home),
            XDG_DATA_HOME=str(self.home / '.local/share'),
            XDG_CONFIG_HOME=str(self.home / '.config'),
            XDG_CACHE_HOME=str(self.home / '.cache'),
            BINIT_STATE=str(self.state),
            TERM='xterm-256color',
            INPUTRC='/dev/null',
            HISTFILE='/dev/null',
            GIT_CONFIG_NOSYSTEM='1',
            GIT_CONFIG_GLOBAL='/dev/null',
        )
        for key in ('BASH_ENV', 'ENV', 'NO_COLOR', 'BINIT_PROGRESS'):
            self.env.pop(key, None)

        self.local_one = self._make_local('local-one', 'local_one_fn() { :; }\n')
        self.local_two = self._make_local('local-two', 'local_two_fn() { :; }\n')
        self.repo_a = self._make_repo('alpha-helper', 'alpha_fn() { :; }\n')
        self.repo_b = self._make_repo('beta-helper', 'beta_fn() { :; }\n')

        self._run(['declare', '--state', str(self.state)], stdin=encode_declared([
            [self.local_one],
            [self.local_two],
            [self.repo_a],
            [self.repo_b],
        ]))
        self._run(['sync', '--state', str(self.state)])

    def _make_local(self, name, body):
        path = self.root / 'local' / name
        path.mkdir(parents=True, exist_ok=True)
        (path / 'plugin.toml').write_text(
            f"schema = 1\nid = '{name}'\nentry = 'plugin.bash'\nload = 'startup'\n"
        )
        (path / 'plugin.bash').write_text(body)
        return str(path)

    def _make_repo(self, name, body):
        repo = self.root / 'repos' / name
        repo.mkdir(parents=True, exist_ok=True)
        for args in (
            ('init', '-q'),
        ):
            subprocess.run([REAL_GIT, '-C', str(repo), *args], check=True, capture_output=True, env=self.env)
        (repo / 'plugin.toml').write_text(
            f"schema = 1\nid = '{name}'\nentry = 'plugin.bash'\nload = 'startup'\n"
        )
        (repo / 'plugin.bash').write_text(body)
        subprocess.run([REAL_GIT, '-C', str(repo), 'add', '.'], check=True, capture_output=True, env=self.env)
        subprocess.run(
            [REAL_GIT, '-C', str(repo), '-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.invalid',
             'commit', '-qm', 'initial'],
            check=True, capture_output=True, env=self.env,
        )
        return f'file://{repo}'

    def _run(self, args, *, stdin=None, check=True):
        return subprocess.run(
            [str(BINARY), *args],
            input=stdin,
            capture_output=True,
            env=self.env,
            timeout=20,
            check=check,
        )

    def _run_pty(self, args):
        master, slave = pty.openpty()
        proc = subprocess.Popen(
            [str(BINARY), *args],
            stdin=slave, stdout=slave, stderr=slave,
            env=self.env, close_fds=True,
        )
        os.close(slave)
        raw = bytearray()
        try:
            while True:
                if select.select([master], [], [], 0.2)[0]:
                    try:
                        chunk = os.read(master, 65536)
                    except OSError:
                        break
                    if not chunk:
                        break
                    raw.extend(chunk)
                elif proc.poll() is not None:
                    break
            proc.wait(timeout=5)
        finally:
            os.close(master)
        # Tall enough that no finished row scrolls off before it is scanned.
        screen = pyte.Screen(100, 80)
        pyte.Stream(screen).feed(raw.decode('utf-8', errors='replace'))
        return '\n'.join(line.rstrip() for line in screen.display)

    def test_scanner_rejects_every_banned_pattern(self):
        samples = (
            ('a' * 64, False),
            ('b' * 40, False),
            ('PLUGIN  LOAD_US  HOOK_US', False),
            ('plugin  load  CALLS_MS', False),
            ('PLUGIN  LOAD  REQUIRES', False),
            ('NAME  STATE  TRIGGER', False),
            ('\n'.join(f'· p{n}  local source (refreshed by binit update)' for n in range(3)), False),
            ('\n'.join(f'· p{n}  pinned to commit; set ver=BRANCH' for n in range(3)), False),
            ('1795943708', False),
            ('git-prompt  re-snapshotted', False),
            ('applied abc1234; new shells use it', False),
            ('entry sha256  deadbeef', False),
            ('binit: unknown command or argument count', False),
            ('history  1/5  exit 0  /tmp', True),
            ('history  1/5   ?', True),
        )
        for sample, is_panel in samples:
            with self.subTest(sample=sample):
                self.assertTrue(find_banned(sample, panel=is_panel), f'missed banned sample: {sample!r}')
        allowed = (
            '\n'.join(f'✓ p{n}  local  unchanged' for n in range(7)),
            '\n'.join(f'✗ p{n}  failed  entry returned 1' for n in range(3)),
            '  NO_COLOR  turns colour off',
            'usage: binit update [--check]',
        )
        for sample in allowed:
            with self.subTest(allowed=sample):
                self.assertEqual(find_banned(sample), [], sample)

    def test_cli_surfaces_contain_no_banned_patterns(self):
        # Stage a candidate after editing a local plugin so candidate diff/check/select run against real state.
        (Path(self.local_one) / 'plugin.bash').write_text('local_one_fn() { echo v2; }\n')
        commands = [
            ('status', ['status', '--state', str(self.state)], True),
            ('plugins', ['plugins', '--state', str(self.state)], True),
            ('inspect-local', ['inspect', 'local-one', '--state', str(self.state)], True),
            ('inspect-git', ['inspect', 'alpha-helper', '--state', str(self.state)], True),
            ('update-check', ['update', '--check', '--state', str(self.state)], True),
            ('update-stage', ['update', '--stage', '--state', str(self.state)], True),
            ('candidate-diff', ['candidate', 'diff', '--state', str(self.state)], True),
            ('candidate-check', ['candidate', 'check', '--state', str(self.state)], False),
            ('candidate-select', ['candidate', 'select', '--state', str(self.state)], False),
            ('update', ['update', '--state', str(self.state)], True),
            ('apply', ['apply', '--state', str(self.state)], True),
            ('rollback', ['rollback', '--state', str(self.state)], True),
            ('diagnose', ['diagnose', '--state', str(self.state)], False),
            ('help', ['--help'], True),
            ('help-update', ['help', 'update'], True),
            ('error', ['bogus-command'], False),
        ]
        for name, args, must_succeed in commands:
            with self.subTest(command=name):
                res = self._run(args, check=must_succeed)
                combined = res.stdout.decode(errors='replace') + '\n' + res.stderr.decode(errors='replace')
                self.assertTrue(combined.strip(), f'{name} printed nothing to scan')
                hits = find_banned(combined)
                self.assertEqual(hits, [], f'{name} emitted banned pattern(s): {hits}\n{combined}')

        # Shell runtime human surfaces (profile, report, logs, plugins --session, editor, completions).
        init_script = self._run(['init', '--state', str(self.state)]).stdout.decode()
        bash = os.environ.get('BINIT_BASH', '/bin/bash')
        for label, snippet in (
            ('profile', 'binit profile'),
            ('report', 'binit report local-one'),
            ('logs', 'binit logs'),
            ('plugins-session', 'binit plugins --session'),
            ('editor', 'binit editor'),
            ('completions', 'binit completions register guard-demo true && binit completions'),
        ):
            with self.subTest(shell_command=label):
                res = subprocess.run(
                    [bash, '--noprofile', '--norc', '-ic', init_script + '\n' + snippet],
                    capture_output=True, text=True, env=self.env, timeout=20,
                )
                combined = res.stdout + '\n' + res.stderr
                if NATIVE or label not in NEEDS_NATIVE:
                    self.assertEqual(res.returncode, 0, f'{label} failed\n{combined}')
                    self.assertTrue(res.stdout.strip(), f'{label} printed nothing to scan\n{combined}')
                else:
                    self.assertTrue(res.stderr.strip(), f'{label} printed no reason\n{combined}')
                hits = find_banned(combined)
                self.assertEqual(hits, [], f'{label} emitted banned pattern(s): {hits}\n{combined}')

        # PTY progress runs (sync, update, update --check).
        for label, args in (
            ('pty-sync', ['sync', '--state', str(self.state)]),
            ('pty-update', ['update', '--state', str(self.state)]),
            ('pty-update-check', ['update', '--check', '--state', str(self.state)]),
        ):
            with self.subTest(pty_command=label):
                frame = self._run_pty(args)
                hits = find_banned(frame)
                self.assertEqual(hits, [], f'{label} emitted banned pattern(s): {hits}\n{frame}')

    @unittest.skipIf(not NATIVE, 'native module required')
    def test_native_panel_frames_contain_no_banned_patterns(self):
        extra = ("HISTCONTROL=ignorespace; HISTTIMEFORMAT='%s '; BINIT_HISTORY_CONTEXT=1\n"
                 "binit_complete editor history on\n")
        with NativeSession(extra=extra) as session:
            (session.directory / 'seed').write_text(
                "history -c\n"
                "history -s 'echo guard-ok'; binit_complete history record 0 \"$HOME\"\n"
                "history -s 'echo guard-fail'; binit_complete history record 2 \"$PWD\"\n"
            )
            session.send(" source ./seed; printf 'guard seeded\\n'\n")
            session.wait(lambda: '\nguard seeded' in session.text)
            session.send(b'\x12guard')
            session.wait(lambda: 'echo guard-fail' in session.text and 'echo guard-ok' in session.text)
            history_frame = session.text
            self.assertEqual(find_banned(history_frame, panel=True), [], history_frame)
            session.send(b'\x1b')
            session.wait(lambda: '? keys' in session.text)
            browse_frame = session.text
            self.assertEqual(find_banned(browse_frame, panel=True), [], browse_frame)
            session.send(b'\x07')
            session.wait(lambda: not session.panel)

            session.open('demo_cmd v')
            menu_frame = session.text
            self.assertEqual(find_banned(menu_frame, panel=True), [], menu_frame)
            session.send(b'\x1b')
            session.wait(lambda: not session.panel)


if __name__ == '__main__':
    unittest.main()
