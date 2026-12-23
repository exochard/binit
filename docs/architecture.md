# Architecture

Binit owns its core feature behavior and interface. Bash supplies shell
semantics, including programmable completion. Readline supplies command-line
editing and the final quoting and insertion of completion candidates.

The Rust manager prepares immutable generations. A generation contains its
runtime and plugin snapshots, plus the native completion module when enabled
at build time. Every file is listed by digest. Shell startup verifies that
generation before sourcing code or loading the module. Updates produce a new
generation; existing shells keep their current code.

Generation preparation creates and checks shared directories before starting
up to 32 file writers. Each writer exclusively creates its destinations,
sets their permissions and syncs their contents. All writers finish before
the manager writes and syncs the lock metadata. A failed writer leaves the
selected generation usable; it prevents installation of the new generation.
The manager verifies an installed generation before selecting it as current.
This preserves the existing file-sync policy. Power-loss persistence of
directory entries remains unqualified.

## Completion

The native module keeps Bash's existing completion providers. It obtains the
processed match list through Readline, then runs Binit's own selection model
and bounded terminal renderer. Selecting an item returns it to Readline for
quoting and insertion. Opening the menu does not launch a picker process.
Filtering scans the captured candidates in memory.

This separation avoids maintaining another shell-word parser. It also keeps
providers such as Git completion usable through the standard Bash interface.
The public plugin contract remains [the Bash hooks and manifest](plugins.md).
The C module's internal interfaces are private.

The menu supports Tab and Shift-Tab, arrows and hjkl navigation, and a filter.
Enter inserts a candidate. Esc preserves the original input and cursor.
Filename candidates show a `/` after directories and take their colors from
`LS_COLORS`, with blue directories, cyan links and green executables when it
is unset; each shown candidate is checked once, as Readline's own listing
does. When no candidate begins with the typed word, the module completes an
empty word in its place, keeping any directory part, and opens the menu
filtered by the typed text: as a substring first, then as letters in order.
Esc then restores the typed word. A candidate that is a whole path, such as
a directory a jump command offers, gets a wider cell, and a path too long for
it keeps its last components.

A word holding an unquoted pattern, such as `*.log`, lists the files Bash
would expand it to, following `nocaseglob`, `dotglob`, `extglob` and
`globstar`. A pattern that matches nothing is tried again with `*` after it,
as Bash's `glob-complete-word` does. Enter puts the chosen file in place of
the pattern and `*` puts every match, each quoted as one word. Quoted text and
plain variables count as the text they stand for, and the directory before the
pattern keeps its spelling: `"$WORK"/*.txt` becomes `"$WORK"/notes.txt`. A word
with a command substitution is left to Readline. `cd`, `pushd` and `rmdir` are
offered directories only.
With fzf's completion loaded, a word ending in its trigger (`**` unless
`FZF_COMPLETION_TRIGGER` sets another) is left to fzf, which opens its finder.

Resizing closes the menu while preserving input. Terminal control characters
in candidates are escaped for display; insertion retains the original value.
Readline handles pasted text after the menu closes.

When the word starts with `-`, each candidate that the command's manual page
lists as an option shows its description beside it. For `git commit --a` the
module reads `git-commit(1)` first, then `git(1)`; it skips precommands such
as `sudo` with the values of its options and reads aliases through to the
command they run; when an option's value comes first, as in `git -C repo
commit`, the second argument names the page too. When the command's own
completion offers nothing, the options from the manual page that begin with
the word become the candidates. A separate process renders the page with `man
-P cat` under the same sandbox as path lookups and returns at most 64 KiB of
`option<TAB>description` lines within 1.4 seconds; most pages take under 150
ms. `man` and `whatis` get only the absolute directories of `PATH`, so a
relative entry cannot run a program from the current directory. The first Tab
for a command opens the menu at once with `describing` on its state line, and
the descriptions fill in when the reply arrives, without moving the selection
or the filter. Closing the menu first cancels the lookup. When the manual page
itself supplies the candidates, the menu waits for the reply, and a key press
ends the wait early. Each shell keeps the last 32 lists.

Command names show the summary line of their manual page, as `whatis` gives
it, and so do the subcommands in the first argument: after `git`, `rebase`
shows the summary of `git-rebase(1)`. One `whatis` call in the same worker
covers up to 1,024 names, and each shell remembers every answer, including a
command such as `ssh` whose arguments have no pages of their own. The process
IDs that `kill`, `renice`, `strace` and similar commands complete show the
command line of each process, read from `/proc`. The menu filter searches
these descriptions as well as the candidates, so `/sleep` in a `kill` menu
leaves the IDs of `sleep` processes.

The module temporarily changes completion settings while obtaining matches
and restores them before returning. Disabling it restores Tab bindings it
still owns. Custom macros and unrelated Tab functions remain installed.
Callback code stays mapped for
the shell's lifetime because Readline can retain user-created bindings after
the builtin is removed.

## Plugin ownership checks

The native module records function definitions with Bash's own serializer.
Unload uses the same serializer to check the plugin's complete owned-function
set in one calling-shell pass, including readonly attributes. This preflight
only reads definitions and ownership metadata. Alias, segment and completion
checks still finish before removal begins.

An unavailable native action or a failed check runs the original Bash
preflight. That path supplies the existing conflict diagnostic and remains
the fallback when the module is disabled or removed. Both paths preserve
foreign definitions and refuse changed or readonly functions.

## Deferred plugin loading

`load=wait` plugins load after the first prompt is drawn. When the runtime
finds wait plugins pending at the first prompt hook, it asks the module to
install an `rl_pre_input_hook` (`binit_complete wait`). Bash 5.3 leaves that
hook unset; it only uses `rl_startup_hook` for push-line. Readline calls it
after drawing the prompt and before reading input, so typed keys stay in the
terminal buffer and appear afterwards.

The hook chains any earlier hook and does nothing unless
`__binit_wait_pending` is nonzero, `interactive_shell` is set, and
`executing_builtin`, `running_trap` and `parse_and_execute_level` are all
zero. A running builtin covers `read -e`; evaluation inside `bind -x`, a
nested parse or `eval` raises the parse level; a trap sets `running_trap`.
Only the top-level command reader passes. It then runs `__binit_wait_dispatch`
as `bind -x` runs its commands: an unwind frame, saved and restored parser
state, `SEVAL_NOHIST`, Readline signals cleared and set again. The previous
exit status and `$_` are restored, and `rl_forced_update_display` redraws the
prompt and typed input. The dispatch clears the pending flag first, so it runs
at most once.

With `BINIT_WAIT_EDIT=1`, a wait batch can return to Readline between
plugin bodies when terminal input is ready. The redisplay hook drains the
remainder after drawing the edit. The shared terminal teardown hook
finishes a batch when a key binding accepts the line without another
redisplay. Bash's parser and input line state are saved while the batch
resumes. A started batch keeps that acceptance boundary if a key binding
turns the menu off or unloads the builtin.

Disabling or unloading the module restores the previous hook if Binit's is
still current. If the module is absent, or the hook did not run for a prompt,
the next prompt hook loads the pending plugins, so they load at the first
prompt at the latest.

## Alternatives considered

| Approach | Prior art | Decision |
| --- | --- | --- |
| Native module using Readline's completion machinery | [GNU Readline](https://www.gnu.org/software/bash/manual/html_node/Readline-Interaction.html) | Selected. It keeps Readline's quoting, provider retry and cursor restoration. |
| Shell adapter with a separate picker | [fzf-tab-completion](https://github.com/lincheney/fzf-tab-completion) | Not used. Reconstructing word context and provider dispatch adds another compatibility surface. |
| Full replacement editor | [Flyline](https://github.com/HalFrgrd/flyline) | Not used. Completion does not require replacing command-line editing, job control or vi editing. |
| Modified Readline distributed with a private Bash | [Readline completion implementation](https://git.savannah.gnu.org/cgit/readline.git/tree/complete.c) | Not used. It would make a private interpreter a requirement. |

The first renderer experiment used Readline's message area for a multiline
menu. Screen tests showed repeated rows and scrollback growth, so it was
replaced by a renderer with an explicit viewport.

## Interpreter work

The optional interpreter is experimental and independent of the interactive
module. It runs only when selected with `binit run --engine`.
