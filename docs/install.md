# User-local installation

## Install from an extracted archive

From the directory of a verified archive that includes the Rust installer,
run `./bin/binit install`. It installs the executable in `~/.local/bin` and
prints the startup line. Pass `--rc-file ~/.bashrc` to add that line in a
managed block.

In a terminal, slower installs, removals, and plugin source fetches
(`binit sync`, `binit update`, and `binit update --check`) show live
progress with a braille spinner; source fetches display one row per
repository with a progress bar, percentage, received size, and resolved
pin. Set `BINIT_PROGRESS=0` to disable the animation or `NO_COLOR=1` for
uncolored output. Output to pipes, files, or `TERM=dumb` stays plain.

## Install the published 0.1.1 release

Binit 0.1.1 requires Linux, glibc 2.34 or newer, and GNU Bash 5.2 or later.
Download the archive for `x86_64` or `aarch64` and `SHA256SUMS` from the
[release](https://github.com/exochard/binit/releases/tag/v0.1.1).

```bash
archive="binit-0.1.1-linux-$(uname -m)"
sha256sum -- "$archive.tar.gz" | grep -Fx -f - SHA256SUMS &&
  tar -xzf "$archive.tar.gz" &&
  (
    cd "$archive" &&
    python3 -I install.py --binary "$PWD/bin/binit"
  )
```

The 0.1.1 archive includes its original Python installer. Installation
prints the startup line to add to `~/.bashrc`.

## Install from source

Prerequisites: Rust and Cargo, a C compiler, and the Bash and Readline
development headers for the default native module. Without the headers the
build fails; build with `--no-default-features` to skip the module.

```bash
cargo fetch --locked
make build
./target/release/binit install
```

`make build` runs Cargo with `--offline`, so `cargo fetch --locked` must
download the dependencies first.

The default destination is `~/.local/bin/binit`. Installation prints the exact
startup line. It leaves startup files alone unless one is explicitly selected:

```bash
./target/release/binit install --rc-file ~/.bashrc
```

This adds a marked initialization block after backing up an existing file.
Put plugin declarations after that block. Run `binit sync` from an initialized
shell, then open a new shell to use its prepared generation.

`--prefix PATH` selects another installation root; relative and `~` paths are
accepted. `--binary PATH`
selects a built executable, including one under a custom Cargo target
directory. An existing unrelated `bin/binit`, changed owned executable, or
modified startup block is refused. Symlink components are refused, as is any
path component owned by neither you nor root.

The receipt is stored at `PREFIX/share/binit/install.json`. With the default
prefix that directory, `~/.local/share/binit`, is also Binit's default state
directory. Repeating the installation with unchanged inputs does nothing. An upgrade retains the
previous executable as a timestamped backup. Startup-file and receipt write
failures restore the prior installation. Backups remain available for review.

## Upgrade an existing installation

Download and verify the new release archive, then run its installer with the
same prefix you used before. Include the same `--rc-file` if the installer
manages your startup block. If you added the initialization line yourself,
leave it in place.

Run `binit apply` in an initialized Bash session to refresh the runtime and
editor in the active generation while keeping the existing plugin snapshots.
Open a new Bash session to use that generation. Run `command binit --version`
to check the installed executable.

`binit update` refreshes declared local plugins and Git revisions. Run
`binit sync` after editing plugin declarations. Open a new Bash session
to use the selected generation.
`binit rollback` selects the previous plugin generation.

## Uninstall

```bash
command binit uninstall
```

For 0.1.1, run `python3 -I install.py --uninstall` from that release's archive.
The `command` prefix reaches the new executable from shells initialized by
an older release.
Use the same `--prefix` if a custom root was installed. Uninstall removes the
unchanged recorded executable and exact owned initialization block. It keeps
plugin state, backups and custom declarations. Remove or guard those plugin
declarations separately if Binit is no longer on PATH. Changed files are
preserved and reported instead of being overwritten or deleted.

## Supported builds

The archives include modules for Bash 5.2 with Readline 8.2 and Bash 5.3 with
Readline 8.3. A shell with a different combination uses ordinary Readline
completion. Build with matching headers to enable the native editor for
another supported combination. See [Contributing](../CONTRIBUTING.md) for the
build inputs.
