"""Use cases typed into a real terminal, checked by what the screen shows.

Each case runs in every setup it names, at three typing speeds. Set
BINIT_USE_CASE_REPEATS to run each combination several times; one failure
fails the case.
"""
import os
import unittest
from dataclasses import dataclass, field
from typing import Callable

from test_completion import Session

PROMPT = 'READY> '
REPEATS = int(os.environ.get('BINIT_USE_CASE_REPEATS', '1'))
SPEEDS = {'burst': None, 'typed': .03, 'slow': .2}

SETUPS = {
    'emacs': dict(mode='emacs', extra=''),
    'vi': dict(mode='vi', extra=''),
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
    setups: tuple = ('emacs', 'vi')
    highlight: bool = False
    suggestions: bool = True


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


def styles(pairs):
    """Pairs of (text on the cursor row, its expected foreground color)."""
    def check(view):
        for word, want in pairs:
            fg, _ = view.style(word)
            if fg != want:
                raise AssertionError(f'{word!r} is {fg}, expected {want}\nrow: {view.text!r}')
    return check


CASES = [
    Case('SG1 a match older than the newest 1000 entries',
         rc=history_file(['git status'] + [f'echo filler {i}' for i in range(3000)]),
         steps=[('git st', expect_ghost('atus'))]),
    Case('SG2 an undisplayable newer entry does not hide an older match',
         rc=history_file(['git status', 'git st' + 'x' * 1100, "git st\x01ash"]),
         steps=[('git st', expect_ghost('atus'))]),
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
]


def type_keys(session, keys, delay):
    if delay is None:
        session.send(keys)
        return
    for key in keys:
        session.send(key)
        session.pump(delay)


def settled(session, check, seconds=1.5):
    """Wait until the check passes or the time is up; the caller then checks once more and reports."""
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
        for setup in case.setups:
            for speed, delay in SPEEDS.items():
                for attempt in range(REPEATS):
                    with self.subTest(case=case.id, setup=setup, speed=speed, attempt=attempt):
                        options = SETUPS[setup]
                        enable = HIGHLIGHTING if case.highlight else ''
                        with Session(extra=options['extra'] + case.rc + (SUGGESTIONS if case.suggestions else '') + enable, mode=options['mode'],
                                     values=0) as session:
                            session.wait(lambda: session.screen.display[session.screen.cursor.y].startswith(PROMPT))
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
