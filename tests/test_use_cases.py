"""Use cases typed into a real terminal, checked by what the screen shows.

Each case runs in every setup it names, at three typing speeds. Set
BINIT_USE_CASE_REPEATS to run each combination several times; one failure
fails the case.
"""
import fcntl
import os
import re
import shutil
import signal
import struct
import tempfile
import termios
import unittest
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import pyte
from test_completion import Session

# tmux asks for the cursor position with the private form of the query, which pyte does not take. pyte also
# answers the secondary device attributes query (CSI > c) as a primary one, which tmux passes to the shell as
# typed keys; neither Bash nor Binit asks for device attributes, so none are answered. A terminal that does
# not answer tmux's queries makes tmux hold a lone Esc until the next key, so the tmux cases leave Esc timing
# to a real terminal.
_report_device_status = pyte.Screen.report_device_status
pyte.Screen.report_device_status = lambda self, mode, private=False: _report_device_status(self, mode)
pyte.Screen.report_device_attributes = lambda self, *args, **kwargs: None

PROMPT = 'READY> '
REPEATS = int(os.environ.get('BINIT_USE_CASE_REPEATS', '1'))
SPEEDS = {'burst': None, 'typed': .03, 'slow': .2}

# A setup like many real ones: vi mode, a two-line colored prompt built by a PROMPT_COMMAND array, a
# DEBUG trap such as bash-preexec installs for atuin, key bindings such as fzf adds, and a long history.
DENSE = r'''
bind 'set completion-ignore-case on'
bind 'set show-all-if-ambiguous on'
bind 'set menu-complete-display-prefix on'
bind 'set keyseq-timeout 50'
HISTCONTROL=ignoreboth:erasedups
__dense_status() { __dense_last=$?; }
__dense_prompt() { PS1='\[\e[36m\]\w \[\e[90m\][main ?1]\[\e[0m\]\n\[\e[37m\]❯\[\e[0m\] READY> '; }
__dense_seen=()
__dense_preexec() { [[ $BASH_COMMAND == __dense_* || $BASH_COMMAND == 'history -a' ]] || __dense_seen+=("$BASH_COMMAND"); }
trap '__dense_preexec' DEBUG
PROMPT_COMMAND=(__dense_status 'history -a' __dense_prompt)
bind -m vi-insert -x '"\C-t": :'
bind -m vi-insert -x '"\ec": :'
'''

# Tools many shells load, each with a private home and without the user's own settings for them.
TOOLS = r'''
export HOME=$PWD XDG_CONFIG_HOME=$PWD/.config XDG_DATA_HOME=$PWD/.local/share XDG_STATE_HOME=$PWD/.local/state
unset ${!FZF_@} ${!ATUIN_@} ${!_ZO_@}
mkdir -p "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" sub/inner
eval "$(fzf --bash)"
eval "$(zoxide init bash)"
eval "$(direnv hook bash)"
eval "$(atuin init bash --disable-up-arrow --disable-ctrl-r)"
'''
TOOL_COMMANDS = ('fzf', 'zoxide', 'direnv', 'atuin')

# bash-completion as most distributions ship it, loading each command's completion on first use.
BASH_COMPLETION = ('export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1\n'
                   '. /usr/share/bash-completion/bash_completion\n')

# The same shell run again inside tmux, with a private server and a 10 ms escape time.
TMUX_RC = r'''
if [[ -z ${TMUX-} ]]; then
    printf '%s\n' 'set -g default-terminal tmux-256color' 'set -s escape-time 10' 'set -g status off' > tmux.conf
    export TMUX_TMPDIR=$PWD
    exec tmux -f "$PWD/tmux.conf" new-session "$BASH --noprofile --rcfile '$PWD/rc' -i"
fi
'''

SETUPS = {
    'emacs': dict(mode='emacs', extra='', ready=PROMPT),
    'vi': dict(mode='vi', extra='', ready=PROMPT),
    'dense': dict(mode='vi', extra=None, ready='❯ ' + PROMPT),
    'tools': dict(mode='vi', extra=TOOLS, ready=PROMPT),
}
SUGGESTIONS = 'binit_complete editor suggestions on\n'
HIGHLIGHTING = 'binit_complete editor highlighting on\n'
HIGHLIGHT_BUILD = os.environ.get('BINIT_EXPECT_HIGHLIGHT') == '1'


@dataclass
class Cell:
    char: str
    fg: str
    bold: bool
    italics: bool
    underscore: bool


class View:
    """The input rows as the user sees them: the typed text and the ghost text after the cursor."""

    def __init__(self, session):
        self.session = session
        screen = session.screen
        self.row = screen.cursor.y
        self.column = screen.cursor.x
        line = screen.buffer[self.row]
        self.cells = [Cell(line[x].data, line[x].fg, line[x].bold, line[x].italics, line[x].underscore)
                      for x in range(screen.columns)]

    @property
    def ghost(self):
        """Dim italic text right of the cursor, as the suggestion overlay draws it."""
        text = []
        for cell in self.cells[self.column:]:
            if not cell.italics:
                break
            text.append(cell.char)
        return ''.join(text)

    @property
    def text(self):
        return ''.join(cell.char for cell in self.cells).rstrip()

    def style(self, word):
        """The foreground and bold flag of the first cell of `word` on the cursor row."""
        at = self.text.find(word)
        if at < 0:
            raise AssertionError(f'{word!r} not on the row {self.text!r}')
        return self.cells[at].fg, self.cells[at].bold


@dataclass
class Case:
    """Steps of (keys, check); each check runs once the screen settles after its keys."""
    id: str
    steps: list
    rc: str = ''
    setups: tuple = ('emacs', 'vi', 'dense')
    highlight: bool = False
    suggestions: bool = True
    framework: bool = False
    rows: int = 24
    columns: int = 80
    ready: str = ''  # what the prompt row starts with, when not the setup's
    plugin: dict = field(default_factory=dict)  # files of one more plugin, loaded after the setup


def dense_rc():
    return DENSE + history_file([f'make target-{i}' for i in range(20000)])


def history_file(lines):
    """Readline history loaded at startup, newest last."""
    body = ''.join(f'{line}\n' for line in lines)
    return f"HISTSIZE=200000\n__use_case_history=$(mktemp)\ncat > \"$__use_case_history\" <<'EOF'\n{body}EOF\n" \
           'history -r "$__use_case_history"; rm -f "$__use_case_history"\n'


def expect_ghost(text):
    def check(view):
        if view.ghost != text:
            raise AssertionError(f'ghost text {view.ghost!r}, expected {text!r}\nrow: {view.text!r}')
    return check


def no_ghost(view):
    if view.ghost:
        raise AssertionError(f'unexpected ghost text {view.ghost!r}\nrow: {view.text!r}')


# A check that something does not appear waits first: a suggestion or a name check can arrive late.
no_ghost.negative = True


def styles(pairs):
    """Pairs of (text on the cursor row, its expected foreground color)."""
    def check(view):
        for word, want in pairs:
            fg, _ = view.style(word)
            if fg != want:
                raise AssertionError(f'{word!r} is {fg}, expected {want}\nrow: {view.text!r}')
    return check


def ghost_shape(start, end):
    """The ghost text starts with `start` and ends with `end` at the right margin."""
    def check(view):
        if not view.ghost.startswith(start) or not view.ghost.endswith(end):
            raise AssertionError(f'ghost text {view.ghost!r}, expected {start!r}...{end!r}\nrow: {view.text!r}')
    return check


def screen_lacks(text):
    def check(view):
        if text in view.session.text:
            raise AssertionError(f'{text!r} still on the screen:\n{view.session.text}')
    check.negative = True
    return check


def after(seconds, check):
    """Waits before checking, for something that happens later on its own."""
    def delayed(view):
        view.session.pump(seconds)
        check(type(view)(view.session))
    return delayed


def underlined(*pairs):
    """Pairs of (word, whether its first cell is underlined)."""
    expected = list(zip(pairs[::2], pairs[1::2]))
    def check(view):
        for word, want in expected:
            at = view.text.find(word)
            if at < 0 or view.cells[at].underscore != want:
                raise AssertionError(f'{word!r} underline should be {want}\nrow: {view.text!r}')
    return check


def line_is(text):
    """Readline's line buffer is `text` exactly, trailing spaces included."""
    def check(view):
        typed = view.session.capture()[1]
        if typed != text:
            raise AssertionError(f'line {typed!r}, expected {text!r}\nscreen:\n{view.session.text}')
    return check


def menu_shows(*items):
    def check(view):
        screen = view.session.text
        missing = [item for item in items if item not in screen]
        if missing or '▸' not in screen:
            raise AssertionError(f'menu without {missing}:\n{screen}')
    return check


def append_history(*lines):
    """Another shell appending to HISTFILE, as `history -a` does."""
    def act(session):
        with open(session.directory / 'shared-history', 'a') as stream:
            stream.write(''.join(f'{line}\n' for line in lines))
    return act


def fzf_open(view):
    """fzf's finder is on the screen, showing its match count."""
    if not re.search(r'\b\d+/\d+\b', view.session.text) or '>' not in view.session.text:
        raise AssertionError(f'fzf is not open:\n{view.session.text}')


def file_has(name, text):
    def check(view):
        path = view.session.directory / name
        found = path.read_text(errors='replace') if path.exists() else ''
        if text not in found:
            raise AssertionError(f'{text!r} not in {name}: {found[-500:]!r}')
    return check


def rewrite_history(*lines):
    """Another shell rewriting HISTFILE, as `history -c; history -w` does: Bash writes a new file and renames it."""
    def act(session):
        target = session.directory / 'shared-history'
        (session.directory / 'shared-history.new').write_text(''.join(f'{line}\n' for line in lines))
        (session.directory / 'shared-history.new').replace(target)
    return act


SHARED = "HISTFILE=$PWD/shared-history\n: > \"$HISTFILE\"\n"


def screen_has(text):
    def check(view):
        if text not in view.session.text:
            raise AssertionError(f'{text!r} not on the screen:\n{view.session.text}')
    return check


def row_ends_with(text):
    """The cursor row, before the ghost text, ends with the typed `text`."""
    def check(view):
        typed = view.text[:view.column]
        if not typed.endswith(text):
            raise AssertionError(f'row {view.text!r}, expected the typed text to end with {text!r}')
    return check


def screen_styles(pairs):
    """Pairs of (text on the input rows, the foreground of its first cell), for wrapped lines.

    The search starts after the last prompt marker: the directory row of a two-line prompt can hold
    any text, such as `-l` in a temporary directory name."""
    def check(view):
        screen = view.session.screen
        rows = [''.join(screen.buffer[y][x].data for x in range(screen.columns)) for y in range(screen.lines)]
        top = max((y for y, row in enumerate(rows) if PROMPT in row), default=0)
        for word, want in pairs:
            for y in range(top, screen.lines):
                row = rows[y]
                at = row.find(word, row.find(PROMPT) + len(PROMPT) if y == top and PROMPT in row else 0)
                if at >= 0:
                    if screen.buffer[y][at].fg != want:
                        raise AssertionError(f'{word!r} is {screen.buffer[y][at].fg}, expected {want}\n{view.session.text}')
                    break
            else:
                raise AssertionError(f'{word!r} not on the screen:\n{view.session.text}')
    return check


def italic(word):
    def check(view):
        at = view.text.find(word)
        if at < 0 or not all(cell.italics for cell in view.cells[at:at + len(word)]):
            raise AssertionError(f'{word!r} is not italic on the row {view.text!r}')
    return check


def resize(rows, columns):
    """The terminal window changes size, as a window manager or tmux does."""
    def act(session):
        session.screen.resize(rows, columns)
        fcntl.ioctl(session.terminal.fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, columns, 0, 0))
        os.kill(session.terminal.pid, signal.SIGWINCH)
    return act


def all_of(*checks):
    def check(view):
        for each in checks:
            each(view)
    return check


def report_says(*lines, command=False):
    """The editor report, written by the last step to report.txt, holds each line."""
    def check(view):
        directory = view.session.directory
        path = directory / 'report.txt'
        if command and path.exists():
            # binit editor report prints the path of the file it wrote.
            path = directory / path.read_text().strip()
        if not path.is_file():
            raise AssertionError(f'no report at {path}')
        text = path.read_text()
        for line in lines:
            if line not in text:
                raise AssertionError(f'{line!r} not in the report:\n{text}')
    return check


CASES = [
    Case('SG1 a match older than the newest 1000 entries',
         rc=history_file(['git status'] + [f'echo filler {i}' for i in range(3000)]),
         steps=[('git st', expect_ghost('atus'))]),
    Case('SG2 an undisplayable newer entry does not hide an older match',
         rc=history_file(['git status', 'git st' + 'x' * 1100, "git st\x01ash"]),
         steps=[('git st', expect_ghost('atus'))]),
    Case('SG3 the ghost text matches the line after every key, forward and back',
         rc=history_file(['git status --short', 'grep -rn TODO src']),
         steps=[(key, expect_ghost(ghost)) for key, ghost in (
             ('g', 'rep -rn TODO src'), ('i', 't status --short'), ('t', ' status --short'), (' ', 'status --short'),
             ('s', 'tatus --short'), ('\x7f', 'status --short'), ('\x7f', ' status --short'), ('\x7f', 't status --short'),
             ('\x7f', 'rep -rn TODO src'), ('r', 'ep -rn TODO src'))]),
    Case('SG8 Ctrl-Right accepts one word and Right the rest, with fzf and atuin keys loaded too',
         setups=('emacs', 'vi', 'tools'), rc=history_file(['git status --short']),
         steps=[('git st', expect_ghost('atus --short')), ('\x1b[1;5C', line_is('git status')),
                ('', expect_ghost(' --short')), ('\x1b[C', line_is('git status --short'))]),
    Case('SG15 a first prompt line that changes width, even past the margin, leaves ghost text and colors in place',
         highlight=True, setups=('emacs', 'vi'),
         rc=history_file(['git status']) + "__w=0\nPROMPT_COMMAND+=('__w=$(( (__w + 1) % 3 )); "
            "PS1=\"\\[\\e[36m\\]$(printf %$(( 1 + __w * 55 ))s x)\\[\\e[0m\\]\\nREADY> \"')\n",
         steps=[('git st', all_of(expect_ghost('atus'), styles([('git', 'cyan')]))), ('\x03', None),
                ('git st', all_of(expect_ghost('atus'), styles([('git', 'cyan')]))), ('\x03', None),
                ('git st', all_of(expect_ghost('atus'), styles([('git', 'cyan')])))]),
    Case('SG4 the ghost text follows a longer and then a shorter prefix',
         rc=history_file(['git status', 'git stash list']),
         steps=[('git sta', expect_ghost('sh list')), ('t', expect_ghost('us')), ('\x7f\x7f', expect_ghost('ash list'))]),
    Case('SG4b an entry edited while browsing history is matched after returning to the line',
         rc=history_file(['git status', 'ls']),
         steps=[('gi', expect_ghost('t status')), ('\x1b[A', None), ('\x15git stash\x1b[A', None),
                ('\x1b[B\x1b[B', expect_ghost('t stash')), ('t st', expect_ghost('ash'))]),
    Case('SG7 a command run in this shell matches at the next prompt',
         steps=[('echo zeb', no_ghost), ('\x15echo zebra\r', None), ('echo zeb', expect_ghost('ra'))]),
    Case('HL8a a continuation line inside an open quote', highlight=True,
         steps=[("echo 'a\r", None), ("b' | grep x", styles([("b'", 'green'), ('grep', 'cyan'), ('x', 'default')]))]),
    Case('HL8b a heredoc body is text, not commands', highlight=True,
         steps=[('cat <<EOF\r', None), ('rm -rf here', styles([('rm', 'default')]))]),
    Case('HL8c the body of a for loop on its own line', highlight=True,
         steps=[('for f in a b; do\r', None), ('grep "$f" x', styles([('grep', 'cyan'), ('"', 'green')]))]),
    Case('HL8e continuation lines are colored with suggestions off', highlight=True, suggestions=False,
         steps=[("echo 'a\r", None), ("b' | grep x", styles([("b'", 'green'), ('grep', 'cyan')]))]),
    Case('HL8d after Ctrl-C at PS2 the next command starts fresh', highlight=True,
         steps=[("echo 'a\r", None), ('\x03', None), ('grep x', styles([('grep', 'cyan')]))]),
    # Readline binds Ctrl-L to self-insert in vi insert mode, so this is an Emacs case.
    Case('SG14 the ghost text is drawn again after Ctrl-L clears the screen', setups=('emacs',),
         rc=history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), ('\x0c', expect_ghost('atus'))]),
    Case('IN8b with set -b a job notice prints above the prompt and the line is redrawn intact',
         rc='set -b\n' + history_file(['git status']),
         steps=[('sleep 0.4 &\r', None), ('git st', expect_ghost('atus')),
                ('', after(1.0, all_of(screen_has('Done'), expect_ghost('atus'), row_ends_with('git st'))))]),
    Case('SG14b Ctrl-L clears the screen in vi insert mode too and keeps the ghost text', setups=('vi', 'dense'),
         rc='binit_complete editor keys on\n' + history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), ('\x0c', expect_ghost('atus')), ('', line_is('git st'))]),
    Case('SG14c a Ctrl-L binding the user made is kept in vi insert mode', setups=('vi',),
         rc="bind -m vi-insert '\"\\C-l\": backward-char'\nbinit_complete editor keys on\n",
         steps=[('ab', None), ('\x0cx', line_is('axb'))]),
    Case('HL11 colors follow a deleted word', highlight=True, setups=('emacs', 'dense'),
         steps=[("grep 'x", styles([("'x", 'green')])), ('\x7f\x7f', None),
                ('y | sort', styles([('y', 'default'), ('sort', 'cyan')]))]),
    Case('HL11b colors follow a vi command-mode edit', highlight=True, setups=('vi', 'dense'),
         steps=[("echo 'a b'", styles([("'a", 'green')])), ('\x1b0wx', styles([('a b', 'default')]))]),
    Case('HL12 a line recalled with Up is colored at once', highlight=True, rc=history_file(["grep 'x' y"]),
         steps=[('\x1b[A', styles([('grep', 'cyan'), ("'x'", 'green')]))]),
    Case('SG5 the ghost text continues after a Tab completion',
         rc='touch alpha-file.txt\n' + history_file(['cat alpha-file.txt --number']),
         steps=[('cat alp', expect_ghost('ha-file.txt --number')), ('\t', expect_ghost('--number'))]),
    Case('SG10 multibyte text in the prefix and the suggestion', rc=history_file(['echo héllo wörld ✓']),
         steps=[('echo hé', expect_ghost('llo wörld ✓'))]),
    Case('SG11 a suggestion past the right margin is cut with an ellipsis and accepted whole',
         rc=history_file([': ' + 'a' * 60 + ' ' + 'b' * 40]),
         steps=[(': ' + 'a' * 60, ghost_shape(' bbbb', '…')),
                ('\x1b[C', None), ('\x03', None)]),
    Case('SG13 Enter leaves only the command in the scrollback', rc=history_file(['echo left-behind']),
         steps=[('echo le', expect_ghost('ft-behind')), ('\r', screen_lacks('ft-behind'))]),
    Case('HL3 quoting styles', highlight=True,
         steps=[('''echo "a $(id -u) b" $'c\\n' `id`''', styles([('"a', 'green'), ("$'c", 'green')]))]),
    Case('HL5 command position after separators', highlight=True,
         steps=[('true && grep x || sort; uniq & wc', styles([('grep', 'cyan'), ('sort', 'cyan'), ('uniq', 'cyan'), ('wc', 'cyan')]))]),
    Case('ED4 a bracketed paste of two lines is colored on both rows', highlight=True, setups=('emacs', 'dense'),
         steps=[('\x1b[200~grep one x\nsort two\x1b[201~', styles([('sort', 'cyan'), ('two', 'default')]))]),
    # With `set -b` Bash itself prints the job notice inside the line being typed and does not redraw it.
    Case('IN8 a background job that ends while typing leaves the line and ghost text intact',
         rc=history_file(['git status']),
         steps=[('sleep 0.4 &\r', None), ('git st', expect_ghost('atus')), ('', after(1.0, expect_ghost('atus')))]),
    Case('CP4 Esc closes the menu at the bottom of a small screen and restores the line', rows=12,
         rc="touch alpha-1.txt alpha-2.txt beta.txt 'my file.txt'\nseq 40\n",
         steps=[('cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt')), ('\x1b', line_is('cat alp')),
                ('x', line_is('cat alpx'))]),
    Case('CP4b Tab moves through the menu and Enter inserts the selected name', rc="touch alpha-1.txt alpha-2.txt beta.txt 'my file.txt'\n",
         steps=[('cat alp', None), ('\t', menu_shows('alpha-2.txt')), ('\t', None), ('\r', line_is('cat alpha-2.txt '))]),
    Case('CP1 a name with a space is inserted escaped', rc="touch alpha-1.txt alpha-2.txt beta.txt 'my file.txt'\n",
         steps=[('cat my', None), ('\t', line_is('cat my\\ file.txt '))]),
    Case('CP3 completion-ignore-case finds names in any case', setups=('dense',), rc="touch alpha-1.txt alpha-2.txt beta.txt 'my file.txt'\n",
         steps=[('cat ALP', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt'))]),
    Case('HL2 the command word being typed is not red while a command begins with it', highlight=True,
         framework=True, setups=('emacs', 'vi'), rc='my_long_function() { :; }\n',
         steps=[('gre', after(1.0, styles([('gre', 'cyan')]))), ('p', styles([('grep', 'cyan')])),
                ('\x15qqqzz', styles([('qqqzz', 'red')])), ('\x15gre ', styles([('gre', 'red')])),
                ('\x15my_long_f', after(1.0, styles([('my_long_f', 'cyan')])))]),
    Case('HL13 a name check result never paints an edited word', highlight=True, framework=True,
         setups=('emacs', 'vi'),
         steps=[('grep x', styles([('grep', 'cyan')])), ('\x1b[D\x1b[Dz', styles([('grepz', 'red')])),
                ('\x7f', styles([('grep', 'cyan')]))]),
    Case('HL14 an existing path is underlined, a missing input file is red', highlight=True, framework=True,
         setups=('emacs',), rc='touch here.txt\n',
         steps=[('cat here.txt < gone.txt', underlined('here.txt', True, 'gone.txt', True)),
                ('', styles([('gone.txt', 'red')]))]),
    Case('HL14b a pattern is underlined while it matches a file', highlight=True, framework=True,
         setups=('emacs',), rc='mkdir dir "My Docs" && touch here.txt dir/a.pdf "My Docs/b.pdf"\n',
         steps=[('cat *.txt dir/?.pdf *.gone x', underlined('*.txt', True, 'dir/?.pdf', True, '*.gone', False)),
                ('\x15ls h[a-f]re.*', underlined('h[a-f]re.*', True)),
                ('\x15ls My\\ Docs/*.pdf', underlined('My\\ Docs/*.pdf', True))]),
    Case('SG12 the path strategy completes a directory, escapes a space and needs a dot for hidden names',
         framework=True, setups=('emacs', 'vi'),
         rc="BINIT_SUGGESTION_STRATEGIES=history,path\nmkdir -p Projects/demo 'two words' .hidden-dir\n",
         steps=[('cd Pro', expect_ghost('jects/')), ('\x15cd two', expect_ghost('\\ words/')),
                ('\x15cd .hid', expect_ghost('den-dir/')), ('\x15cd hi', no_ghost)]),
    Case('SG16 a command another shell saved to HISTFILE is suggested at the next prompt', rc=SHARED,
         steps=[('echo zz', no_ghost), ('\x03', None), (append_history('#1764000000', 'echo zzz-from-elsewhere'), None),
                ('echo zz', expect_ghost('z-from-elsewhere'))]),
    Case('SG16b with history -a the newest command of any shell wins', rc=SHARED + "PROMPT_COMMAND+=('history -a')\n",
         steps=[('echo order-own\r', None), (append_history('echo order-other'), None), ('\r', None),
                ('echo order-', expect_ghost('other'))]),
    Case('SG16c a line another shell purged from HISTFILE is no longer suggested', rc=SHARED,
         steps=[(append_history('echo purged-secret-value'), None), ('\r', None),
                ('echo purged-', expect_ghost('secret-value')), ('\x03', None),
                (rewrite_history('echo kept'), None), ('echo purged-', no_ghost)]),
    Case('SG16d a HISTFILE another shell creates after this one started is read from its start',
         rc="HISTFILE=$PWD/shared-history\nrm -f \"$HISTFILE\"\n",
         steps=[('\r', None), (append_history('echo created-later'), None), ('\r', None),
                ('echo created-', expect_ghost('later'))]),
    Case('IN2 atuin records commands through its preexec hook while suggestions and colors work',
         highlight=True, setups=('tools',), rc=history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), ('\x03', None), ('echo atuin-seen\r', None),
                ('atuin history list --cmd-only > atuin.txt\r', file_has('atuin.txt', 'echo atuin-seen')),
                ('grep x', styles([('grep', 'cyan')]))]),
    Case("CP7 fzf's ** Tab opens fzf, and the picked file is inserted", setups=('tools',),
         rc='touch alpha-file.txt beta-file.txt\n',
         steps=[('cat **\t', all_of(fzf_open, screen_lacks('? keys'))), ('alpha-f', None),
                ('\r', line_is('cat alpha-file.txt '))]),
    Case("CP7b fzf's Ctrl-T inserts a file and Alt-C changes directory", setups=('tools',),
         rc='touch alpha-file.txt beta-file.txt\n',
         steps=[('\x14', fzf_open), ('alpha-f', None), ('\r', line_is('alpha-file.txt ')), ('\x03', None),
                ('\x1bc', fzf_open), ('inner', None), ('\r', None), ('pwd\r', screen_has('/sub/inner'))]),
    Case('IN10 zoxide learns a directory through its prompt hook', setups=('tools',),
         steps=[('cd sub/inner\r', None), ('cd /\r', None), ('z inner\r', None), ('pwd\r', screen_has('/sub/inner'))]),
    Case('IN6 a nested Bash without Binit shows no ghost text or stray escapes, and the outer shell works after exit',
         rc=history_file(['git status']),
         steps=[('bash --norc --noprofile -i\r', None), ('echo inner-$((6*7))\r', screen_has('inner-42')),
                ('git st', all_of(no_ghost, screen_lacks('^['), screen_lacks('[?'))), ('\x03', None),
                ('exit\r', None), ('git st', expect_ghost('atus'))]),
    Case('IN7 inside tmux the ghost text, colors, accepting and the menu work as outside', highlight=True,
         setups=('emacs', 'vi'), rows=24,
         rc=TMUX_RC + "touch alpha-1.txt alpha-2.txt\n" + history_file(['git status']),
         steps=[('git st', all_of(expect_ghost('atus'), styles([('git', 'cyan')]))), ('\x1b[C', line_is('git status')),
                ('\x03', None), ('cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt')),
                ('\t', None), ('\r', line_is('cat alpha-2.txt '))]),
    Case('IN9 with LANG=C ghost text and colors work, and an entry the locale cannot show is skipped', highlight=True,
         setups=('emacs', 'vi'), rc="export LC_ALL=C LANG=C\n" + history_file(['echo hello', 'echo h\u00e9llo', 'git status']),
         steps=[('git st', all_of(expect_ghost('atus'), styles([('git', 'cyan')]))), ('\x03', None),
                ('echo h', expect_ghost('ello'))]),
    Case('IN9b with LANG=C a UTF-8 prompt is left to Readline and the report says why', setups=('dense',),
         rc="export LC_ALL=C LANG=C\n" + history_file(['git status']),
         steps=[('git st', no_ghost), ('\x03', None),
                ('builtin binit_complete editor report > report.txt\r', report_says('layout        prompt-text-outside-locale'))]),
    Case('CP2 bash-completion loads git completion on first use and its branches fill the menu',
         rc=BASH_COMPLETION + "git -c init.defaultBranch=main init -q repo && cd repo\n"
            "git -c user.name=u -c user.email=u@example.com commit -q --allow-empty -m one\n"
            "git branch feature-one && git branch feature-two\n",
         steps=[('git checkout feat', None), ('\t', menu_shows('feature-one', 'feature-two')), ('\t', None),
                ('\r', line_is('git checkout feature-two ')), ('\x15git switch ma', None), ('\t', line_is('git switch main '))]),
    Case('CP2b subcommands come from bash-completion for systemctl', rc=BASH_COMPLETION,
         steps=[('systemctl sta', None), ('\t', menu_shows('start', 'status'))]),
    Case('SG6 at the first prompt of a new shell, entries Bash read from HISTFILE match',
         rc="printf '%s\\n' 'git status --porcelain' > first-history\nHISTFILE=$PWD/first-history\n",
         steps=[('git st', expect_ghost('atus --porcelain'))]),
    Case('SG9 vi Esc hides the ghost text, A or a at the end brings it back, a before the end does not',
         setups=('vi', 'dense'), rc=history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), ('\x1b', no_ghost), ('A', expect_ghost('atus')),
                ('\x1b', no_ghost), ('a', expect_ghost('atus')), ('\x1b', None), ('0', None), ('a', no_ghost)]),
    Case('ED2 Emacs editing keys keep the line and the ghost text right', setups=('emacs',),
         rc=history_file(['git status --short']),
         steps=[('git st', expect_ghost('atus --short')),
                ('\x17', all_of(line_is('git '), expect_ghost('status --short'))),
                ('\x19', all_of(line_is('git st'), expect_ghost('atus --short'))),
                ('\x01', no_ghost), ('\x0b', all_of(line_is(''), no_ghost)), ('\x19', line_is('git st')),
                ('\x1bb', no_ghost), ('\x05', all_of(line_is('git st'), expect_ghost('atus --short'))),
                ('\x15', all_of(line_is(''), no_ghost)), ('\x1f', all_of(line_is('git st'), expect_ghost('atus --short')))]),
    Case('ED5 Ctrl-C mid-line leaves no ghost text behind, and Ctrl-D leaves a nested shell',
         rc=history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), ('\x1b[D\x1b[D', None), ('\x03', screen_lacks('atus')),
                ('bash --norc --noprofile -i\r', None), ('\x04', None), ('git st', expect_ghost('atus'))]),
    Case('ED7 read -e and select prompts show no ghost text', rc=history_file(['git status']),
         steps=[("read -e -p 'R> ' answer\r", None), ('git st', no_ghost), ('\r', None),
                ('select x in a b; do break; done\r', None), ('git st', no_ghost), ('\x15', None), ('1\r', None),
                ('git st', expect_ghost('atus'))]),
    Case('IN1 PROMPT_COMMAND as a string keeps working with the framework', framework=True, setups=('emacs',),
         rc="PROMPT_COMMAND='__pc_ran=1'\n" + history_file(['git status']),
         steps=[('echo pc-$__pc_ran\r', screen_has('pc-1')), ('git st', all_of(expect_ghost('atus'), screen_lacks('not found')))]),
    Case('IN1b PROMPT_COMMAND as an array keeps working with the framework', framework=True, setups=('emacs',),
         rc="PROMPT_COMMAND=('__pc_a=1' '__pc_b=2')\n" + history_file(['git status']),
         steps=[('echo pc-$__pc_a$__pc_b\r', screen_has('pc-12')), ('git st', all_of(expect_ghost('atus'), screen_lacks('not found')))]),
    Case('IN3 direnv printing above the prompt leaves the overlays on the right row', highlight=True,
         setups=('tools',), rc="mkdir -p envdir && echo 'export ENVDIR_SET=1' > envdir/.envrc && direnv allow envdir\n" +
         history_file(['git status']),
         steps=[('cd envdir\r', None), ('git st', all_of(screen_has('direnv: loading'), expect_ghost('atus'),
                                                       row_ends_with('git st'), styles([('git', 'cyan')])))]),
    Case('IN5 output without a trailing newline before the prompt leaves the overlays in place', highlight=True,
         rc=history_file(['git status']),
         steps=[('printf foo\r', None), ('git st', all_of(expect_ghost('atus'), row_ends_with('git st'),
                                                         styles([('git', 'cyan')])))]),
    Case('HL1 command kinds: builtin, function, alias, keyword, program and missing', highlight=True, framework=True,
         setups=('emacs', 'vi'), rc="myfunc() { :; }\nalias myalias='ls -l'\n",
         steps=[('echo a; myfunc; myalias; if true; then cat x; fi; qqqzz', after(1.0, styles([
             ('echo', 'cyan'), ('myfunc', 'brightmagenta'), ('myalias', 'brightcyan'), ('if', 'magenta'),
             ('true', 'cyan'), ('cat', 'cyan'), ('qqqzz', 'red')])))]),
    Case('HL4 variables, parameter expansion, arithmetic, here-strings and command substitution', highlight=True,
         setups=('emacs', 'vi'),
         steps=[('echo $HOME ${PWD} $((1+2)) <<< here $(id -u)', styles([
             ('$HOME', 'brightbrown'), ('HOME', 'brown'), ('${PWD}', 'brightbrown'), ('$((', 'magenta'),
             ('<<<', 'brightblue'), ('here', 'default'), ('$(id', 'brown'), ('id', 'cyan')]))]),
    Case('HL6 redirections are colored and a missing input file is red', highlight=True, framework=True,
         setups=('emacs', 'vi'),
         steps=[('cat < gone.txt > out.txt 2>&1 >> log', after(1.0, styles([
             ('<', 'brightblue'), ('gone.txt', 'red'), ('out.txt', 'default'), ('2>&1', 'brightblue'), ('>>', 'brightblue')])))]),
    Case('HL7 the command after sudo, env, time and xargs is colored, and aliases are read through', highlight=True,
         framework=True, setups=('emacs', 'vi'), rc="alias myalias='ls -l'\n",
         steps=[('sudo grep x; env FOO=1 sort; time uniq; xargs wc; myalias', after(1.0, styles([
             ('sudo', 'cyan'), ('grep', 'cyan'), ('FOO', 'brown'), ('sort', 'cyan'), ('time', 'magenta'),
             ('uniq', 'cyan'), ('xargs', 'cyan'), ('wc', 'cyan'), ('myalias', 'brightcyan')])))]),
    Case('HL9 a pasted line of several commands that wraps is colored on every row', highlight=True,
         setups=('emacs', 'vi', 'dense'),
         steps=[('\x1b[200~echo ' + 'p' * 70 + ' | grep one | sort -r; uniq two && wc -l\x1b[201~', screen_styles([
             ('echo', 'cyan'), ('grep', 'cyan'), ('sort', 'cyan'), ('uniq', 'cyan'), ('wc', 'cyan'), ('-l', 'blue')]))]),
    Case('HL10 every row of a typed line that wraps is colored', highlight=True, setups=('emacs', 'vi'),
         steps=[('echo ' + 'w' * 80 + ' | grep x | sort', screen_styles([('echo', 'cyan'), ('grep', 'cyan'), ('sort', 'cyan')]))]),
    Case('HL15 git subcommands are colored and an unknown one stays plain', highlight=True, setups=('emacs', 'vi'),
         steps=[('git status --short; git frobnicate; git commit -m msg', styles([
             ('status', 'blue'), ('--short', 'blue'), ('frobnicate', 'default'), ('commit', 'blue')]))]),
    Case('HL16 a comment is dim italic', highlight=True, setups=('emacs', 'vi'),
         steps=[('echo hi # a comment here', all_of(styles([('echo', 'cyan'), ('# a', 'default')]), italic('# a comment here')))]),
    Case('HL17 a tab in the line keeps the colors and the ghost text', highlight=True, setups=('emacs',),
         rc=history_file(['echo a\tb | grep x | sort']),
         steps=[('echo a\x16\tb | gr', all_of(styles([('echo', 'cyan')]), expect_ghost('ep x | sort'))),
                ('ep x', screen_styles([('grep', 'cyan')]))]),
    Case('HL18 NO_COLOR turns the colors off and leaves no stray escape bytes', highlight=True, setups=('emacs',),
         rc='export NO_COLOR=1\n',
         steps=[('echo a | grep b', all_of(styles([('echo', 'default'), ('grep', 'default')]), screen_lacks('['),
                                          screen_lacks('^[')))]),
    Case('CP5 a 10,000-entry menu on the last row of a 40x12 screen opens, closes and keeps the line',
         rows=12, columns=40, setups=('emacs', 'vi'),
         rc="_many() { COMPREPLY=($(compgen -W \"$(seq -f item%05g 10000)\" -- \"${COMP_WORDS[COMP_CWORD]}\")); }\n"
            "complete -F _many many\nseq 30\n",
         steps=[('many item0', None), ('\t', menu_shows('item00001')), ('\x1b', None), ('x', line_is('many item0x'))]),
    Case('CP6 a menu under a two-line prompt survives a resize and opens again', setups=('dense',),
         rc="touch alpha-1.txt alpha-2.txt\n",
         steps=[('cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt')), (resize(20, 60), None),
                ('', line_is('cat alp')), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt'))]),
    Case('CP8 zoxide completes directories for z', setups=('tools',),
         steps=[('z su', None), ('\t', line_is('z sub/'))]),
    Case('CP10 completion after $(, a pipe, sudo and an assignment', rc="touch alpha-1.txt alpha-2.txt\n",
         steps=[('echo $(cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt')), ('\x1b', None),
                ('\x15true | cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt')), ('\x1b', None),
                ('\x15sudo cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt')), ('\x1b', None),
                ('\x15FOO=1 cat alp', None), ('\t', menu_shows('alpha-1.txt', 'alpha-2.txt'))]),
    Case('CP12 Tab on a pattern lists its files, * inserts them all, and one match is inserted at once',
         rc="touch alpha-1.txt alpha-2.txt beta.txt\n",
         steps=[('cat *.txt', None), ('\t', menu_shows('alpha-1.txt', 'beta.txt')),
                ('*', line_is('cat alpha-1.txt alpha-2.txt beta.txt')), ('\x15cat b*.txt', None), ('\t', line_is('cat beta.txt'))]),
    Case('CP12b a pattern keeps its typed directory, reads quotes and variables, and cd takes directories only',
         rc="mkdir -p 'My Docs/sub' Dir x && touch 'My Docs/a b.pdf' 'My Docs/c.pdf' Dan 'x/[1].txt' 'x/2.txt'\n"
            'HOME=$PWD WORK="$PWD/My Docs" PLAIN=$PWD/x\n',
         steps=[('cat "My Docs"/a*', None), ('\t', line_is('cat "My Docs"/a\\ b.pdf')),
                ('\x15cat "$WORK"/c*', None), ('\t', line_is('cat "$WORK"/c.pdf')),
                ('\x15cat $PLAIN/2*', None), ('\t', line_is('cat $PLAIN/2.txt')),
                ('\x15cat ${PLAIN}/[[]*', None), ('\t', line_is('cat ${PLAIN}/\\[1\\].txt')),
                ('\x15cat ~/x/2*', None), ('\t', line_is('cat ~/x/2.txt')),
                ("\x15cat 'My Docs/'*", None), ('\t', menu_shows('a b.pdf', 'c.pdf')),
                ('*', line_is("cat 'My Docs/'a\\ b.pdf 'My Docs/'c.pdf 'My Docs/'sub")),
                ('\x15cd D*', None), ('\t', line_is('cd Dir/')),
                ('\x15ls "My Docs"/s*', None), ('\t', line_is('ls "My Docs"/sub/'))]),
    Case('CP12c a pattern names exactly the files it matched: links, tildes, newlines, quoted brackets',
         rc="mkdir real sub && ln -s real mylink && mkdir '~' && touch -- $'a\\nb' ab ^hat alpha midnight errfile sub/1 sub/2\n"
            'mkdir errdir\n',
         steps=[('rm -r my*', None), ('\t', line_is('rm -r mylink')),
                ('\x15rm -r "~"*', None), ('\t', line_is('rm -r \\~/')),
                ('\x15rm "a"?b', None), ('\t', line_is("rm $'a\\nb'")),
                ('\x15ls [\\^m]*t', None), ('\t', menu_shows('^hat', 'midnight')),
                ('*', line_is('ls \\^hat midnight')),
                ('\x15ls --x=sub/*', None), ('\t', menu_shows('1', '2')),
                ('*', line_is('ls --x=sub/1 --x=sub/2')),
                ('\x15cd real 2>errf*', None), ('\t', line_is('cd real 2>errfile'))]),
    Case('CP13 after a completion the new line is colored and suggested', highlight=True,
         rc='touch alpha-file.txt\n' + history_file(['cat alpha-file.txt --number']),
         steps=[('cat alp', None), ('\t', all_of(line_is('cat alpha-file.txt '), expect_ghost('--number'),
                                                 styles([('cat', 'cyan')])))]),
    Case('ED1 vi mode strings follow insert and command mode, and the ghost text follows them', setups=('vi',),
         ready='(ins)', rc="bind 'set show-mode-in-prompt on'\n" + history_file(['git status']),
         steps=[('git st', all_of(screen_has('(ins)'), expect_ghost('atus'))), ('\x1b', all_of(screen_has('(cmd)'), no_ghost)),
                ('A', all_of(screen_has('(ins)'), expect_ghost('atus')))]),
    Case('ED3 abbreviations expand on Space and Enter, and a backslash keeps the word', setups=('emacs', 'vi'),
         rc="declare -A BINIT_ABBREVIATIONS=([gco]='git checkout')\ngit() { printf 'RAN:%s\\n' \"$*\"; }\n"
            "binit_complete editor abbreviations auto\n",
         steps=[('gco ', line_is('git checkout ')), ('\x15\\gco ', line_is('\\gco ')), ('\x15', None),
                ('gco main\r', screen_has('RAN:checkout main'))]),
    Case('ED6 a resize while typing keeps the line, its colors and the ghost text', highlight=True,
         setups=('emacs', 'vi', 'dense'), rc=history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), (resize(20, 60), None),
                ('', all_of(line_is('git st'), expect_ghost('atus'), styles([('git', 'cyan')]))), ('a', expect_ghost('tus'))]),
    Case('CP9 a slow isolated provider: a key cancels it at once, and waiting gets its answer', framework=True,
         setups=('emacs', 'vi'),
         plugin={'plugin.toml': "schema=1\nid='slow'\nentry='plugin.bash'\nload='completion'\ncompletions=['slowcmd']\n",
                 'plugin.bash': 'binit completions register slowcmd python3 "${BASH_SOURCE[0]%/*}/slow.py"\n',
                 'slow.py': 'import sys, time\ntime.sleep(1.2)\nsys.stdout.write("slowvalue\\0")\n'},
         steps=[('slowcmd ', None), ('\t', None), ('x', line_is('slowcmd x')), ('', after(2.0, screen_lacks('slowvalue'))),
                ('\x15slowcmd ', None), ('\t', after(2.0, line_is('slowcmd slowvalue ')))]),
    Case('RP1 the editor report describes the interrupted line before it',
         rc=history_file(['git status']),
         steps=[('git st', expect_ghost('atus')), ('\x03', None),
                ('builtin binit_complete editor report > report.txt\r',
                 report_says("line          'git st'", 'cursor        6 of 6', 'ended         ctrl-c',
                             'layout        ok', "suggestion    'atus'", 'prompt-line   PS1'))]),
    Case('RP2 the editor report gives the reason when no suggestion shows',
         steps=[('echo nothing-like-this', no_ghost), ('\x03', None),
                ('builtin binit_complete editor report > report.txt\r', report_says('suggestion    none: no-match'))]),
    Case('RP3 the editor report lists the colors of the line', highlight=True,
         steps=[("echo 'a", None), ('\x03', None),
                ('builtin binit_complete editor report > report.txt\r', report_says("0-4 builtin    'echo'", "5-7 string     '\\'a'"))]),
    Case('RP5 the editor report shows the DEBUG trap that a function cannot see', setups=('dense',),
         steps=[('echo x', None), ('\x03', None),
                ('builtin binit_complete editor report > report.txt\r', report_says("debug-trap    '__dense_preexec'"))]),
    Case('RP4 binit editor report writes the file and prints its path', framework=True, setups=('emacs',),
         rc='XDG_STATE_HOME=$PWD/state\n',
         steps=[('echo before', None), ('\x03', None),
                ('binit editor report > report.txt\r',
                 report_says("line          'echo before'", 'bash          5.', "ps1           '${BINIT_PROMPT_TEXT}READY> '", command=True))]),
]


# Alt with a letter is one key; write Esc and a vi command as separate steps.
KEY = re.compile(r'\x1b\[[0-9;]*[A-Za-z~]|\x1bO[A-Z]|\x1b[a-z]|.', re.S)


def type_keys(session, keys, delay):
    """Sends keys one at a time; a terminal sends each key's escape sequence in one write. A function in
    place of keys acts outside the shell, as another program would."""
    if callable(keys):
        keys(session)
        return
    if delay is None:
        session.send(keys)
        return
    for key in KEY.findall(keys):
        session.send(key)
        session.pump(delay)


def settled(session, check, seconds=1.5):
    """Wait until the check passes or the time is up; the caller then checks once more and reports."""
    if getattr(check, 'negative', False):
        session.pump(.8)
        return
    def passes():
        try:
            check(View(session))
            return True
        except AssertionError:
            return False
    try:
        session.wait(passes, seconds=seconds)
    except AssertionError:
        pass
    session.pump(.1)


class UseCaseTests(unittest.TestCase):
    def run_case(self, case):
        if case.highlight and not HIGHLIGHT_BUILD:
            self.skipTest('grammar-enabled native build required')
        if BASH_COMPLETION in case.rc and not os.path.exists('/usr/share/bash-completion/bash_completion'):
            self.skipTest('bash-completion required')
        for setup in case.setups:
            for speed, delay in SPEEDS.items():
                for attempt in range(REPEATS):
                    with self.subTest(case=case.id, setup=setup, speed=speed, attempt=attempt):
                        if setup == 'tools' and not all(map(shutil.which, TOOL_COMMANDS)):
                            self.skipTest('needs ' + ', '.join(TOOL_COMMANDS))
                        options = SETUPS[setup]
                        extra = dense_rc() if options['extra'] is None else options['extra']
                        enable = HIGHLIGHTING if case.highlight else ''
                        plugins = tempfile.TemporaryDirectory(prefix='use-case-plugin-', dir=os.environ.get('TMPDIR'))
                        self.addCleanup(plugins.cleanup)
                        for name, text in case.plugin.items():
                            (Path(plugins.name) / name).write_text(text)
                        with Session(extra=extra + case.rc + (SUGGESTIONS if case.suggestions else '') + enable, mode=options['mode'],
                                     values=0, framework=case.framework, rows=case.rows, columns=case.columns,
                                     plugins=[plugins.name] if case.plugin else ()) as session:
                            ready = case.ready or options['ready']
                            session.wait(lambda: session.screen.display[session.screen.cursor.y].startswith(ready))
                            for keys, check in case.steps:
                                type_keys(session, keys, delay)
                                if check is None:
                                    session.pump(.3)
                                    continue
                                settled(session, check)
                                check(View(session))

def _add(case):
    name = 'test_' + case.id.split()[0].lower()
    setattr(UseCaseTests, name, lambda self: self.run_case(case))


for _case in CASES:
    _add(_case)


if __name__ == '__main__':
    unittest.main()
