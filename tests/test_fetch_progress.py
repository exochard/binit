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
CSI_PATTERN = re.compile(rb'\x1b\[[0-9;?]*[A-Za-z]')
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
        self.pids = self.root / 'git-pids'
        self.argv_log = self.root / 'git-fetch-argv'
        self.addCleanup(self._stop_leftover_git)
        self.base_env = dict(
            os.environ,
            TEST_GIT_PIDS=str(self.pids),
            TEST_GIT_ARGV_LOG=str(self.argv_log),
            HOME=str(self.home),
            XDG_DATA_HOME=str(self.home / '.local/share'),
            XDG_CONFIG_HOME=str(self.home / '.config'),
            XDG_CACHE_HOME=str(self.home / '.cache'),
            BINIT_STATE=str(self.state),
            TERM='xterm-256color',
            # Rows use UTF-8 marks only in a UTF-8 locale; tests that want ASCII set LC_ALL=C.
            LC_ALL='C.UTF-8',
            INPUTRC='/dev/null',
            HISTFILE='/dev/null',
            GIT_CONFIG_NOSYSTEM='1',
            GIT_CONFIG_GLOBAL='/dev/null',
        )
        for name in ('BASH_ENV', 'ENV', 'NO_COLOR', 'BINIT_PROGRESS', 'BINIT_REDUCED_MOTION'):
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
fail_match = os.environ.get('TEST_GIT_FAIL_MATCH', '')
fail = is_main_fetch and fail_match and any(fail_match in arg for arg in args)

with open(os.environ['TEST_GIT_PIDS'], 'a') as pids:
    pids.write(f'{{os.getpid()}}\\n')
if is_main_fetch:
    with open(os.environ['TEST_GIT_ARGV_LOG'], 'a') as log:
        log.write(' '.join(args) + '\\n')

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

if fail:
    # A transfer that breaks after the meters started.
    sys.stderr.write('fatal: early EOF\\n')
    sys.exit(128)

os.execv(REAL_GIT, [REAL_GIT, *args])
""")
        wrapper.chmod(0o755)

    def _stop_leftover_git(self):
        """Stop wrapped git commands that outlived an interrupted binit."""
        if not self.pids.exists():
            return
        marker = f'TEST_GIT_PIDS={self.pids}'.encode()
        for line in self.pids.read_text().split():
            try:
                environ = Path(f'/proc/{line}/environ').read_bytes()
            except OSError:
                continue
            # A recorded PID may have exited and been reused; only signal
            # processes that still carry this test's environment.
            if marker in environ.split(b'\0'):
                try:
                    os.kill(int(line), signal.SIGKILL)
                except ProcessLookupError:
                    pass

    def fetch_argv(self):
        """Arguments of each main fetch since the last call."""
        if not self.argv_log.exists():
            return []
        lines = self.argv_log.read_text().splitlines()
        self.argv_log.unlink()
        return [line.split() for line in lines]

    def make_local_plugin(self, name, body=':\n'):
        plugin = self.root / 'local' / name
        plugin.mkdir(parents=True, exist_ok=True)
        plugin_id = re.sub(r'[^A-Za-z0-9_-]', '-', name)
        (plugin / 'plugin.toml').write_text(
            f"schema = 1\nid = '{plugin_id}'\nentry = 'plugin.bash'\nload = 'startup'\n"
        )
        (plugin / 'plugin.bash').write_text(body)
        return str(plugin)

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
        self.assertNotIn('syncing', joined, 'a live frame was left on screen')
        self.assertEqual(joined.count('synced 3 plugins'), 1, joined)
        for name, pin in (('alpha', pin_a[:7]), ('beta', pin_b[:7]), ('gamma', pin_c[:7])):
            self.assertRegex(joined, rf'✓ {name}\s+{pin}\b')
        self.assertIn('\n  snapshot ', joined)
        self.assertNotIn('✓ synced', joined)
        fetches = self.fetch_argv()
        self.assertEqual(len(fetches), 3, fetches)
        for argv in fetches:
            self.assertIn('--progress', argv)
            self.assertNotIn('--quiet', argv)

        new_pin_a = self.commit_change('alpha', 'alpha_v2() { :; }\n')
        code, check_raw, _ = self.run_pty(['update', '--check'], delay=0.45)
        self.assertEqual(code, 0, check_raw.decode(errors='replace'))
        check_screen, check_lines = screen_lines(check_raw, 80, 24)
        check_text = '\n'.join(check_lines)
        self.assertFalse(check_screen.cursor.hidden)
        self.assertIn('checked 3 plugins', check_text)
        self.assertRegex(check_text, rf'✓ alpha\s+{new_pin_a[:7]}\b')
        self.assertRegex(check_text, rf'alpha\s+{pin_a[:7]} -> {new_pin_a[:7]}')

        code, update_raw, _ = self.run_pty(['update'], delay=0.45)
        self.assertEqual(code, 0, update_raw.decode(errors='replace'))
        update_screen, update_lines = screen_lines(update_raw, 80, 24)
        update_text = '\n'.join(update_lines)
        self.assertFalse(update_screen.cursor.hidden)
        self.assertIn('updated 3 plugins', update_text)
        self.assertRegex(update_text, rf'✓ alpha\s+{new_pin_a[:7]}\b')

    def test_failing_source_shows_cross_and_reason(self):
        url_ok, pin_ok = self.make_repo('good-plugin')
        missing = f'file://{self.repos / "missing-plugin"}'
        self.declare([[url_ok], [missing]])

        code, raw, _ = self.run_pty(['sync'], cols=200, delay=0.45, extra_env={'LC_ALL': 'C'})
        self.assertNotEqual(code, 0)
        screen, lines = screen_lines(raw, 200, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden, 'cursor should be visible after failure')
        self.assertTrue(raw.isascii(), raw)
        self.assertIn('sync stopped  0 of 2 done - 1 failed', text)
        self.assertRegex(text, rf'- good-plugin\s+{pin_ok[:7]}\s+fetched')
        self.assertRegex(text, r'x missing-plugin\s+failed\s+.*does not appear to be a git repository')
        self.assertIn(f'binit: plugin line {missing}: git fetch failed', text.replace('\n', ''))

    def test_failure_after_progress_keeps_the_plain_error_message(self):
        url, _ = self.make_repo('broken-plugin')
        self.declare([[url]])
        expected = f'binit: plugin line {url}: git fetch failed (exit status: 128): fatal: early EOF'
        fail = {'LC_ALL': 'C', 'TEST_GIT_FAIL_MATCH': 'broken-plugin'}

        code, raw, _ = self.run_pty(['sync'], cols=200, delay=0.45, extra_env=fail)
        self.assertNotEqual(code, 0)
        self.assertTrue(raw.isascii(), raw)
        self.assertRegex(SGR_PATTERN.sub(b'', raw), rb'broken-plugin +fetching +#+\.+ +\d+%',
                         'the meters should have drawn before the failure')
        screen, lines = screen_lines(raw, 200, 24)
        self.assertRegex('\n'.join(lines), r'x broken-plugin\s+failed\s+early EOF')
        errors = [
            line for line in CSI_PATTERN.sub(b'', raw).decode(errors='replace').splitlines()
            if line.startswith('binit: plugin line')
        ]
        self.assertEqual(errors, [expected])

        shutil.rmtree(self.state)
        self.declare([[url]])
        env = dict(self.base_env, TEST_GIT_DELAY='0.45', **fail)
        env['PATH'] = f"{self.bin_dir}:{env.get('PATH', '')}"
        piped = subprocess.run(
            [str(BINARY), 'sync', '--state', str(self.state)],
            capture_output=True,
            env=env,
            timeout=20,
        )
        self.assertNotEqual(piped.returncode, 0)
        self.assertEqual(piped.stderr.decode(errors='replace').splitlines(), [expected])

    def test_disabled_progress_produces_byte_identical_output(self):
        url_a, _ = self.make_repo('plain-alpha')
        local_a = self.make_local_plugin('plain-local')
        self.declare([[url_a], [local_a]])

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
        self.assert_quiet_fetches('pipe')

        # stdout is a terminal in every case below, so colour on it is allowed
        # except under TERM=dumb. Animation (cursor moves, bars, spinners) is not.
        for label, extra, separate in (
            ('BINIT_PROGRESS=0', {'BINIT_PROGRESS': '0'}, False),
            ('TERM=dumb', {'TERM': 'dumb'}, False),
            ('non-terminal stderr', {}, True),
        ):
            with self.subTest(mode=label):
                shutil.rmtree(self.state)
                self.declare([[url_a], [local_a]])
                code, pty_out, err_out = self.run_pty(
                    ['sync'],
                    delay=0.35,
                    extra_env=extra,
                    separate_stderr=separate,
                )
                self.assertEqual(code, 0, (pty_out + err_out).decode(errors='replace'))
                normalized_out = pty_out.replace(b'\r\n', b'\n')
                self.assertEqual(SGR_PATTERN.sub(b'', normalized_out), baseline.stdout, label)
                self.assertEqual(err_out, b'', label)
                if extra.get('TERM') == 'dumb':
                    self.assertNotIn(b'\x1b', pty_out, label)
                self.assertNotIn(b'\x1b', SGR_PATTERN.sub(b'', pty_out + err_out), label)
                for forbidden in (
                    b'syncing', b'updating', b'sync stopped',
                    '█'.encode(), *BRAILLE_BYTES,
                ):
                    self.assertNotIn(forbidden, pty_out + err_out, label)
                self.assert_quiet_fetches(label)

    def assert_quiet_fetches(self, label):
        fetches = self.fetch_argv()
        self.assertEqual(len(fetches), 1, (label, fetches))
        self.assertIn('--quiet', fetches[0], label)
        self.assertNotIn('--progress', fetches[0], label)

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
        self.assertIn('synced 2 plugins', text)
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
                screen, lines = screen_lines(bytes(raw), 80, 24)
                self.assertFalse(screen.cursor.hidden, f'cursor stayed hidden after {mode}')
                # One plain line replaces the live rows.
                text = '\n'.join(lines)
                self.assertIn('sync stopped', text, mode)
                self.assertNotIn('syncing', text, mode)
                self.assertNotIn('%', text, mode)
                self.assertFalse(any(ch in text for ch in '⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏▸'), text)

    def test_reduced_motion_draws_fixed_marks_and_no_moving_bar(self):
        url_a, pin_a = self.make_repo('still-one')
        url_b, pin_b = self.make_repo('still-two')
        self.declare([[url_a], [url_b]])

        code, raw, _ = self.run_pty(
            ['sync'], delay=0.6, extra_env={'BINIT_REDUCED_MOTION': '1'},
        )
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        self.assertIn('▸'.encode(), raw)
        for moving in (*BRAILLE_BYTES, '▚'.encode(), '▞'.encode()):
            self.assertNotIn(moving, raw)
        screen, lines = screen_lines(raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertNotIn('syncing', text, 'a live frame was left on screen')
        self.assertIn('synced 2 plugins', text)
        self.assertRegex(text, rf'✓ still-one\s+{pin_a[:7]}\s+synced')
        self.assertRegex(text, rf'✓ still-two\s+{pin_b[:7]}\s+synced')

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
        self.assertNotIn('syncing', text, 'a live frame was left on screen')
        self.assertEqual(text.count('synced 2 plugins'), 1, text)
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
        self.assertNotIn('syncing', short_text, 'a live frame was left on screen')
        self.assertIn('\n  snapshot ', short_text)
        self.assertNotIn('✓ synced', short_text)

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

    def test_all_local_update_shows_rows_without_repeating_status_lines(self):
        one = self.make_local_plugin('local-one', 'one_fn() { :; }\n')
        two = self.make_local_plugin('local-two', 'two_fn() { :; }\n')
        self.declare([[one], [two]])

        code, sync_raw, _ = self.run_pty(['sync'], delay=0)
        self.assertEqual(code, 0, sync_raw.decode(errors='replace'))
        _, sync_lines = screen_lines(sync_raw, 80, 24)
        sync_text = '\n'.join(sync_lines)
        self.assertIn('synced 2 plugins', sync_text)
        self.assertRegex(sync_text, r'✓ local-one\s+local\s+synced')
        self.assertRegex(sync_text, r'✓ local-two\s+local\s+synced')

        # Edit one local plugin so one refreshes and one stays unchanged.
        (Path(one) / 'plugin.bash').write_text('one_fn() { echo v2; }\n')
        code, upd_raw, _ = self.run_pty(['update'], delay=0)
        self.assertEqual(code, 0, upd_raw.decode(errors='replace'))
        screen, lines = screen_lines(upd_raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('updated 2 plugins', text)
        self.assertRegex(text, r'✓ local-one\s+local\s+refreshed')
        self.assertRegex(text, r'✓ local-two\s+local\s+unchanged')
        # Per-plugin lines must appear only once (inside the rows), not repeated below.
        self.assertEqual(text.count('local-one'), 1, text)
        self.assertEqual(text.count('local-two'), 1, text)
        self.assertIn('\n  snapshot ', text)
        self.assertNotIn('✓ updated', text)

    def test_mixed_local_and_git_keeps_declaration_order_and_shared_remote(self):
        local_first = self.make_local_plugin('first-local')
        shared_url, shared_pin = self.make_repo('shared-repo')
        local_last = self.make_local_plugin('last-local')
        self.declare([
            [local_first],
            [shared_url, 'id=shared-one', 'files=plugin.bash'],
            [local_last],
            [shared_url, 'id=shared-two', 'files=plugin.bash'],
        ])

        code, raw, _ = self.run_pty(['sync'], delay=0.45)
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        screen, lines = screen_lines(raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('synced 4 plugins', text)
        positions = [text.index(name) for name in ('first-local', 'shared-one', 'last-local', 'shared-two')]
        self.assertEqual(positions, sorted(positions), text)
        self.assertRegex(text, rf'✓ shared-one\s+{shared_pin[:7]}\b')
        self.assertRegex(text, rf'✓ shared-two\s+{shared_pin[:7]}\b')
        # Both rows sharing one remote should have shown progress bars during fetch.
        decoded = raw.decode(errors='replace')
        self.assertRegex(decoded, r'shared-one\s+.*█')
        self.assertRegex(decoded, r'shared-two\s+.*█')

    def test_local_atpull_hook_pauses_progress_and_resumes(self):
        hooked = self.make_local_plugin('hooked-local')
        other = self.make_local_plugin('other-local')
        self.declare([
            [hooked, 'atpull=sleep 0.15; printf "HOOK_OUTPUT_LINE\\n"'],
            [other],
        ])
        code, sync_raw, _ = self.run_pty(['sync'], delay=0)
        self.assertEqual(code, 0, sync_raw.decode(errors='replace'))

        code, upd_raw, _ = self.run_pty(['update'], delay=0)
        self.assertEqual(code, 0, upd_raw.decode(errors='replace'))
        self.assertIn(b'HOOK_OUTPUT_LINE', upd_raw)
        hook_at = upd_raw.index(b'HOOK_OUTPUT_LINE')
        before_hook = upd_raw[:hook_at]
        if b'\x1b[?25l' in before_hook:
            self.assertGreater(
                before_hook.rfind(b'\x1b[?25h'),
                before_hook.rfind(b'\x1b[?25l'),
                'cursor should be visible while atpull hook runs',
            )
            self.assertIn(b'\x1b[J', before_hook, 'drawn region should clear before hook output')
        screen, lines = screen_lines(upd_raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('HOOK_OUTPUT_LINE', text)
        self.assertIn('updated 2 plugins', text)
        self.assertRegex(text, r'✓ hooked-local\s+local\s+')
        self.assertRegex(text, r'✓ other-local\s+local\s+')

    def test_noop_sync_draws_rows_in_tty_and_stays_silent_in_pipe(self):
        local_one = self.make_local_plugin('steady-one')
        local_two = self.make_local_plugin('steady-two')
        self.declare([[local_one], [local_two]])

        first = subprocess.run(
            [str(BINARY), 'sync', '--state', str(self.state)],
            capture_output=True,
            env=self.base_env,
            timeout=15,
        )
        self.assertEqual(first.returncode, 0, first.stderr.decode(errors='replace'))

        # No-op sync in pipe stays completely silent.
        piped = subprocess.run(
            [str(BINARY), 'sync', '--state', str(self.state)],
            capture_output=True,
            env=self.base_env,
            timeout=15,
        )
        self.assertEqual(piped.returncode, 0, piped.stderr.decode(errors='replace'))
        self.assertEqual(piped.stdout, b'')
        self.assertEqual(piped.stderr, b'')

        # No-op sync in a TTY still renders the finished rows.
        code, raw, _ = self.run_pty(['sync'], delay=0)
        self.assertEqual(code, 0, raw.decode(errors='replace'))
        screen, lines = screen_lines(raw, 80, 24)
        text = '\n'.join(lines)
        self.assertFalse(screen.cursor.hidden)
        self.assertIn('synced 2 plugins', text)
        self.assertRegex(text, r'✓ steady-one\s+local\s+unchanged')
        self.assertRegex(text, r'✓ steady-two\s+local\s+unchanged')


if __name__ == '__main__':
    unittest.main()
