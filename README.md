# Binit

Binit is a Rust plugin manager for GNU Bash. It runs plugins from a pinned,
verified snapshot and loads each one when it is needed. It also draws a completion
menu, history search and suggestions inside Bash itself, and a completion
that runs in its own process never holds up the line you are typing.

<img alt="A terminal running Binit. Ctrl-R opens the history panel over 13 entries, typing rsync narrows it to two, Down selects the deploy to web1 and Enter puts that command back on the line, highlighted and not yet run." src="docs/images/demo-history.gif" width="800">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/startup-dark.svg">
  <img alt="Binit is ready sooner than Bash-it and Oh My Bash, and later than a plain .bashrc. A new shell loading the same 50 plugins. Binit is scored against Bash-it and Oh My Bash; load=wait and a plain .bashrc with no manager are reported. Ready to type: Binit 21.6 ms, Binit, load=wait 26.7 ms, Bash-it 26.5 ms, Oh My Bash 54.2 ms, Plain .bashrc 16.2 ms. All 50 plugins loaded: Binit 29.1 ms, Binit, load=wait 33.4 ms, Bash-it 32.1 ms, Oh My Bash 64.3 ms, Plain .bashrc 20.3 ms. Binit 0.2.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/startup-light.svg" width="800">
</picture>

Binit, Bash-it and Oh My Bash load the same 50 plugins on one Linux machine, and a plain `.bashrc`
that sources them directly is the control. [Performance](#performance) covers typing and
completion, and the [publication scoreboard](docs/publication-scoreboard.md) describes the method and
the verdict rules. Every number comes from the timing archive attached to each
[release](https://github.com/exochard/binit/releases).

## Install

Binit builds on Linux with Rust and GNU Bash 5.2 or later. From a checkout with
the [build prerequisites](docs/install.md#install-from-source), build and
install with the Rust executable.

```bash
cargo fetch --locked
make build
./target/release/binit install
```

The installer puts `binit` in `~/.local/bin` and prints the startup line.
Pass `--rc-file ~/.bashrc` to add that line in a managed block. The
[installation guide](docs/install.md) covers release archives, upgrades from
0.1.1, and `binit uninstall`.

## Declare plugins

Plugin lines go in `~/.bashrc`, after the init line:

```bash
eval "$(binit init)"
binit plugin user/repo ver=v1.2.0 files=init.bash       # a GitHub repository, pinned
binit plugin ~/src/tool load=command commands=tool      # loads on first use of `tool`
binit plugin ~/src/nvm id=nvm load=wait                 # loads right after the first prompt
```

Run `binit sync`, then `exec bash`. Sync fetches each source, pins it to a full
commit or checksum, and publishes a new generation with every file listed by
digest. A shell checks that generation before sourcing anything and never
touches the network at startup. Existing shells keep the code they started
with.

A plugin loads at startup, at the first prompt, right after the prompt appears,
on first use of a command or completion, on a timer, on an event or when a
watched file changes. Existing functions and aliases keep precedence.
[Plugin interface](docs/plugins.md) lists every source type and key;
[loading and shell effects](docs/runtime-features.md) covers scheduling and
unload.

## Complete and search

Tab opens a menu of Bash's own completions. Arrows, hjkl, Tab and Shift-Tab
move through it, `/` filters, Ctrl-O drills into a highlighted directory, Enter
inserts and Esc cancels. Directories end in `/` and files take their `LS_COLORS`.
When nothing begins with the typed word, Tab looks for it inside names instead:
`cat report` finds `2026-report.pdf`. On a pattern such as `*.log`, Tab lists
the matching files and `*` inserts all of them. Options, commands and
subcommands show the line their manual page gives them (with an opt-in
`--help` fallback via `BINIT_HELP_FALLBACK=1`), `kill` and other process tools
show each process's command, and `/` searches those descriptions too. As you
type, the newest matching history entry, or else a context-aware file,
directory, quoted path or command name, appears as a dim suggestion; Right,
Ctrl-F or End accepts it and Ctrl-Right takes one word. Ctrl-R searches
in-memory, cross-shell and persisted directory history, and Enter inserts the
match without running it. Ctrl-Backspace deletes the previous word. Entries in
`BINIT_ABBREVIATIONS` and `BINIT_ABBREVIATIONS_ANYWHERE` expand as you type,
and with `BINIT_ABBREVIATION_CURSOR=%` a `%` marks where the cursor lands:
`gcmsg` and Space become `git commit -m ""` with the cursor inside the quotes.

Configure editor toggles, highlighting styles, custom patterns, abbreviations,
and prompt segments declaratively in `~/.config/binit/config.toml` and apply
changes live with `binit editor reload`, or toggle features directly with
`binit editor enable|disable <feature>`. For a list of history matches below
the line as you type, set `BINIT_HISTORY_MODE=live` before loading the
history-search plugin. See [live history mode](docs/history.md) for its Tab
behavior.

<img alt="The completion menu shows full Git branch names. Filtering for sta selects feature/startup-cache, and git switch changes to that branch." src="docs/images/demo-branch-switch.gif" width="800">

A completion that takes long can run in a separate process: typing cancels it
and the line stays responsive. [Why a slow completion freezes your
prompt](docs/slow-completions.md) explains the mechanism and its limits, and
[isolated completion providers](docs/completion-providers.md) shows how to
register one. `binit completion off` returns the
current shell to Readline's ordinary completion.

The release embeds modules for Bash 5.2 with Readline 8.2 and Bash 5.3 with
Readline 8.3. Other supported combinations use Readline's ordinary completion.
[Editing](docs/editor.md) and [history](docs/history.md) list every key.

## Update and recover

```bash
binit update --check     # preview Git moves and list local sources
binit update             # refresh local snapshots and Git pins
binit rollback           # use the previous generation in new shells
binit profile            # load and hook time per plugin
BINIT_SAFE=1 bash        # a shell that skips Binit entirely
```

A failed update or sync leaves the current generation in place. New shells
use the updated plugins. To upgrade Binit itself, install the new executable
and run `binit apply`. See [installation](docs/install.md).

[Candidate checks](docs/candidate-checks.md) run your own tests against a prepared
generation before any new shell uses it.

`binit` on its own shows the Binit version, the shell, editor, plugin and
snapshot state, and the commands most work starts from. Inside a shell the
state is live:

```bash
binit                    # status and primary commands
binit plugins            # state, load mode and load time per plugin
binit inspect ID         # source, triggers, requirements and owned names
binit why ID             # why a plugin is loaded, waiting or failed
binit doctor             # state, snapshot and requirement checks
binit help COMMAND       # usage, options and examples
```

## Performance

Typing and completion are compared with ble.sh, which also draws its own completion menu inside
Bash, and with plain Readline as a control. Every scored value comes from the release binary on one
Linux machine (Ryzen 7 9800X3D, GNU Bash 5.3.20) and averages two runs of 20 interleaved pairs.
Editor values are the median of six cells: Emacs and vi, each with three history sizes. The
filmstrip and the nvm chart come from separate, unscored runs on the same machine: tmux sends the
same keys to four shells at once, and each nvm loader starts 15 times.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/typing-dark.svg">
  <img alt="Binit echoes a key in 0.77 ms, close to plain Readline; ble.sh takes 27.1 ms. The slowest 1 in 100 keystrokes (p99), from key press to echo. Scored against ble.sh; plain Readline, which has no menu or suggestions, is reported. Typing a character: Binit 0.77 ms, ble.sh 27.1 ms, Plain Readline 0.66 ms. Deleting a character: Binit 0.77 ms, ble.sh 73.2 ms, Plain Readline 0.65 ms. Binit 0.2.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/typing-light.svg" width="800">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/completion-dark.svg">
  <img alt="A slow completion leaves Binit answering keys in 1.9 ms; one that must run inside the shell makes every editor wait. Typing is scored against ble.sh. Waiting is reported: a completion that changes shell state blocks every editor until it ends. Typing while it runs in its own process, slowest 1 in 20 keys: Binit 1.9 ms, ble.sh 219.6 ms, Plain Readline 199.0 ms. Waiting for one that runs inside the shell: Binit 200.8 ms, ble.sh 236.6 ms, Plain Readline 200.8 ms. Binit 0.2.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/completion-light.svg" width="800">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/filmstrip-dark.svg">
  <img alt="Binit keeps showing what you type while a completion runs. Same keys at the same moment in four shells: deploy, Tab, then staging --dry-run. A host lookup takes 1.5 s. Binit runs it in its own process; the others show nothing until it ends. Completions that run inside the shell, such as Git&#x27;s, make every shell wait, Binit included. Text after &quot;deploy&quot; on each command line: Binit: +0.5 s &quot;stag&quot;, +1.2 s &quot;staging --dr&quot;, +2.0 s &quot;staging --dry-run&quot;, slowest key 0.01 s; ble.sh: +0.5 s &quot;&quot;, +1.2 s &quot;&quot;, +2.0 s &quot;staging --dry-ru&quot;, slowest key 1.49 s; Oh My Bash: +0.5 s &quot;&quot;, +1.2 s &quot;&quot;, +2.0 s &quot;staging --dry-run&quot;, slowest key 1.36 s; Bash-it: +0.5 s &quot;&quot;, +1.2 s &quot;&quot;, +2.0 s &quot;staging --dry-run&quot;, slowest key 1.36 s. Each cell is the line after deploy. Simulated lookup. Binit 0.1.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/filmstrip-light.svg" width="800">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/menus-dark.svg">
  <img alt="Binit accepts and cancels sooner than ble.sh; plain Readline is ahead on a big menu and in-shell accepts. Medians. Own-process accept and cancel are scored against ble.sh; the in-shell accept and plain Readline are reported. Accepting, own process: Binit 0.18 ms, ble.sh 19.7 ms, Plain Readline 0.28 ms. Accepting, inside the shell: Binit 0.27 ms, ble.sh 19.9 ms, Plain Readline 0.17 ms. Cancelling a 1,024-item menu: Binit 13.2 ms, ble.sh 40.7 ms, Plain Readline 2.3 ms. Binit 0.2.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/menus-light.svg" width="800">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/overhead-dark.svg">
  <img alt="Binit adds 5.4 ms over a plain .bashrc; Zinit adds 59.1 ms over plain Zsh. Time a manager adds over the same shell sourcing the same 50 plugins directly. Reported: Zinit runs in Zsh, so this compares managers, not shells. Ready to type: Binit, in Bash 5.4 ms, Zinit, in Zsh 59.1 ms. All 50 plugins loaded: Binit, in Bash 8.8 ms, Zinit, in Zsh 154.2 ms. Binit 0.2.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/overhead-light.svg" width="800">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/nvm-dark.svg">
  <img alt="Binit moves nvm&#x27;s cost from every new shell to the first node command. nvm v0.41.0 with Node 26 as the default, loaded by each tool&#x27;s own nvm support. Each loader ran with and without nvm; medians of 15 interleaved launches. Reported, not scored. What nvm adds to a new shell: Binit 2.2 ms, Oh My Bash 25.7 ms, Bash-it 39.7 ms, Plain .bashrc 23.2 ms. First node --version: Binit 28.0 ms, Oh My Bash 2.5 ms, Bash-it 3.4 ms, Plain .bashrc 2.5 ms. Binit 0.1.0 on one Linux machine: Ryzen 7 9800X3D, GNU Bash 5.3.20." src="docs/images/nvm-light.svg" width="800">
</picture>

### Where Binit is slower

- A `~/.bashrc` that sources the same 50 plugins directly is ready to type 5.4 ms sooner (16.2 ms
  against 21.6 ms). That is the cost of Binit's runtime, which checks the generation before
  sourcing anything. Zinit adds 59.1 ms over Zsh doing the same.
- Putting every plugin on `load=wait` makes the shell ready to type 5.1 ms later than loading them
  at startup (26.7 ms against 21.6 ms).
- With nvm loaded on first use, the first `node` command in a new shell takes 28.0 ms, against
  2.5 ms where nvm loaded at startup.
- Plain Readline returns after a cancelled 1,024-item completion 5.7 to 5.9 times sooner (2.2 to
  2.3 ms against 13.2 ms).
- A completion that has to run inside the shell takes as long as with plain Readline, and accepting
  it takes 0.26 to 0.29 ms against 0.17 to 0.18 ms.

### Not measured yet

- Compatibility with unmodified popular plugins. A development run passed the same four
  (bash-completion, fzf, Git completion and nvm) under Binit, Bash-it and Oh My Bash; it is not
  release evidence.
- Other machines, ARM64, and the time a terminal takes to draw.

## Limits

- Linux x86_64 only in 0.1.
- Plugins are Bash code with your shell's full authority. Pins and digests
  detect changed files; they do not vouch for an author.
- `binit unload` removes the functions, aliases, completions and prompt
  segments a plugin added, if they are unchanged. Variables, exports and other
  side effects stay.
- `binit run --engine` selects an experimental Bash build. It has not met its
  25% speed target, so `binit run` uses `/bin/bash` by default.

## Project

Binit is vibe-engineered: it is written with AI coding agents, and every
change lands with the tests and measurements behind it. The
[documentation](docs/README.md) explains how it works.
[CONTRIBUTING.md](CONTRIBUTING.md) has the build and test setup, and
[SECURITY.md](SECURITY.md) explains how to report a vulnerability.

Binit's original code is under the [MIT license](LICENSE). GNU Bash and
Readline keep their GPL terms; [licensing](docs/licensing.md) explains what
each release archive contains.
