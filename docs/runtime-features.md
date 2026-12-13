# Loading and shell effects

Plugin declarations can schedule work from the calling Bash:

```bash
binit plugin ~/src/a id=a load=timed delay_ms=500
binit plugin ~/src/b id=b load=event event=project-ready
binit plugin ~/src/c id=c load=watch watch="$HOME/.config/tool/settings"
binit plugin ~/src/d id=d load=timed delay_ms=500 when=tool_ready
```

Timed values are milliseconds, limited to one day. With the native module, timed work also dispatches at an idle top-level prompt
with an empty input line. Checks run at most four times per second. Work stays
in the calling shell; it is suppressed during `read -e`, traps and completion.
Without the module, a timed plugin loads on the first prompt or
`binit dispatch` after its deadline. An event plugin loads
when `binit emit EVENT` is called. A watch plugin loads after an observed change
to a declared file; checks run at prompts, on `binit dispatch`, and through native idle polling. Watched paths
are comma-separated absolute paths. A missing file is watched for creation.

`when=FUNCTION` names a shell function that receives the plugin ID. Until it
exists and returns success, the plugin stays pending. A timed or changed-file
trigger remains eligible and is retried on a later dispatch. An event must be
emitted again. Conditions and plugins run in the current shell with the user's
authority. Startup does no acquisition; plugin or condition code can still
perform actions of its own.

With `BINIT_WAIT_EDIT=1`, queued input can be displayed between wait
plugins even when an earlier condition stays pending. The waiting tail
still finishes before command execution. The earlier condition is tried
again at a later prompt.

## Lifecycle callbacks

Register existing shell functions before the plugin loads:

```bash
before_tool() { printf 'loading %s\n' "$1"; }
after_tool() { printf '%s: %s\n' "$1" "$2"; }
binit on before-load tool before_tool
binit on after-load tool after_tool
binit off after-load tool after_tool
```

Callbacks receive the plugin ID; after-load also receives `loaded` or `failed`.
A failing before-load callback prevents sourcing. A failing after-load callback
marks the load failed. Previously sourced shell effects may remain on failure.

## Reports and unload

`binit plugins` in an initialized shell lists each plugin's state, load
mode, load time and recorded reason. `binit why ID` gives the reason for
one plugin's state: its trigger, each required command resolved to a path or
`missing`, each dependency's state, the `when` condition and one command
that acts on it, such as `binit load ID`.

Use `binit plugins --session` to compare live plugin state and load rules
with the catalog selected for the next shell. Add `--json` to get both
generation IDs and each plugin's current and next state as JSON.

`binit sync`, `binit update`, and `binit update --check` show one row per
declared plugin line (local, Git, or remote asset) in declaration order
in a terminal. A row names its phase as it moves through the work Binit
does for that line:

| Phase | Work |
| --- | --- |
| `queued` | Waiting its turn |
| `fetching` | Git transfer, with a bar, percentage, and received size |
| `resolving` | Git resolving deltas after the transfer |
| `fetched` | Transfer done; the package is not built yet |
| `snapshotting` | Building the plugin's files for the next snapshot |
| `running atclone`, `running atpull` | The line's hook |

Each row ends in one state: its pin or `local`, then a word such as
`synced`, `unchanged`, `up to date`, `refreshed`, `pinned`, or
`from 1a2b3c4`, and the time when it took 0.1 seconds or more. A failed
row reads `failed` with the reason. The new snapshot is published once
for the whole run, after the rows, and the last line names it:

```
updated 9 plugins  0.1s
✓ git-prompt           local    unchanged
✓ git-completion       local    unchanged
✓ project-context      local    unchanged
✓ directory-jump       local    unchanged
✓ history-search       local    unchanged
✓ syntax-highlighting  local    unchanged
✓ autosuggestions      local    unchanged
✓ alpha-helper         092ebcf  up to date
✓ beta-helper          eb8e06e  up to date  0.1s
  snapshot cedca0e
```

When a row fails, the header reads `update stopped` with the count done.
Rows that never ran read `not run`, and a fetched row whose package was
not built keeps `fetched`. Ctrl-C or `SIGTERM` replaces the live rows
with one `sync stopped`, `update stopped`, or `check stopped` line and
shows the cursor again.

Plugins that `update` leaves in place get one note each after the rows,
such as `7 local plugins refresh when binit update runs` under
`update --check`, or the `binit sync` step that moves a pinned plugin.

The bar is left out below 60 columns or when the row would not fit, and a
short terminal shows the running rows and a count of the queued ones.
Drawing pauses and clears while SSH asks for a password or host key, or
while an `atclone` or `atpull` hook runs, and resumes afterwards.

| Setting | Effect |
| --- | --- |
| `BINIT_PROGRESS=0` | No rows; the plain output |
| `BINIT_REDUCED_MOTION=1` | No spinner or moving bar: a fixed `▸` marks the working rows, and a row is drawn again only when its phase or percentage changes |
| `NO_COLOR=1` | The same rows without color |
| A locale that is not UTF-8 | ASCII marks: `+` done, `x` failed, `-` waiting, an ASCII spinner or `>` with reduced motion, and a `#` bar |

Pipes, files, and `TERM=dumb` get the plain output. `BINIT_REDUCED_MOTION`
also stills the one-line spinner of `binit install` and candidate checks.

Set `BINIT_LOGS=1` before `binit init` to keep the last 256 lifecycle events
in the current shell. `binit profile --timeline` and `binit logs` show the
same timeline. `binit logs --json` also gives the dropped event count.
Offsets start at Binit initialization. The module reads a monotonic clock.
Without it, the timeline uses Linux uptime at 10 ms resolution. A first
prompt-dispatch event measures the shell hook before terminal output.
The records carry plugin IDs, outcomes and fixed reason codes. Command
arguments, history and variable values stay out of the timeline.

`binit report ID` lists new simple-named functions and aliases observed during
the source call, and owned Binit prompt segments. It does not claim replacements of definitions that existed
before loading. `binit unload ID` first checks the recorded definitions and
declared completion specifications. It refuses a changed definition, a readonly
function or a loaded dependant before removing anything. Unchanged recorded functions,
aliases, owned prompt segments, declared completions and Binit prompt/directory subscriptions are
removed. A later `binit load ID` explicitly reloads an unloaded plugin.

Set `BINIT_REPORT_EFFECTS=1` before a plugin loads to compare its entry's
shell state before and after sourcing. The report adds changes to simple
functions, completion specifications, variables and Readline bindings. It
shows variable names and attributes. A change marked `modified` differs
from the state immediately after loading. Shell tracing can skip capture.

With capture enabled, unload can also restore ordinary functions that the
plugin replaced or removed. It keeps later edits and leaves functions with
overlapping or nested ownership in place. Variable and binding changes are
observations. A failed source can leave partial effects. Use a fresh recovery
shell when you need a clean shell.

In an initialized Bash, press Tab after `binit` to find commands and options.
Plugin IDs for `report` and `unload` come from the current shell. Management
commands such as `inspect` complete IDs from the selected generation.

`binit completions list` lists declared completion names and their owner.
`binit completions disable NAME` removes an owned specification;
`binit completions enable NAME` restores it. Both refuse to replace a
specification changed by the user. Other completion definitions are untouched.
