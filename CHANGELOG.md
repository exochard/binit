# Changelog

Changes are grouped by release following [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## 0.2.0 - 2026-12-06

### Added

- Suggestions include commands other open shells saved to `HISTFILE`, read
  at the first key of each line; before, a command run in another terminal
  was suggested only after a new shell started. A command purged from the
  file with `history -c` and `history -w` is no longer suggested.
- Ctrl-L clears the screen in vi insert mode too, where Readline inserts it
  as text, while it still has that default binding.
- Added `binit editor report`. After Ctrl-C on a line that looked wrong, it
  saves what the editor showed for that line to a private file: the line,
  cursor, prompt, colors of each word, the suggestion or why there was none,
  why the overlays were left to Readline, and the settings and keys involved.
- Added abbreviations: entries of a `BINIT_ABBREVIATIONS` associative array
  expand in command position when Space or Enter follows them, so history
  keeps the full command.
- Options in the completion menu show their description from the command's
  manual page. A command with no completion of its own, such as `jq --s`,
  offers the options its manual page lists.
- Command names and subcommands such as `git rebase` show the summary of
  their manual page in the completion menu, and process IDs for `kill` and
  similar commands show each process's command line. The menu filter also
  searches these descriptions.
- Tab on a pattern such as `*.log` lists the files it matches; `*` in that
  menu inserts all of them. A pattern without matches is retried with a
  trailing `*`. A word ending in fzf's `**` trigger is left to fzf.
- Added a fallback to the completion menu: when no candidate begins with the
  typed word, Tab opens the menu filtered by that text as a substring, then
  as letters in order.
- Marked directories with `/` in the completion menu and colored filename
  candidates from `LS_COLORS`.
- Added the `path` suggestion strategy, on by default after `history`. When
  history has no match, the rest of a file or command name that the last
  word begins appears as the suggestion, looked up in a separate process.
- Added word-at-a-time acceptance of suggestions with Ctrl-Right, Alt-Right
  and, in Emacs mode, Alt-F.
- Added `binit install` and `binit uninstall`. The executable handles setup
  and reads installation receipts from earlier releases.
- Added a command guide and per-command help in initialized shells.
- Added per-plugin completion controls, a summary of recorded effects, and
  support for reviewing the plugin changes in a candidate generation.
- Added `binit candidate restore ID --pick` to stage a plugin snapshot from a
  verified generation for review.
- Added `binit plugins --session` to compare the running shell's plugins with
  the next shell's configuration, including why a plugin could not load.
  Add `--json` for a machine-readable comparison.
- Added `binit sync --stage` to prepare the current plugin declarations for
  candidate review before selecting them for new shells.
- Added an opt-in timeline for plugin loads and hooks. Set `BINIT_LOGS=1`
  before initialization, then run `binit logs` to inspect the session.
- Added optional minimum Binit versions for plugin packages.
- Added cancellable prompt workers, configurable history and suggestions,
  and richer Bash syntax highlighting in grammar-enabled builds.
- Added an opt-in wait policy that lets Readline process queued input between
  deferred plugin loads.
- Added live fetch progress to `binit sync`, `binit update`, and
  `binit update --check`. Every declared plugin line (local, Git, or
  remote asset) gets a row in declaration order, with a progress bar and
  pin for Git fetches and clean pause/resume around SSH prompts and
  hooks.

### Changed

- Made extended highlighting the default. `BINIT_HIGHLIGHT_EXTENDED=0`
  keeps the syntax colors without command and path checks.
- Extended highlighting underlines every argument that names an existing
  file, and the word being typed while it begins one. It reads aliases
  through to their expansion, colors the command after `sudo`, `env`,
  `time` and similar commands, and colors test operators, arithmetic
  delimiters, `$'...'` strings, descriptor duplication and function names.
- Unified CLI, shell runtime, progress, and native editor styling onto a
  shared palette and formatting module (`NO_COLOR` and dumb terminals
  suppress ANSI color codes; `--json` output is unchanged).
- Shortened human-facing snapshot, commit, and digest identifiers to
  7-character prefixes, replaced uppercase microsecond headers with
  scaled units (`us`, `ms`, `s`), and led status messages with the
  outcome.
- Highlighted matching query characters in the native history panel and
  completion menu, formatted history timestamps as relative times,
  omitted `exit 0` noise while showing non-zero exit codes and slow
  durations (`>= 1s`), and replaced standalone `?` with `? keys`.
- Switched default inline autosuggestion ghost text to `dim-italic`
  (adding `dim-italic` and `italic` options to `BINIT_SUGGESTION_STYLE`)
  and aligned default syntax highlight roles to the same palette.
- Grouped the command guide by workflow and added terminal progress to
  install and uninstall.
- Made bare `binit update` refresh declared local plugins along with Git pins.
- Showed sample numbers during interactive candidate checks and reported
  cancellation after Ctrl-C. Set `BINIT_PROGRESS=0` for plain output.
- Reduced the work of creating and checking a generation's startup
  verification stamp.
- Extended Ctrl-R to search the shell's full in-memory history and show up to
  1,000 distinct matches, newest first.

### Fixed

- Resizing a terminal that reflows text, such as Kitty or tmux, no longer
  leaves clipped copies of a multi-line prompt's first line on screen.
  The redraw now counts the rows that line takes at the new width, and
  handles a prompt that ends its first line with `\r\n`.
- With `set -b`, a finished job's notice no longer breaks the line being
  typed: Binit prints it above the prompt and redraws the line.
- Stopped marking the command word being typed as missing while a command
  begins with it: `gre` stays the command color until it is finished, and
  turns red only when no alias, function, builtin, keyword or program in
  `PATH` begins with it.
- Suggestions now search the whole history instead of the newest 1,000
  entries, so `git st` still suggests a `git status` run long ago. An entry
  too long to display or holding control characters is skipped; before, it
  hid every older match.
- Colored continuation lines. After Enter on an open quote, a `for` line or a
  here-document, the next line is colored as part of the whole command;
  before, it was not colored at all.
- Ended commands quietly when their output pipe closes, as in
  `binit status | head`, instead of panicking.
- Stopped extended highlighting from marking URLs, Git refs and other
  arguments that name no file as missing paths. A file that `>` creates is
  red only when its directory is missing.
- Kept colors on lines that start with an alias containing pipes, quotes or
  expansions.

- Preserved queued input during a native prompt wait and restored terminal
  state on cancellation.
- Preserved argument highlighting after simple aliases.
- Made version flags work in initialized shells.
- Loaded verified plugin declarations in `binit shell` even when their original
  sources are unavailable.

## 0.1.1

- Include native editor modules for Bash 5.2 with Readline 8.2 and Bash 5.3
  with Readline 8.3.
- Build Linux archives on AlmaLinux 9 for glibc 2.34 or newer. Add an ARM64
  archive alongside x86_64.
- Show full names in the completion menu for Git branches and other
  non-filename candidates.
- Print the version with `binit --version` or `binit -V`. Keep completion
  commands quiet when Bash has no completion specification for the command.

## 0.1.0 - 2026-11-20

The first release, for Linux x86_64 with glibc 2.39 or newer and GNU Bash 5.2
or later. The built-in editor module targets Bash 5.3 with Readline 8.3; other
supported Bash versions keep Readline's completion.

### Added

- Plugin lines in `~/.bashrc` and `binit sync`, which pins the declared local,
  Git, release-asset and snippet sources into a verified generation. Shell
  startup reads only that generation and never uses the network.
- `binit rollback` selects the previous verified generation for new shells, and
  `BINIT_SAFE=1` starts a recovery shell that skips initialization.
- Candidate generations and reviewed candidate checks, so a configuration can be
  prepared and tested before new shells use it.
- Load timing per plugin: at startup, at the first prompt, right after the
  prompt (`load=wait`), on first use of a command or completion, on a timer, on
  an event or when a watched file changes. `binit unload` removes the
  functions, aliases, prompt segments and completions a plugin added, if they
  are unchanged; assignments, exports and other side effects stay.
- A native completion menu that reuses Bash's completion definitions and
  quoting, with filtering, grid movement and hjkl keys. Esc closes it after
  waiting 10 ms for the rest of a split key sequence (`BINIT_ESCAPE_MS`).
- History search and history suggestions through the same native module, plus
  optional syntax highlighting when the build includes a grammar.
- Isolated completion providers that run outside the shell process, so typing
  cancels a slow completion instead of waiting for it.
- `binit profile` reports load and hook time per plugin; `binit diagnose`
  reruns reviewed fixtures in a private copy and attributes their time.
- Ctrl-Backspace deletes the previous word in Emacs and vi insert modes,
  including terminals that send Ctrl-H for it.

### Measured

On one Linux machine with the same 50 plugins, a new shell was ready to type in
22.4 ms, against 31.2 ms for Bash-it and 69.8 ms for Oh My Bash. Against
ble.sh editing the same command lines, the slowest keystroke (p99) took
0.21 ms against 28.6 ms, and cancelling a 1,024-item completion menu took
13.7 ms against 33.1 ms. Binit won all 34 scored comparisons in both runs; the
results archive attached to the release has each one.

### Known limits

- Linux x86_64 only. ARM64 builds are not part of 0.1.
- Under heavy host load, interactive test runs have occasionally seen a shell
  stop answering after Ctrl-C. The cause is unknown; 4,800 later shells did not
  reproduce it.
