//! Binit's own commands, described once. Help, the overview, `__complete` and the syntax
//! highlighter's command table in native/highlight.c all read from here.

/// What a positional argument or an option value is, which decides its completion.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Arg {
    /// An option that takes no value.
    None,
    Directory,
    File,
    /// A plugin ID from the selected snapshot.
    Id,
    /// A plugin ID known to the running shell.
    LiveId,
    /// A completion name registered in the running shell.
    Completion,
    /// A job count from 1 to 8.
    Count,
    /// One of Binit's own commands.
    Command,
    Choice(&'static [&'static str]),
    /// `KEY=VALUE` settings on a plugin line.
    Setting,
    /// Free text, such as a function name or a search term.
    Text,
}

/// Where a command runs: through the executable, or as part of an initialized shell.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Scope {
    Manager,
    Shell,
}

/// The sections of the bare `binit` overview.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Section {
    Manage,
    Inspect,
    Shell,
}

impl Section {
    pub(crate) const ALL: [Section; 3] = [Section::Manage, Section::Inspect, Section::Shell];

    pub(crate) fn title(self) -> &'static str {
        match self {
            Section::Manage => "manage",
            Section::Inspect => "inspect",
            Section::Shell => "shell",
        }
    }
}

#[derive(Debug)]
pub(crate) struct Flag {
    pub(crate) name: &'static str,
    pub(crate) arg: Arg,
    /// Placeholder for the value in help, such as `N` or `FILE`.
    pub(crate) value: &'static str,
    pub(crate) summary: &'static str,
    /// Offered only once this option is on the line, as `--json` after `--session`.
    pub(crate) after: Option<&'static str>,
    /// Options that cannot appear together with this one.
    pub(crate) excludes: &'static [&'static str],
    /// Offered in place of a required argument, as `--plugin ID` for a completion name.
    pub(crate) alternative: bool,
    /// Accepted but internal: the shell runtime passes it; help and completion leave it out.
    pub(crate) hidden: bool,
}

const fn flag(name: &'static str, summary: &'static str) -> Flag {
    Flag {
        name,
        arg: Arg::None,
        value: "",
        summary,
        after: None,
        excludes: &[],
        alternative: false,
        hidden: false,
    }
}

const fn valued(name: &'static str, value: &'static str, arg: Arg, summary: &'static str) -> Flag {
    Flag {
        arg,
        value,
        ..flag(name, summary)
    }
}

const fn after(mut option: Flag, earlier: &'static str) -> Flag {
    option.after = Some(earlier);
    option
}

const fn excludes(mut option: Flag, other: &'static [&'static str]) -> Flag {
    option.excludes = other;
    option
}

const fn alternative(mut option: Flag) -> Flag {
    option.alternative = true;
    option
}

const fn hidden(mut option: Flag) -> Flag {
    option.hidden = true;
    option
}

#[derive(Debug)]
pub(crate) struct Positional {
    pub(crate) name: &'static str,
    pub(crate) arg: Arg,
    pub(crate) required: bool,
    pub(crate) repeat: bool,
}

const fn required(name: &'static str, arg: Arg) -> Positional {
    Positional {
        name,
        arg,
        required: true,
        repeat: false,
    }
}

const fn optional(name: &'static str, arg: Arg) -> Positional {
    Positional {
        name,
        arg,
        required: false,
        repeat: false,
    }
}

const fn repeated(name: &'static str, arg: Arg) -> Positional {
    Positional {
        name,
        arg,
        required: false,
        repeat: true,
    }
}

/// Arguments and options of a command or of one of its subcommands.
#[derive(Debug)]
pub(crate) struct Form {
    pub(crate) name: &'static str,
    pub(crate) summary: &'static str,
    pub(crate) args: &'static [Positional],
    pub(crate) flags: &'static [Flag],
    /// Options stop at the first argument, as for `run SCRIPT ARG...`.
    pub(crate) options_first: bool,
}

const fn form(name: &'static str, summary: &'static str) -> Form {
    Form {
        name,
        summary,
        args: &[],
        flags: &[],
        options_first: false,
    }
}

const fn with(mut form: Form, args: &'static [Positional], flags: &'static [Flag]) -> Form {
    form.args = args;
    form.flags = flags;
    form
}

/// A line in the bare `binit` overview: the section, its order there, the words shown and a
/// short summary.
#[derive(Debug)]
pub(crate) struct Primary {
    pub(crate) section: Section,
    pub(crate) rank: u8,
    pub(crate) shown: &'static str,
    pub(crate) summary: &'static str,
}

#[derive(Debug)]
pub(crate) struct Command {
    pub(crate) scope: Scope,
    pub(crate) form: Form,
    pub(crate) usage: &'static [&'static str],
    pub(crate) subcommands: &'static [Form],
    pub(crate) examples: &'static [&'static str],
    pub(crate) notes: &'static [&'static str],
    pub(crate) primary: Option<Primary>,
}

impl Command {
    pub(crate) fn name(&self) -> &'static str {
        self.form.name
    }

    pub(crate) fn summary(&self) -> &'static str {
        self.form.summary
    }
}

const fn command(scope: Scope, form: Form, usage: &'static [&'static str]) -> Command {
    Command {
        scope,
        form,
        usage,
        subcommands: &[],
        examples: &[],
        notes: &[],
        primary: None,
    }
}

const fn manager(form: Form, usage: &'static [&'static str]) -> Command {
    command(Scope::Manager, form, usage)
}

const fn shell(form: Form, usage: &'static [&'static str]) -> Command {
    command(Scope::Shell, form, usage)
}

const fn subcommands(mut command: Command, forms: &'static [Form]) -> Command {
    command.subcommands = forms;
    command
}

const fn examples(mut command: Command, lines: &'static [&'static str]) -> Command {
    command.examples = lines;
    command
}

const fn notes(mut command: Command, lines: &'static [&'static str]) -> Command {
    command.notes = lines;
    command
}

const fn primary(
    mut command: Command,
    section: Section,
    rank: u8,
    shown: &'static str,
    summary: &'static str,
) -> Command {
    command.primary = Some(Primary {
        section,
        rank,
        shown,
        summary,
    });
    command
}

/// Options that come before the command word. Only `--state` takes a value.
pub(crate) const GLOBAL_OPTIONS: &[Flag] = &[
    valued("--state", "DIR", Arg::Directory, "state directory"),
    flag("--help", "command list"),
    flag("--version", "version"),
];

const ID: &[Positional] = &[required("ID", Arg::Id)];
const LIVE_ID: &[Positional] = &[required("ID", Arg::LiveId)];
const JSON: &[Flag] = &[flag("--json", "machine-readable output")];
const LOAD_MODES: &[&str] = &[
    "startup",
    "prompt",
    "wait",
    "command",
    "completion",
    "timed",
    "event",
    "watch",
];
pub(crate) const PLUGIN_KEYS: &[&str] = &[
    "id=",
    "files=",
    "bin=",
    "load=",
    "commands=",
    "completions=",
    "requires=",
    "depends=",
    "delay_ms=",
    "event=",
    "when=",
    "watch=",
];
const EDITOR_FEATURES: &[&str] = &[
    "menu",
    "highlighting",
    "suggestions",
    "history",
    "abbreviations",
    "keys",
];
const PLAN_FLAGS: &[Flag] = &[
    flag("--json", "machine-readable output"),
    flag("--no-trace", "skip function tracing"),
];

pub(crate) const COMMANDS: &[Command] = &[
    primary(
        examples(
            manager(
                with(
                    form("add", "add a local plugin"),
                    &[required("PATH", Arg::File)],
                    &[flag("--disabled", "add it disabled")],
                ),
                &["binit add PATH [--disabled]"],
            ),
            &["binit add ~/src/workspace", "binit add ./tool --disabled"],
        ),
        Section::Manage,
        0,
        "add PATH",
        "add a local plugin",
    ),
    examples(
        manager(
            with(form("enable", "enable a plugin"), ID, &[]),
            &["binit enable ID"],
        ),
        &["binit enable git-prompt"],
    ),
    examples(
        manager(
            with(form("disable", "disable a plugin"), ID, &[]),
            &["binit disable ID"],
        ),
        &["binit disable git-prompt"],
    ),
    examples(
        manager(
            with(form("remove", "remove a plugin"), ID, &[]),
            &["binit remove ID"],
        ),
        &["binit remove git-prompt"],
    ),
    primary(
        notes(
            examples(
                manager(
                    with(
                        form("update", "refresh plugin sources"),
                        &[repeated("ID", Arg::Id)],
                        &[
                            excludes(flag("--check", "preview Git moves"), &["--stage"]),
                            excludes(
                                flag("--stage", "stage the update as a candidate"),
                                &["--check"],
                            ),
                            valued(
                                "--jobs",
                                "N",
                                Arg::Count,
                                "1 to 8 parallel fetches (default 4)",
                            ),
                        ],
                    ),
                    &[
                        "binit update [--check | --stage] [--jobs N] [ID...]",
                        "binit update [--stage] ID [PATH]",
                    ],
                ),
                &["binit update --check", "binit update --stage --jobs 8"],
            ),
            &["ID PATH snapshots a local source for a catalog plugin"],
        ),
        Section::Manage,
        2,
        "update --check",
        "preview updates",
    ),
    primary(
        examples(
            manager(
                with(
                    form("plugins", "plugin state and load time"),
                    &[],
                    &[
                        flag("--session", "this shell beside the next"),
                        after(flag("--json", "machine-readable output"), "--session"),
                        hidden(flag("--stdin", "")),
                    ],
                ),
                &["binit plugins [--session [--json]]"],
            ),
            &["binit plugins", "binit plugins --session --json"],
        ),
        Section::Inspect,
        0,
        "plugins",
        "state and load time",
    ),
    primary(
        examples(
            manager(
                with(
                    form("inspect", "source, triggers and owned names"),
                    ID,
                    &[hidden(flag("--stdin", ""))],
                ),
                &["binit inspect ID"],
            ),
            &["binit inspect git-prompt"],
        ),
        Section::Inspect,
        1,
        "inspect ID",
        "source and ownership",
    ),
    primary(
        examples(
            manager(
                with(
                    form("why", "why a plugin is in its state"),
                    ID,
                    &[hidden(flag("--stdin", ""))],
                ),
                &["binit why ID"],
            ),
            &["binit why nvm"],
        ),
        Section::Inspect,
        2,
        "why ID",
        "reason for its state",
    ),
    examples(
        manager(
            form("shell", "open a shell on the current snapshot"),
            &["binit shell"],
        ),
        &["binit shell", "BINIT_SAFE=1 binit shell"],
    ),
    examples(
        manager(
            form("apply", "republish the current plugins"),
            &["binit apply"],
        ),
        &["binit apply"],
    ),
    examples(
        manager(
            with(
                form("diagnose", "run checks with tracing"),
                &[required("PLAN", Arg::File)],
                PLAN_FLAGS,
            ),
            &["binit diagnose PLAN [--json] [--no-trace]"],
        ),
        &[
            "binit diagnose checks.toml",
            "binit diagnose checks.toml --json",
        ],
    ),
    primary(
        examples(
            manager(
                with(
                    form("doctor", "state, snapshot and plugin checks"),
                    &[optional("PLAN", Arg::File)],
                    &[flag("--no-trace", "skip function tracing")],
                ),
                &["binit doctor [PLAN [--no-trace]]"],
            ),
            &["binit doctor", "binit doctor checks.toml"],
        ),
        Section::Inspect,
        3,
        "doctor",
        "health checks",
    ),
    primary(
        notes(
            examples(
                subcommands(
                    manager(
                        form("candidate", "stage, check and select a snapshot"),
                        &[
                            "binit candidate prepare CONFIG",
                            "binit candidate restore ID [--from GENERATION | --pick]",
                            "binit candidate check PLAN",
                            "binit candidate diff [--files]",
                            "binit candidate history [--json]",
                            "binit candidate select [--base GEN --generation GEN --receipt SHA256]",
                            "binit candidate status [--json]",
                        ],
                    ),
                    &[
                        with(
                            form("prepare", "stage a snapshot from a config file"),
                            &[required("CONFIG", Arg::File)],
                            &[],
                        ),
                        with(
                            form("restore", "stage one plugin from an earlier snapshot"),
                            ID,
                            &[
                                excludes(
                                    valued(
                                        "--from",
                                        "GENERATION",
                                        Arg::Text,
                                        "snapshot to restore from",
                                    ),
                                    &["--pick"],
                                ),
                                excludes(flag("--pick", "choose the snapshot"), &["--from"]),
                            ],
                        ),
                        with(
                            form("check", "run checks on the candidate"),
                            &[required("PLAN", Arg::File)],
                            &[],
                        ),
                        with(
                            form("diff", "review staged changes"),
                            &[],
                            &[flag("--files", "list changed files")],
                        ),
                        with(form("history", "earlier candidates"), &[], JSON),
                        with(
                            form("select", "use the checked candidate"),
                            &[],
                            &[
                                valued("--base", "GEN", Arg::Text, "expected current snapshot"),
                                valued("--generation", "GEN", Arg::Text, "candidate snapshot"),
                                valued("--receipt", "SHA256", Arg::Text, "check receipt digest"),
                            ],
                        ),
                        with(form("status", "candidate and its checks"), &[], JSON),
                    ],
                ),
                &["binit candidate diff", "binit candidate check checks.toml"],
            ),
            &["a shell keeps its snapshot; select sets the one new shells use"],
        ),
        Section::Manage,
        4,
        "candidate select",
        "use checked snapshot",
    ),
    primary(
        examples(
            manager(
                with(
                    form("diff", "review staged changes"),
                    &[],
                    &[flag("--files", "list changed files")],
                ),
                &["binit diff [--files]"],
            ),
            &["binit diff", "binit diff --files"],
        ),
        Section::Manage,
        3,
        "diff",
        "review staged changes",
    ),
    examples(
        manager(
            with(
                form("prepare", "build a snapshot from a config file"),
                &[required("CONFIG", Arg::File)],
                &[],
            ),
            &["binit prepare CONFIG"],
        ),
        &["binit prepare plugins.toml"],
    ),
    examples(
        manager(
            form("init", "print the shell startup line"),
            &["binit init"],
        ),
        &["eval \"$(binit init)\""],
    ),
    examples(
        manager(
            form("status", "plugins of the current snapshot"),
            &["binit status"],
        ),
        &["binit status"],
    ),
    primary(
        examples(
            manager(
                form("rollback", "use the previous snapshot"),
                &["binit rollback"],
            ),
            &["binit rollback"],
        ),
        Section::Manage,
        5,
        "rollback",
        "previous snapshot",
    ),
    examples(
        manager(
            with(
                form("trust", "trust a project directory"),
                &[required("DIRECTORY", Arg::Directory)],
                &[valued("--sha256", "HEX", Arg::Text, "expected file digest")],
            ),
            &["binit trust DIRECTORY [--sha256 HEX]"],
        ),
        &["binit trust ~/src/app"],
    ),
    examples(
        manager(
            with(
                form("project", "project settings for a directory"),
                &[required("DIRECTORY", Arg::Directory)],
                &[hidden(flag("--framed", ""))],
            ),
            &["binit project DIRECTORY"],
        ),
        &["binit project ~/src/app"],
    ),
    examples(
        manager(
            with(
                form("releases", "release assets of a GitHub repository"),
                &[required("OWNER/REPO", Arg::Text)],
                &[
                    valued("--ver", "TAG", Arg::Text, "release tag or latest"),
                    valued("--asset", "GLOB", Arg::Text, "asset name pattern"),
                    valued(
                        "--platform",
                        "PLATFORM",
                        Arg::Choice(&["host", "linux/x86_64", "linux/arm64"]),
                        "host, linux/x86_64 or linux/arm64",
                    ),
                ],
            ),
            &[
                "binit releases OWNER/REPO [--ver TAG|latest] [--asset GLOB] [--platform host|linux/x86_64|linux/arm64]",
            ],
        ),
        &["binit releases junegunn/fzf --ver latest"],
    ),
    examples(
        manager(
            Form {
                options_first: true,
                ..with(
                    form("run", "run a script with a Bash engine"),
                    &[required("SCRIPT", Arg::File), repeated("ARG", Arg::Text)],
                    &[
                        alternative(valued(
                            "--engine",
                            "BASH",
                            Arg::File,
                            "engine path (default /bin/bash)",
                        )),
                        alternative(flag("--", "end of options")),
                    ],
                )
            },
            &["binit run [--engine BASH] [--] SCRIPT [ARG...]"],
        ),
        &["binit run build.bash --release"],
    ),
    examples(
        manager(
            Form {
                options_first: true,
                ..with(
                    form("extension", "run a manager extension"),
                    &[required("ID", Arg::Text), repeated("ARG", Arg::Text)],
                    &[],
                )
            },
            &["binit extension ID [ARG...]"],
        ),
        &["binit extension recipe --check"],
    ),
    examples(
        manager(
            with(
                form("declare", "record plugin lines from standard input"),
                &[],
                &[],
            ),
            &["binit declare"],
        ),
        &["binit declare < lines"],
    ),
    primary(
        examples(
            manager(
                with(
                    form("sync", "rebuild from this shell's plugin lines"),
                    &[],
                    &[
                        valued(
                            "--jobs",
                            "N",
                            Arg::Count,
                            "1 to 8 parallel fetches (default 4)",
                        ),
                        flag("--stage", "stage the result as a candidate"),
                        hidden(flag("--stdin", "")),
                    ],
                ),
                &["binit sync [--stage] [--jobs N]"],
            ),
            &["binit sync", "binit sync --stage"],
        ),
        Section::Manage,
        1,
        "sync --stage",
        "stage declarations",
    ),
    examples(
        subcommands(
            manager(
                with(
                    form("config", "config.toml settings"),
                    &[],
                    &[valued("--path", "FILE", Arg::File, "config file to read")],
                ),
                &["binit config [path|check|emit [--force]] [--path FILE]"],
            ),
            &[
                with(
                    form("path", "config file location"),
                    &[],
                    &[valued("--path", "FILE", Arg::File, "config file to read")],
                ),
                with(
                    form("check", "validate the config file"),
                    &[],
                    &[valued("--path", "FILE", Arg::File, "config file to read")],
                ),
                with(
                    form("emit", "shell setup from the config file"),
                    &[],
                    &[
                        flag("--force", "emit even when unchanged"),
                        valued("--path", "FILE", Arg::File, "config file to read"),
                    ],
                ),
            ],
        ),
        &["binit config check", "binit config path"],
    ),
    examples(
        subcommands(
            manager(
                form("jump", "frecent directories"),
                &[
                    "binit jump add DIR... | query [TERM...] | list [TERM...] | remove DIR | prune | import FILE",
                ],
            ),
            &[
                with(
                    form("add", "record visits"),
                    &[repeated("DIR", Arg::Directory)],
                    &[],
                ),
                with(
                    form("query", "best match"),
                    &[repeated("TERM", Arg::Text)],
                    &[],
                ),
                with(
                    form("list", "ranked matches"),
                    &[repeated("TERM", Arg::Text)],
                    &[],
                ),
                with(
                    form("remove", "forget a directory"),
                    &[required("DIR", Arg::Directory)],
                    &[],
                ),
                form("prune", "forget missing directories"),
                with(
                    form("import", "take over a visit list"),
                    &[required("FILE", Arg::File)],
                    &[],
                ),
            ],
        ),
        &["binit jump query src app", "binit jump list"],
    ),
    examples(
        manager(
            with(
                form("install", "install this executable"),
                &[],
                &[
                    valued(
                        "--prefix",
                        "PATH",
                        Arg::Directory,
                        "install prefix (default ~/.local)",
                    ),
                    valued(
                        "--rc-file",
                        "PATH",
                        Arg::File,
                        "startup file to add a block to",
                    ),
                    valued("--binary", "PATH", Arg::File, "executable to install"),
                ],
            ),
            &["binit install [--prefix PATH] [--rc-file PATH] [--binary PATH]"],
        ),
        &["binit install --rc-file ~/.bashrc"],
    ),
    examples(
        manager(
            with(
                form("uninstall", "remove the installed executable"),
                &[],
                &[valued("--prefix", "PATH", Arg::Directory, "install prefix")],
            ),
            &["binit uninstall [--prefix PATH]"],
        ),
        &["binit uninstall"],
    ),
    notes(
        examples(
            shell(
                with(
                    form("plugin", "declare a plugin"),
                    &[
                        required("SOURCE", Arg::Directory),
                        repeated("KEY=VALUE", Arg::Setting),
                    ],
                    &[],
                ),
                &["binit plugin SOURCE [KEY=VALUE...]"],
            ),
            &[
                "binit plugin user/repo ver=v1.2.0",
                "binit plugin ~/src/tool load=command commands=tool",
            ],
        ),
        &["load is startup, prompt, wait, command, completion, timed, event or watch"],
    ),
    primary(
        examples(
            shell(
                with(
                    form("profile", "load and hook time per plugin"),
                    &[],
                    &[
                        flag("--timeline", "recorded lifecycle events"),
                        after(flag("--json", "machine-readable output"), "--timeline"),
                    ],
                ),
                &["binit profile [--timeline [--json]]"],
            ),
            &["binit profile", "binit profile --timeline"],
        ),
        Section::Shell,
        0,
        "profile",
        "load and hook time",
    ),
    primary(
        notes(
            examples(
                shell(
                    with(form("logs", "recorded lifecycle events"), &[], JSON),
                    &["binit logs [--json]"],
                ),
                &["BINIT_LOGS=1 bash", "binit logs --json"],
            ),
            &["events are recorded when BINIT_LOGS=1 is set before binit init runs"],
        ),
        Section::Shell,
        1,
        "logs",
        "lifecycle events",
    ),
    examples(
        shell(
            with(form("report", "recorded plugin effects"), LIVE_ID, &[]),
            &["binit report ID"],
        ),
        &["binit report git-prompt"],
    ),
    examples(
        shell(
            with(form("unload", "remove a plugin's effects"), LIVE_ID, &[]),
            &["binit unload ID"],
        ),
        &["binit unload nvm"],
    ),
    primary(
        examples(
            subcommands(
                shell(
                    form("completions", "managed completions"),
                    &[
                        "binit completions [list [--plugin ID]]",
                        "binit completions enable|disable NAME",
                        "binit completions enable|disable --plugin ID",
                        "binit completions register NAME PROGRAM [ARG...]",
                        "binit completions unregister NAME",
                    ],
                ),
                &[
                    with(
                        form("list", "completions and their owners"),
                        &[],
                        &[valued(
                            "--plugin",
                            "ID",
                            Arg::LiveId,
                            "one plugin's completions",
                        )],
                    ),
                    with(
                        form("enable", "turn a completion on"),
                        &[required("NAME", Arg::Completion)],
                        &[alternative(valued(
                            "--plugin",
                            "ID",
                            Arg::LiveId,
                            "every completion of a plugin",
                        ))],
                    ),
                    with(
                        form("disable", "turn a completion off"),
                        &[required("NAME", Arg::Completion)],
                        &[alternative(valued(
                            "--plugin",
                            "ID",
                            Arg::LiveId,
                            "every completion of a plugin",
                        ))],
                    ),
                    with(
                        form("register", "add a completion provider"),
                        &[
                            required("NAME", Arg::Text),
                            required("PROGRAM", Arg::Text),
                            repeated("ARG", Arg::Text),
                        ],
                        &[],
                    ),
                    with(
                        form("unregister", "remove a completion provider"),
                        &[required("NAME", Arg::Completion)],
                        &[],
                    ),
                ],
            ),
            &[
                "binit completions",
                "binit completions disable --plugin git-completion",
            ],
        ),
        Section::Shell,
        3,
        "completions",
        "managed completions",
    ),
    examples(
        shell(
            with(form("load", "load a plugin now"), LIVE_ID, &[]),
            &["binit load ID"],
        ),
        &["binit load nvm"],
    ),
    primary(
        notes(
            examples(
                subcommands(
                    shell(
                        form("editor", "editor features"),
                        &[
                            "binit editor [status|report|enable FEATURE|disable FEATURE|reload [--path FILE]]",
                        ],
                    ),
                    &[
                        form("status", "enabled features"),
                        form("report", "save what the editor showed"),
                        with(
                            form("enable", "turn a feature on"),
                            &[required("FEATURE", Arg::Choice(EDITOR_FEATURES))],
                            &[],
                        ),
                        with(
                            form("disable", "turn a feature off"),
                            &[required("FEATURE", Arg::Choice(EDITOR_FEATURES))],
                            &[],
                        ),
                        with(
                            form("reload", "reapply config.toml"),
                            &[],
                            &[valued("--path", "FILE", Arg::File, "config file to read")],
                        ),
                    ],
                ),
                &["binit editor", "binit editor disable suggestions"],
            ),
            &["features are menu, highlighting, suggestions, history, abbreviations and keys"],
        ),
        Section::Shell,
        2,
        "editor",
        "editor features",
    ),
    examples(
        subcommands(
            shell(
                form("completion", "the completion menu"),
                &["binit completion [on|off|status]"],
            ),
            &[
                form("on", "use the menu"),
                form("off", "use Readline completion"),
                form("status", "menu state"),
            ],
        ),
        &["binit completion off"],
    ),
    examples(
        shell(
            with(
                form("on", "run a function around a plugin load"),
                &[
                    required("EVENT", Arg::Choice(&["before-load", "after-load"])),
                    required("ID", Arg::LiveId),
                    required("FUNCTION", Arg::Text),
                ],
                &[],
            ),
            &["binit on before-load|after-load ID FUNCTION"],
        ),
        &["binit on after-load nvm nvm_setup"],
    ),
    examples(
        shell(
            with(
                form("off", "remove a load callback"),
                &[
                    required("EVENT", Arg::Choice(&["before-load", "after-load"])),
                    required("ID", Arg::LiveId),
                    required("FUNCTION", Arg::Text),
                ],
                &[],
            ),
            &["binit off before-load|after-load ID FUNCTION"],
        ),
        &["binit off after-load nvm nvm_setup"],
    ),
    examples(
        shell(
            with(
                form("emit", "load plugins waiting for an event"),
                &[required("EVENT", Arg::Text)],
                &[],
            ),
            &["binit emit EVENT"],
        ),
        &["binit emit project-open"],
    ),
    examples(
        shell(
            form("dispatch", "run due timed and watch loads"),
            &["binit dispatch"],
        ),
        &["binit dispatch"],
    ),
    examples(
        manager(
            with(
                form("help", "command help"),
                &[optional("COMMAND", Arg::Command)],
                &[],
            ),
            &["binit help [COMMAND]"],
        ),
        &["binit help candidate"],
    ),
];

pub(crate) fn find(name: &str) -> Option<&'static Command> {
    COMMANDS.iter().find(|command| command.name() == name)
}

/// Command words in catalog order, `help` last.
pub(crate) fn names() -> impl Iterator<Item = &'static str> {
    COMMANDS.iter().map(Command::name)
}

/// Words a completion offers next. Markers starting with `@` ask the shell or the state for data
/// it owns: `@files`, `@directories`, `@live`, `@completions`, and `@installed` for plugin IDs
/// in the selected snapshot.
pub(crate) fn candidates(words: &[&str]) -> Vec<&'static str> {
    let Some((&head, rest)) = words.split_first() else {
        let mut all: Vec<_> = names().filter(|name| *name != "help").collect();
        all.extend(["help", "--help", "--version", "--state"]);
        return all;
    };
    let Some(command) = find(head) else {
        return Vec::new();
    };
    let (form, rest) = if command.subcommands.is_empty() {
        (&command.form, rest)
    } else {
        let Some((&sub, rest)) = rest.split_first() else {
            return command.subcommands.iter().map(|form| form.name).collect();
        };
        match command.subcommands.iter().find(|form| form.name == sub) {
            Some(form) => (form, rest),
            None => return Vec::new(),
        }
    };
    if form.args.iter().any(|arg| arg.arg == Arg::Setting) {
        return match rest {
            [] => expand(form.args[0].arg),
            [.., "load", "="] => LOAD_MODES.to_vec(),
            _ => PLUGIN_KEYS.to_vec(),
        };
    }
    let mut pending = None;
    let mut ended = false;
    let mut positionals = 0usize;
    let mut present = Vec::new();
    for word in rest {
        if pending.take().is_some() {
            continue;
        }
        if !ended && *word == "--" && form.flags.iter().any(|flag| flag.name == "--") {
            ended = true;
            present.push("--");
        } else if let Some(option) = (!ended && !(form.options_first && positionals > 0))
            .then(|| form.flags.iter().find(|flag| flag.name == *word))
            .flatten()
        {
            present.push(option.name);
            if option.arg != Arg::None {
                pending = Some(option);
            }
        } else {
            positionals += 1;
        }
    }
    if let Some(option) = pending {
        return expand(option.arg);
    }
    let next = form
        .args
        .get(positionals)
        .or_else(|| form.args.last().filter(|arg| arg.repeat));
    let options_open = !ended && !(form.options_first && positionals > 0);
    let offered = |option: &&Flag| {
        options_open
            && !option.hidden
            && !present.contains(&option.name)
            && !option.excludes.iter().any(|other| present.contains(other))
            && option
                .after
                .is_none_or(|earlier| present.contains(&earlier))
    };
    let mut result: Vec<&'static str> = Vec::new();
    match next {
        Some(arg) if arg.required => {
            result.extend(
                form.flags
                    .iter()
                    .filter(|option| option.alternative)
                    .filter(offered)
                    .map(|option| option.name),
            );
            result.extend(expand(arg.arg));
        }
        _ => {
            result.extend(form.flags.iter().filter(offered).map(|option| option.name));
            if let Some(arg) = next {
                result.extend(expand(arg.arg));
            }
        }
    }
    result
}

fn expand(arg: Arg) -> Vec<&'static str> {
    match arg {
        Arg::None | Arg::Text | Arg::Setting => Vec::new(),
        Arg::Directory => vec!["@directories"],
        Arg::File => vec!["@files"],
        Arg::Id => vec!["@installed"],
        Arg::LiveId => vec!["@live"],
        Arg::Completion => vec!["@completions"],
        Arg::Count => vec!["1", "2", "3", "4", "5", "6", "7", "8"],
        Arg::Command => names().filter(|name| *name != "help").collect(),
        Arg::Choice(choices) => choices.to_vec(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeSet;

    fn complete(line: &str) -> String {
        let words: Vec<&str> = line.split(' ').filter(|word| !word.is_empty()).collect();
        candidates(&words).join(",")
    }

    /// Candidates recorded from the hand-written completion table this catalog replaced, as
    /// `words|candidates`. Cases that differ on purpose are in `corrected_candidates`.
    const RECORDED: &str = r#"candidate|prepare,restore,check,diff,history,select,status
candidate prepare|@files
candidate check|@files
candidate status|--json
candidate history|--json
candidate diff|--files
candidate restore x|--from,--pick
candidate restore x --from|
candidate restore x --from g|
candidate select|--base,--generation,--receipt
prepare|@files
diagnose|@files
diagnose p|--json,--no-trace
diagnose p --json|--no-trace
add|@files
add p|--disabled
add p --disabled|
logs|--json
profile|--timeline
profile --timeline|--json
plugins|--session
plugins --session|--json
plugins --session --json|
completions|list,enable,disable,register,unregister
completions enable|--plugin,@completions
completions disable|--plugin,@completions
completions list|--plugin
completions list --plugin|@live
completions enable --plugin|@live
completions unregister|@completions
completions register|
completion|on,off,status
editor|status,report,enable,disable,reload
editor enable|menu,highlighting,suggestions,history,abbreviations,keys
editor disable|menu,highlighting,suggestions,history,abbreviations,keys
config|path,check,emit
jump|add,query,list,remove,prune,import
jump add|@directories
jump remove|@directories
jump query|
jump import|@files
on|before-load,after-load
off|before-load,after-load
on before-load|@live
on before-load x|
report|@live
load|@live
unload|@live
sync|--jobs,--stage
sync --stage|--jobs
sync --jobs|1,2,3,4,5,6,7,8
sync --jobs 2|--stage
sync --stage --jobs|1,2,3,4,5,6,7,8
update --jobs|1,2,3,4,5,6,7,8
run|--engine,--,@files
run --engine|@files
run --|@files
install|--prefix,--rc-file,--binary
install --prefix|@directories
install --rc-file|@files
install --binary|@files
install --prefix p|--rc-file,--binary
uninstall|--prefix
uninstall --prefix|@directories
trust|@directories
project|@directories
trust d|--sha256
trust d --sha256|
project d|
releases|
releases r|--ver,--asset,--platform
plugin|@directories
plugin s|id=,files=,bin=,load=,commands=,completions=,requires=,depends=,delay_ms=,event=,when=,watch=
plugin s id=x|id=,files=,bin=,load=,commands=,completions=,requires=,depends=,delay_ms=,event=,when=,watch=
plugin s load =|startup,prompt,wait,command,completion,timed,event,watch
inspect x|
status|
shell|
rollback|
init|
emit|
dispatch|
extension|
"#;

    #[test]
    fn candidates_match_the_previous_completion_table() {
        let differences: Vec<String> = RECORDED
            .lines()
            .filter_map(|line| {
                let (input, expected) = line.split_once('|').expect("input|candidates");
                let found = complete(input);
                (found != expected).then(|| format!("binit {input}: {found} != {expected}"))
            })
            .collect();
        assert!(differences.is_empty(), "{differences:#?}");
    }

    #[test]
    fn command_words_keep_their_previous_order() {
        let previous = "add,enable,disable,remove,update,plugins,inspect,shell,apply,diagnose,\
            candidate,prepare,init,status,rollback,trust,project,releases,run,extension,declare,\
            sync,config,jump,install,uninstall,plugin,profile,logs,report,unload,completions,load,\
            editor,completion,on,off,emit,dispatch";
        let added = ["why", "doctor", "diff"];
        let listed = complete("help");
        let kept: Vec<&str> = listed
            .split(',')
            .filter(|word| !added.contains(word))
            .collect();
        assert_eq!(kept.join(","), previous);
        assert_eq!(
            complete(""),
            format!("{listed},help,--help,--version,--state")
        );
    }

    #[test]
    fn corrected_candidates() {
        // A value position offers no options.
        assert_eq!(complete("candidate select --base"), "");
        assert_eq!(complete("releases r --ver"), "");
        // Options already given, or excluded by one, are not offered again.
        assert_eq!(complete("update --check"), "--jobs,@installed");
        // Options after the script belong to the script.
        assert_eq!(complete("run script"), "");
        assert_eq!(complete("run --engine e"), "--,@files");
        // Commands added with the catalog.
        assert_eq!(complete("why"), "@installed");
        assert_eq!(complete("diff"), "--files");
        assert_eq!(complete("doctor"), "--no-trace,@files");
        assert_eq!(complete("editor reload"), "--path");
        assert_eq!(complete("config emit"), "--force,--path");
        assert_eq!(
            complete("releases r --platform"),
            "host,linux/x86_64,linux/arm64"
        );
    }

    #[test]
    fn every_command_is_documented_by_its_usage() {
        let mut seen = BTreeSet::new();
        for command in COMMANDS {
            assert!(seen.insert(command.name()), "duplicate {}", command.name());
            assert!(!command.usage.is_empty(), "{}", command.name());
            assert!(!command.examples.is_empty(), "{}", command.name());
            let usage = command.usage.join("\n");
            for line in command.usage {
                assert!(
                    line.starts_with(&format!("binit {}", command.name())),
                    "{line}"
                );
            }
            for form in std::iter::once(&command.form).chain(command.subcommands) {
                assert!(
                    usage.contains(form.name),
                    "{} {}",
                    command.name(),
                    form.name
                );
                for option in form.flags.iter().filter(|option| !option.hidden) {
                    assert!(
                        usage.contains(option.name),
                        "{} {}",
                        command.name(),
                        option.name
                    );
                }
            }
            for text in std::iter::once(command.summary())
                .chain(command.notes.iter().copied())
                .chain(command.subcommands.iter().map(|form| form.summary))
            {
                // Lowercase, as everything Binit prints; CAPS placeholders such as ID may lead.
                let mut letters = text.chars();
                let title_case = letters.next().is_some_and(char::is_uppercase)
                    && letters.next().is_some_and(char::is_lowercase);
                assert!(!title_case, "{text}");
                assert!(!text.ends_with('.'), "{text}");
            }
        }
        assert_eq!(names().last(), Some("help"));
    }

    fn c_array(source: &str, name: &str) -> BTreeSet<String> {
        let start = source
            .find(&format!("static const char *const {name}[] = {{"))
            .unwrap_or_else(|| panic!("{name} is missing from native/highlight.c"));
        let body = &source[start..];
        let body = &body[body.find('{').unwrap() + 1..body.find("};").unwrap()];
        body.split(',')
            .map(str::trim)
            .filter(|item| *item != "NULL" && !item.is_empty())
            .map(|item| {
                item.strip_prefix('"')
                    .and_then(|item| item.strip_suffix('"'))
                    .unwrap_or_else(|| panic!("{name}: unexpected item {item}"))
                    .to_owned()
            })
            .collect()
    }

    /// The highlighter colors `binit` subcommands from its own table in C; it must list exactly
    /// these words, and exactly the global options that take a value.
    #[test]
    fn highlighter_tables_match_the_catalog() {
        let source =
            std::fs::read_to_string(concat!(env!("CARGO_MANIFEST_DIR"), "/native/highlight.c"))
                .unwrap();
        let words: BTreeSet<String> = names().map(str::to_owned).collect();
        assert_eq!(c_array(&source, "sub_binit"), words);
        let valued: BTreeSet<String> = GLOBAL_OPTIONS
            .iter()
            .filter(|option| option.arg != Arg::None)
            .map(|option| option.name.to_owned())
            .collect();
        assert_eq!(c_array(&source, "opt_binit"), valued);
    }
}
