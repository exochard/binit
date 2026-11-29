"""Terminal fetch progress tests using local file:// Git fixtures."""
import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import shutil
import signal
import struct
import subprocess
import tempfile
import termios
import time
import unittest

import pyte

ROOT = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get('BINIT_TEST_BINARY', ROOT / 'target/release/binit')).resolve()
REAL_GIT = shutil.which('git') or '/usr/bin/git'
SGR_PATTERN = re.compile(rb'\x1b\[[0-9;]*m')
BRAILLE_BYTES = tuple(ch.encode() for ch in '⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏')


def encode_declared(lines):
    parts = []
    for line in lines:
        parts.append(str(len(line)).encode())
        for arg in line:
            parts.append(arg.encode())
    return b'\0'.join(parts) + b'\0' if parts else b''


def set_winsize(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, cols, 0, 0))


def screen_lines(data, cols, rows):
    screen = pyte.Screen(cols, rows)
    stream = pyte.Stream(screen)
    stream.feed(data.decode('utf-8', errors='replace'))
    return screen, [line.rstrip() for line in screen.display]


class FetchProgressTests(unittest.TestCase):
    def setUp(self):
        (ROOT / 'tmp').mkdir(exist_ok=True)
        self.tmp = tempfile.TemporaryDirectory(prefix='fetch-progress-test-', dir=ROOT / 'tmp')
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.home = self.root / 'home'
        self.home.mkdir(mode=0o700)
        self.state = self.root / 'state'
        self.repos = self.root / 'repos'
        self.repos.mkdir()
        self.bin_dir = self.root / 'bin'
        self.bin_dir.mkdir()
        self._write_git_wrapper()
        self.base_env = dict(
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
        for name in ('BASH_ENV', 'ENV', 'NO_COLOR', 'BINIT_PROGRESS'):
            self.base_env.pop(name, None)

    def _write_git_wrapper(self):
        wrapper = self.bin_dir / 'git'
        wrapper.write_text(f"""#!{shutil.which('python3') or '/usr/bin/python3'}
import os
import sys
import time

REAL_GIT = {REAL_GIT!r}
args = sys.argv[1:]
is_fetch = 'fetch' in args
is_main_fetch = is_fetch and any('refs/binit/heads' in arg for arg in args)
has_progress = '--progress' in args
delay = float(os.environ.get('TEST_GIT_DELAY', '0'))
ssh_target = os.environ.get('TEST_GIT_SSH_TARGET', '')
ssh_url = next((arg for arg in args if arg.startswith('ssh://')), None)

if ssh_url and ssh_target and is_fetch:
    if is_main_fetch:
        try:
            with open('/dev/tty', 'wb', buffering=0) as tty:
                tty.write(b'SSH_PROMPT_LINE\\n')
        except OSError:
            pass
        if delay > 0:
            time.sleep(delay)
    args = [ssh_target if arg == ssh_url else arg for arg in args]

if is_main_fetch and delay > 0:
    if has_progress and os.environ.get('TEST_GIT_EMIT_PROGRESS', '1') == '1':
        steps = [
            ('Receiving objects:  25% (1/4), 128.00 KiB | 512.00 KiB/s\\r', delay * 0.35),
            ('Receiving objects:  75% (3/4), 384.00 KiB | 512.00 KiB/s\\r', delay * 0.35),
            ('Receiving objects: 100% (4/4), 512.00 KiB | 512.00 KiB/s, done.\\n', delay * 0.15),
            ('Resolving deltas: 100% (2/2), done.\\n', delay * 0.15),
        ]
        for line, pause in steps:
            sys.stderr.write(line)
            sys.stderr.flush()
            time.sleep(pause)
    else:
        time.sleep(delay)

os.execv(REAL_GIT, [REAL_GIT, *args])
""")
        wrapper.chmod(0o755)

    def make_repo(self, name, body=':\n'):
        repo = self.repos / name
        repo.mkdir(parents=True)
        self._git(repo, 'init', '-q')
        plugin_id = re.sub(r'[^A-Za-z0-9_-]', '-', name)
        (repo / 'plugin.toml').write_text(
            f"schema = 1\nid = '{plugin_id}'\nentry = 'plugin.bash'\nload = 'startup'\n"
        )
        (repo / 'plugin.bash').write_text(body)
        self._git(repo, 'add', '.')
        self._git(
            repo,
            '-c', 'user.name=Fixture',
            '-c', 'user.email=fixture@example.invalid',
            'commit', '-qm', 'initial',
        )
        pin = self._git(repo, 'rev-parse', 'HEAD').stdout.decode().strip()
        return f'file://{repo}', pin

    def commit_change(self, name, body):
        repo = self.repos / name
        (repo / 'plugin.bash').write_text(body)
        self._git(repo, 'add', 'plugin.bash')
        self._git(
            repo,
            '-c', 'user.name=Fixture',
            '-c', 'user.email=fixture@example.invalid',
            'commit', '-qm', 'update',
        )
        return self._git(repo, 'rev-parse', 'HEAD').stdout.decode().strip()

    def _git(self, repo, *args):
        return subprocess.run(
            [REAL_GIT, '-C', str(repo), *args],
            check=True,
            capture_output=True,
            env=self.base_env,
        )

    def declare(self, lines):
        result = subprocess.run(
            [str(BINARY), 'declare', '--state', str(self.state)],
            input=encode_declared(lines),
            capture_output=True,
            env=self.base_env,
            timeout=15,
        )
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))

    def run_pty(self, args, *, cols=80, rows=24, delay=0.45, extra_env=None,
                separate_stderr=False, timeout=20):
        env = dict(self.base_env)
        env['PATH'] = f"{self.bin_dir}:{env.get('PATH', '')}"
        env['TEST_GIT_DELAY'] = str(delay)
        if extra_env:
            for key, value in extra_env.items():
                if value is None:
                    env.pop(key, None)
                else:
                    env[key] = value

        master, slave = pty.openpty()
        set_winsize(slave, rows, cols)
        stderr_pipe = subprocess.PIPE if separate_stderr else slave

        def attach_tty():
            os.setsid()
            fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

        proc = subprocess.Popen(
            [str(BINARY), *args, '--state', str(self.state)],
            stdin=slave,
            stdout=slave,
            stderr=stderr_pipe,
            env=env,
            preexec_fn=attach_tty,
            close_fds=True,
        )
        os.close(slave)

        pty_data = bytearray()
        stderr_data = bytearray()
        deadline = time.monotonic() + timeout
        try:
            readers = [master]
            if separate_stderr and proc.stderr is not None:
                readers.append(proc.stderr.fileno())
            while readers:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    proc.kill()
                    self.fail(f'timed out running {args}: {pty_data!r}')
                ready, _, _ = select.select(readers, [], [], min(0.1, remaining))
                for fd in ready:
                    try:
                        chunk = os.read(fd, 65536)
                    except OSError as error:
                        if error.errno == errno.EIO:
                            chunk = b''
                        else:
                            raise
                    if not chunk:
                        readers.remove(fd)
                    elif fd == master:
                        pty_data.extend(chunk)
                    else:
                        stderr_data.extend(chunk)
            returncode = proc.wait(timeout=5)
        finally:
            os.close(master)
            if separate_stderr and proc.stderr is not None:
                proc.stderr.close()
        return returncode, bytes(pty_data), bytes(stderr_data)

    def test_sync_and_update_finish_with_checkmarks_and_pins(self):
        url_a, pin_a = self.make_repo('alpha')
        url_b, pin_b = self.make_repo('beta')
        url_c, pin_c = self.make_repo('gamma')
        self.declare([[url_a], [url_b], [url_c]])

        code, raw, _ = self.run_pty(['sync'], delay=0.5)
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        self.assertTrue(any(frame in raw for frame in BRAILLE_BYTES), raw)
        self.assertIn('█'.encode(), raw)
        self.assertIn('░'.encode(), raw)
        self.assertTrue('▚'.encode() in raw or '▞'.encode() in raw, raw)
        self.assertIn(b'%', raw)
        self.assertIn(b'\x1b[32m', raw)
        self.assertIn(b'\x1b[36m', raw)

        screen, lines = screen_lines(raw, 80, 24)
        joined = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden, 'cursor should be visible after sync')
        self.assertIn('Fetched 3 plugins', joined)
        for name, pin in (('alpha', pin_a[:7]), ('beta', pin_b[:7]), ('gamma', pin_c[:7])):
            self.assertRegex(joined, rf'✓ {name}\s+{pin}\b')
        self.assertIn('synced 3 plugin lines into', joined)

        new_pin_a = self.commit_change('alpha', 'alpha_v2() { :; }\n')
        code, check_raw, _ = self.run_pty(['update', '--check'], delay=0.45)
        self.assertEqual(code, 0, check_raw.decode(errors='replace'))
        check_screen, check_lines = screen_lines(check_raw, 80, 24)
        check_text = '\n'.join(check_lines)
        self.assertFalse(check_screen.cursor.hidden)
        self.assertIn('Fetched 3 plugins', check_text)
        self.assertRegex(check_text, rf'✓ alpha\s+{new_pin_a[:7]}\b')
        self.assertIn(f'alpha  {pin_a[:12]} -> {new_pin_a[:12]}', check_text)

        code, update_raw, _ = self.run_pty(['update'], delay=0.45)
        self.assertEqual(code, 0, update_raw.decode(errors='replace'))
        update_screen, update_lines = screen_lines(update_raw, 80, 24)
        update_text = '\n'.join(update_lines)
        self.assertFalse(update_screen.cursor.hidden)
        self.assertIn('Fetched 3 plugins', update_text)
        self.assertRegex(update_text, rf'✓ alpha\s+{new_pin_a[:7]}\b')

    def test_failing_source_shows_cross_and_preserves_error_message(self):
        url_ok, pin_ok = self.make_repo('good-plugin')
        missing = f'file://{self.repos / "missing-plugin"}'
        self.declare([[url_ok], [missing]])

        code, raw, _ = self.run_pty(['sync'], delay=0.45, extra_env={'TEST_GIT_EMIT_PROGRESS': '0'})
        self.assertNotEqual(code, 0)
        screen, lines = screen_lines(raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden, 'cursor should be visible after failure')
        self.assertRegex(text, rf'✓ good-plugin\s+{pin_ok[:7]}\b')
        self.assertRegex(text, r'✗ missing-plugin\s+\S')
        raw_text = raw.decode(errors='replace')
        self.assertIn(f'binit: plugin line {missing}: git fetch failed', raw_text)

    def test_disabled_progress_produces_byte_identical_output(self):
        url_a, _ = self.make_repo('plain-alpha')
        self.declare([[url_a]])

        env_pipe = dict(self.base_env)
        env_pipe['PATH'] = f"{self.bin_dir}:{env_pipe.get('PATH', '')}"
        env_pipe['TEST_GIT_DELAY'] = '0.35'
        baseline = subprocess.run(
            [str(BINARY), 'sync', '--state', str(self.state)],
            capture_output=True,
            env=env_pipe,
            timeout=15,
        )
        self.assertEqual(baseline.returncode, 0, baseline.stderr.decode(errors='replace'))
        self.assertEqual(baseline.stderr, b'')
        self.assertNotIn(b'\x1b', baseline.stdout)

        for label, extra, separate in (
            ('BINIT_PROGRESS=0', {'BINIT_PROGRESS': '0'}, False),
            ('TERM=dumb', {'TERM': 'dumb'}, False),
            ('non-terminal stderr', {}, True),
        ):
            with self.subTest(mode=label):
                shutil.rmtree(self.state)
                self.declare([[url_a]])
                code, pty_out, err_out = self.run_pty(
                    ['sync'],
                    delay=0.35,
                    extra_env=extra,
                    separate_stderr=separate,
                )
                self.assertEqual(code, 0, (pty_out + err_out).decode(errors='replace'))
                normalized_out = pty_out.replace(b'\r\n', b'\n')
                self.assertEqual(normalized_out, baseline.stdout, label)
                self.assertEqual(err_out, b'', label)
                for forbidden in (b'\x1b', b'Fetching', b'Fetched', '█'.encode(), '✓'.encode()):
                    self.assertNotIn(forbidden, pty_out + err_out, label)

    def test_no_color_keeps_layout_and_emits_no_sgr_codes(self):
        url_a, pin_a = self.make_repo('nocolor-one')
        url_b, pin_b = self.make_repo('nocolor-two')
        self.declare([[url_a], [url_b]])

        code, raw, _ = self.run_pty(['sync'], delay=0.45, extra_env={'NO_COLOR': '1'})
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        self.assertIsNone(SGR_PATTERN.search(raw), f'unexpected SGR code in {raw!r}')
        self.assertIn('█'.encode(), raw)
        screen, lines = screen_lines(raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('Fetched 2 plugins', text)
        self.assertRegex(text, rf'✓ nocolor-one\s+{pin_a[:7]}\b')
        self.assertRegex(text, rf'✓ nocolor-two\s+{pin_b[:7]}\b')

    def test_ctrl_c_and_sigterm_restore_cursor(self):
        url_a, _ = self.make_repo('slow-interrupt')
        for mode in ('ctrl-c', 'sigterm'):
            with self.subTest(mode=mode):
                if self.state.exists():
                    shutil.rmtree(self.state)
                self.declare([[url_a]])
                env = dict(self.base_env)
                env['PATH'] = f"{self.bin_dir}:{env.get('PATH', '')}"
                env['TEST_GIT_DELAY'] = '4.0'

                master, slave = pty.openpty()
                set_winsize(slave, 24, 80)

                def attach_tty():
                    os.setsid()
                    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

                proc = subprocess.Popen(
                    [str(BINARY), 'sync', '--state', str(self.state)],
                    stdin=slave,
                    stdout=slave,
                    stderr=slave,
                    env=env,
                    preexec_fn=attach_tty,
                    close_fds=True,
                )
                os.close(slave)
                raw = bytearray()
                sent = False
                deadline = time.monotonic() + 10
                try:
                    while time.monotonic() < deadline:
                        if select.select([master], [], [], 0.05)[0]:
                            try:
                                chunk = os.read(master, 65536)
                            except OSError as error:
                                if error.errno == errno.EIO:
                                    break
                                raise
                            if not chunk:
                                break
                            raw.extend(chunk)
                            if not sent and b'\x1b[?25l' in raw:
                                if mode == 'ctrl-c':
                                    os.write(master, b'\x03')
                                else:
                                    os.kill(proc.pid, signal.SIGTERM)
                                sent = True
                        elif proc.poll() is not None:
                            break
                    returncode = proc.wait(timeout=5)
                finally:
                    os.close(master)

                self.assertTrue(sent, f'progress never hid cursor: {raw!r}')
                self.assertNotEqual(returncode, 0)
                self.assertGreater(
                    raw.rfind(b'\x1b[?25h'),
                    raw.rfind(b'\x1b[?25l'),
                    f'cursor not restored after {mode}: {raw!r}',
                )
                screen, _ = screen_lines(bytes(raw), 80, 24)
                self.assertFalse(screen.cursor.hidden, f'cursor stayed hidden after {mode}')

    def test_narrow_50_cols_and_short_6_rows_stay_readable(self):
        # Narrow: 50 columns drops the bar while keeping spinner, name and percentage.
        url_long, pin_long = self.make_repo('very-long-plugin-repository-name')
        url_short, pin_short = self.make_repo('short-one')
        self.declare([[url_long], [url_short]])

        code, raw, _ = self.run_pty(['sync'], cols=50, rows=24, delay=0.45)
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        self.assertNotIn('█'.encode(), raw, '50-column terminal should omit the 24-cell bar')
        self.assertIn(b'%', raw)
        screen, lines = screen_lines(raw, 50, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('Fetched 2 plugins', text)
        self.assertIn(pin_long[:7], text)
        self.assertIn(pin_short[:7], text)

        # Short: 6 rows clamps active animation to running rows + `+N queued`.
        shutil.rmtree(self.state)
        repos = [self.make_repo(f'plugin-{index}') for index in range(1, 7)]
        self.declare([[url] for url, _ in repos])

        code, short_raw, _ = self.run_pty(['sync', '--jobs', '2'], cols=80, rows=6, delay=0.35)
        self.assertEqual(code, 0, short_raw.decode(errors='replace'))
        self.assertRegex(short_raw.decode(errors='replace'), r'\+\d+ queued')
        short_screen, short_lines = screen_lines(short_raw, 80, 6)
        short_text = '\n'.join(short_lines)
        self.assertFalse(short_screen.cursor.hidden)
        self.assertIn('✓', short_text)
        self.assertIn('synced 6 plugin lines into', short_text)

    def test_ssh_lock_pauses_drawing_and_resumes(self):
        url_one, pin_one = self.make_repo('local-one')
        url_two, pin_two = self.make_repo('local-two')
        ssh_fixture, pin_ssh = self.make_repo('ssh-backed')
        ssh_url = 'ssh://git@example.invalid/owner/ssh-backed.git'
        self.declare([[url_one], [url_two], [ssh_url]])

        code, raw, _ = self.run_pty(
            ['sync', '--jobs', '2'],
            delay=0.35,
            extra_env={'TEST_GIT_SSH_TARGET': ssh_fixture},
        )
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        self.assertIn(b'SSH_PROMPT_LINE', raw)
        prompt_at = raw.index(b'SSH_PROMPT_LINE')
        before_prompt = raw[:prompt_at]
        self.assertIn(b'\x1b[?25l', before_prompt, 'progress should have drawn before SSH started')
        self.assertGreater(
            before_prompt.rfind(b'\x1b[?25h'),
            before_prompt.rfind(b'\x1b[?25l'),
            'cursor should be visible while SSH holds the lock',
        )
        self.assertIn(b'\x1b[J', before_prompt, 'drawn region should clear before SSH prompt')
        screen, lines = screen_lines(raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('SSH_PROMPT_LINE', text)
        self.assertIn(pin_one[:7], text)
        self.assertIn(pin_two[:7], text)
        self.assertIn(pin_ssh[:7], text)


if __name__ == '__main__':
    unittest.main()
