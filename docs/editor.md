# Editor integration

The native completion module can display history suggestions in an interactive
Bash session. `binit_complete editor suggestions on` enables them and `off`
restores the bindings and redisplay hook it still owns.

A suggestion is the rest of the newest matching history entry, shown dim after
the cursor while the cursor is at the end of the line. When history has no
match, the rest of a file or command name that the last word begins is
suggested instead: `cd ~/Proj` shows `ects/`. Ctrl-F, Right and End
insert the whole suggestion in Emacs mode and in vi insert mode; Ctrl-E does in
Emacs mode too. Ctrl-Right and Alt-Right insert it one word at a time, as
Alt-F does in Emacs mode. Binit takes a key only while it has its standard
binding: forward-char, end-of-line, forward-word, the self-insert that vi
insert mode gives Ctrl-F, or no binding at all for Ctrl-Right and Alt-Right.
Without a suggestion the key keeps that action. Custom bindings take
precedence, and vi command mode shows no suggestion. While suggestions are on,
`bind -p` does not list the keys Binit has taken, because their functions have
no Readline name. When a line is accepted or
interrupted, the suggestion is erased, so scrollback shows only the command
that ran. Opening a completion or history picker also hides the suggestion;
the picker displays the actual input line. `binit editor` reports the enabled
features and native availability.

## Job notices

With `set -b`, Bash reports a finished background job at once, from its
signal handler, in the middle of the line being typed, and does not redraw
the line. While the editor reads a line, Binit holds that setting and prints
the notice itself: the line is cleared, `[1]+  Done  sleep 5` is printed,
and the prompt and line are drawn again below it with their colors and
suggestion. A notice it has not printed by the time the line ends is printed
by Bash before the next prompt, as without `set -b`. A multi-line prompt
keeps its upper lines above the notice. Without `set -b` nothing changes.

## When the editor looks wrong

Press Ctrl-C on the line that looked wrong, then run `binit editor report`.
It saves what the editor showed for that line to a file under
`$XDG_STATE_HOME/binit/reports` and prints the file's path. The report holds
the line and cursor, the prompt and its row (PS1 or PS2), the screen size,
the keymap, the colors of each word, the suggestion or the reason there was
none (`cursor-not-at-end`, `no-match`, `continuation-line`...), why the
overlays were left to Readline when they were (`prompt-has-unmarked-escapes`,
`prompt-text-outside-locale` for a UTF-8 prompt under `LANG=C`,
`line-taller-than-screen`...), the Readline settings and keys Binit reads,
the versions, `PROMPT_COMMAND`, the DEBUG trap and the plugins. The file
contains the typed line, so it is readable only by you and stays on the
machine until you share it.

## Abbreviations

An abbreviation is a command name that expands as you type, as in fish.
Declare them in the startup file:

```bash
declare -A BINIT_ABBREVIATIONS=([gco]='git checkout' [gst]='git status --short')
```

At the first prompt Binit takes Space and Enter in Emacs mode and vi insert
mode, and Enter in vi command mode, while each still has its standard
binding. `gco` followed by Space becomes `git checkout `, and `gst` followed
by Enter runs and saves `git status --short`. Only a whole unquoted word in
command position expands: at the start of the line or after `;`, `|`, `&` or
`(`. A word after a keyword such as `then`, on a continuation line or in a
here-document stays as typed. Quote it or prefix a backslash, as in `\gco`, to
keep the word as typed.
One undo restores it. Until it expands, the word has the alias color and the
words after it are colored as arguments of its expansion. Entries added later
take effect at once; `binit_complete editor abbreviations on` enables the
keys in a shell that declared the table after startup, and `off` restores
them.

Entries of `BINIT_ABBREVIATIONS_ANYWHERE` expand in argument position too, such
as `[L]='| less'`. To place the cursor inside an expansion, name a marker:

```bash
BINIT_ABBREVIATION_CURSOR=%
BINIT_ABBREVIATIONS[gcmsg]='git commit -m "%"'
```

The first marker is where the cursor lands, and a doubled one is a literal
character. Without the setting every expansion is inserted as written, so
`date +%F` needs no escaping.

## Editing keys

Readline already gives Home, End, Delete, Ctrl-Delete, Ctrl-Left and
Ctrl-Right their usual meaning in Emacs mode and both vi modes, and Binit
leaves them alone. The additions: End accepts a visible suggestion and
Ctrl-Right accepts its next word, as described above. Ctrl-Delete deletes from the cursor to the end of the word.

Kitty and several other terminals send Ctrl-H for Ctrl-Backspace, which
Readline treats as Backspace. When a shell starts with the native module,
which `BINIT_COMPLETION_MENU=0` turns off, Binit binds Ctrl-H
to `backward-kill-word` in Emacs mode and vi insert mode, so Ctrl-Backspace
deletes the word before the cursor, like Alt-Backspace in Emacs mode. One undo
restores it. Binit takes Ctrl-H only while it still deletes one character and
it can read the terminal's erase key as another byte. With Readline's default
`bind-tty-special-chars on`, the erase key is rebound at every prompt, so
`stty erase '^H'` restores character deletion even after startup. If Binit
could not take the key when it started, a later
`binit_complete editor keys on` changes nothing until `keys off` runs first.
A custom binding made before startup takes precedence, and
`binit_complete editor keys off` restores the original. It also replaces a
later binding of Ctrl-H to `backward-kill-word`, which looks the same as
Binit's. `binit editor` prints a `keys` row containing `ctrl-backspace word` while Binit owns
the key in the keymap of the current editing mode.

In vi insert mode Readline inserts Ctrl-L as text. With the native module
Binit makes it clear the screen, as it does in Emacs mode, while it still has
that default; a binding of your own is kept, and `binit_complete editor keys
off` restores the original. `binit editor` then lists `ctrl-l clear`.

Words follow Readline's rule: letters and digits. In `fix-bug_x`,
Ctrl-Backspace removes only `x`, and in `/usr/local/share/` it removes
`share/`.

In the completion menu and the history panel, a lone Esc and the first byte of
an arrow key are the same byte until the next one arrives. Binit waits 10 ms
for it, as tmux does with `escape-time`, then treats the Esc as a key of its
own. Terminals write a whole key sequence at once, so the wait only matters
over links that split it, such as a slow SSH connection. There,
`BINIT_ESCAPE_MS=50` widens it; values from 0 to 1000 are accepted, and
anything else keeps 10. A sequence that arrives after the wait reaches the
command line as typed text. Ctrl-G closes either panel without waiting.

Suggestions search the current shell's whole Readline history, newest entry
first. An entry is skipped when the rest of it holds terminal control
characters or runs over 1,024 bytes; an older match still shows.

Bash keeps each shell's history in memory, so on its own a command run in
another terminal is not suggested until a new shell starts. Suggestions also
read the lines other shells append to `HISTFILE`: the new part of the file
is read once per line, at its first key. The `history` strategy looks first at this
session's commands not yet written to the file, then at what all shells
appended since this one started, newest first, then at the history Bash
loaded at startup. With `history -a` in `PROMPT_COMMAND`, the usual way to
save each command at once, that is the order all your shells ran them in.
Up, Ctrl-R and the `previous` and `directory` strategies keep using this
shell's own list. The lines kept from the file stop at 100,000, dropping the
oldest half when full. When the file is rewritten, as `history -c` followed
by `history -w` does, the lines kept from it are dropped, so a purged command
is no longer suggested.

The overlays follow Readline's own line wrapping. On a wrapped line, highlighting
covers every row and the colors are rewritten as one run, so the terminal keeps
the line joined for selection. A suggestion that does not fit before the right
margin is cut with an ellipsis; accepting it still inserts all of it.

The autosuggestions plugin accepts an ordered
`BINIT_SUGGESTION_STRATEGIES` list, such as `previous,history,completion`.
The default is `history,path`. `path` reads the directory of the last word,
or the `PATH` directories for a word in command position, in a separate
process once the editor is idle; typing cancels the lookup. A single match is
suggested whole, otherwise the shortest name. Special characters are escaped
outside quotes; inside them the plain name is offered, or nothing when the quote
would change it. A directory ends in `/`, and hidden names need a typed dot.
Use `directory,history` with `BINIT_HISTORY_CONTEXT=1` and history enabled to
prefer commands recorded in the current directory, then fall back to history.
Completion previews use registered isolated providers for unquoted input.
They start during Readline idle time and cancel on pending input.
`BINIT_SUGGESTION_ACCEPT=word` or `character` changes the forward key to
partial acceptance. End still accepts the whole suggestion.

Prompt width is measured on the last line of the prompt. Text inside `\[` and
`\]` counts as zero width, so colors and title sequences are fine, and the
`show-mode-in-prompt` string is included. The overlays are left to Readline when
the prompt contains other unmarked escape sequences, when the last line of the
prompt is as wide as the terminal, when the line contains tabs
or other control characters, when the input and the history panel would not fit
on the screen, and while another builtin such as `read -e` owns the line reader.

With `BINIT_HISTORY_CONTEXT=1`, Ctrl-T in the Ctrl-R picker cycles through
all history, the current directory and this session. The picker keeps the
query when scope changes and shows the selected command's last recorded
exit status and directory when available. Each picker starts with the
configured `BINIT_HISTORY_SCOPE`.

Syntax highlighting is advisory: its parser cannot execute input. It colors
command names, keywords, strings, variables and comments. An unfinished
statement is colored while it is typed: in `for f in a b; do echo "$f"` the
keywords, the variable and the command are colored before `done` exists, a word
in command position after `then`, `do`, `;`, `|` or `&&` is colored as a
command, and an unterminated quote is shown as a string to the end of the line.
When Enter leaves the command open, the continuation line is colored as part
of the whole command: after `echo 'a`, the next line's `b' | grep x` shows the
end of the string, then `grep` as a command, and the lines of a here-document
stay text. Continuation lines show no suggestion.
A line that starts with an alias is colored as the command it expands to. An
alias that ends in a separator or an opening keyword, such as
`alias then='if true; then'`, leaves the line uncolored, because the typed
words continue inside its expansion. Syntax highlighting is experimental.

Extended highlighting is on by default; set `BINIT_HIGHLIGHT_EXTENDED=0` for
the syntax colors alone. It adds alias, function and builtin styles,
literal command and path checks, options, parameter expansions, substitution,
arithmetic and redirection delimiters, test operators, function names,
bracket pairing, and recognized Git subcommands. Aliases are read through to
the words they expand to: after `alias g=git`, `g status` colors `status` as
a Git subcommand. `sudo`, `env`, `command`, `exec`, `nice`, `time`, `timeout`,
`xargs` and similar commands skip their own options and color the command
they run.

Name and path checks run after the next idle interval, for up to 64 literal
words and at most one second per request. A command that is not found is red.
The command word being typed keeps the command color while an alias,
function, builtin, keyword or program in `PATH` begins with it: `gre` is not
marked, while `gre ` and `qqq` are red.
An argument that names an existing file is underlined and any other argument
stays plain, so a URL or `origin/main` is never marked. The word being typed
is also underlined while it begins an existing name, and an unquoted pattern
such as `*.log` while it matches a file. A file read by `<` is
red when it is missing; a file written by `>` is red only when its directory
is missing. Input cancels the request. Results are style codes for the
matching words, with no shell evaluation.

`BINIT_HIGHLIGHT_STYLES` defaults to an
empty override list. Set terminal styles with a value such as
`alias=1;36,path=4;32,bracket=1;33` and run
`binit_complete editor highlighting on` to apply the settings. `NO_COLOR=1`
and `TERM=dumb` suppress highlight colors. All syntax
styles use the 4,096-byte input ceiling.

Set `BINIT_HIGHLIGHT_ERRORS=1` to mark duplicate pipeline operators in simple
unquoted commands. Override its color with `syntax-error` in
`BINIT_HIGHLIGHT_STYLES`.

The default native build contains no syntax grammar and enabling highlighting
reports an error. To build the experiment, acquire the pinned grammar and
prepare its static tree-sitter runtime before the offline build. Preparation
requires tree-sitter CLI 0.26.9; it verifies the generated parser hash:

```bash
cargo install --locked tree-sitter-cli --version 0.26.9
python3 scripts/fetch_syntax.py .cache/syntax-source --runtime-prefix .cache/syntax-runtime
export BINIT_SYNTAX_SOURCE="$PWD/.cache/syntax-source"
export BINIT_SYNTAX_RUNTIME="$PWD/.cache/syntax-runtime"
```

The Cargo build and native CMake configuration verify the source hashes before
compilation. The prepared runtime is linked into the module; it does not need a
system tree-sitter library. In an interactive shell, call
`binit_complete editor highlighting on`. Use `off` to release the owned
redisplay hook. Syntax colors are advisory and never control execution.

Both the grammar and tree-sitter runtime use the MIT license. The pinned grammar
license is acquired with the source; release artifacts must retain the applicable
third-party notices.
