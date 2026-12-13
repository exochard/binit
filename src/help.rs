use super::{Result, command_catalog, terminal_ui};
use std::ffi::OsString;
use std::io::{self, Read};
use std::os::unix::ffi::OsStrExt;
use terminal_ui::Style;

// Results are one word per line. Markers ask Bash for data it already owns.
pub(super) fn complete() -> Result<()> {
    use super::{default_state, manager, pointer, verify_generation_checks};
    use std::path::PathBuf;

    const LIMIT: u64 = 64 * 1024;
    let mut input = Vec::new();
    io::stdin().take(LIMIT + 1).read_to_end(&mut input)?;
    let Some(input) = input.strip_suffix(&[0]) else {
        return Err("incomplete completion request".into());
    };
    if input.len() as u64 >= LIMIT {
        return Err("completion request exceeds size limit".into());
    }
    let mut words = Vec::new();
    let mut state = None;
    let mut take_state = false;
    for word in input
        .split(|byte| *byte == 0)
        .map(std::ffi::OsStr::from_bytes)
    {
        if take_state {
            state = Some(PathBuf::from(word));
            take_state = false;
        } else if word == "--state" {
            take_state = true;
        } else {
            words.push(word.to_str().unwrap_or_default());
        }
    }
    if take_state {
        println!("@directories");
        return Ok(());
    }
    for choice in command_catalog::candidates(&words) {
        if choice != "@installed" {
            if !words.contains(&choice) {
                println!("{choice}");
            }
            continue;
        }
        let state = state.clone().map_or_else(default_state, Ok)?;
        if !state.join("current").exists() {
            return Ok(());
        }
        let generation = pointer(&state, "current")?;
        let lock = verify_generation_checks(&state, &generation)?;
        for entry in manager::catalog(&lock) {
            if !words[1..].contains(&entry.plugin.id.as_str()) {
                println!("{}", entry.plugin.id);
            }
        }
    }
    Ok(())
}

fn argument(positional: &command_catalog::Positional) -> String {
    match (positional.required, positional.repeat) {
        (true, false) => positional.name.to_owned(),
        (false, false) => format!("[{}]", positional.name),
        (_, true) => format!("[{}...]", positional.name),
    }
}

fn option_term(option: &command_catalog::Flag) -> String {
    if option.value.is_empty() {
        option.name.to_owned()
    } else {
        format!("{} {}", option.name, option.value)
    }
}

fn form_term(form: &command_catalog::Form) -> String {
    std::iter::once(form.name.to_owned())
        .chain(form.args.iter().map(argument))
        .collect::<Vec<_>>()
        .join(" ")
}

fn usage_lines(command: &command_catalog::Command, style: &Style) -> Vec<String> {
    // Continuation lines start under the arguments, or just past `binit` when that leaves
    // too little room.
    let deep = "usage: binit ".len() + command.name().len() + 1;
    let hang = if style.width >= deep + 40 { deep } else { 9 };
    let mut lines = Vec::new();
    for (number, usage) in command.usage.iter().enumerate() {
        let lead = if number == 0 { "usage: " } else { "       " };
        lines.extend(terminal_ui::hanging(
            &format!("{lead}{usage}"),
            hang,
            style.width,
        ));
    }
    lines
}

/// `binit help COMMAND`: usage, a summary, then subcommands, options and examples.
pub(super) fn command_help(command: &command_catalog::Command, style: &Style) -> Vec<String> {
    use command_catalog::{Flag, Scope};

    let mut lines = usage_lines(command, style);
    lines.push(String::new());
    lines.push(command.summary().to_owned());
    for note in command.notes {
        lines.extend(terminal_ui::wrap(note, style.width));
    }
    if command.scope == Scope::Shell {
        lines.push("requires an initialized shell".to_owned());
    }
    let section = |lines: &mut Vec<String>, title: &str, rows: Vec<(String, String)>| {
        if !rows.is_empty() {
            lines.push(String::new());
            lines.push(terminal_ui::section(title, style.color));
            lines.extend(terminal_ui::definitions(&rows, style));
        }
    };
    let subcommands = command
        .subcommands
        .iter()
        .map(|form| (form_term(form), form.summary.to_owned()))
        .collect();
    section(&mut lines, "subcommands", subcommands);
    let shared = |option: &Flag| {
        command.form.flags.iter().any(|own| {
            own.name == option.name && own.value == option.value && own.summary == option.summary
        })
    };
    let mut options: Vec<(String, String)> = command
        .form
        .flags
        .iter()
        .filter(|option| !option.hidden)
        .map(|option| (option_term(option), option.summary.to_owned()))
        .collect();
    for form in command.subcommands {
        for option in form.flags.iter().filter(|option| !option.hidden) {
            if !shared(option) {
                let term = format!("{} {}", form.name, option_term(option));
                if !options.iter().any(|(existing, _)| *existing == term) {
                    options.push((term, option.summary.to_owned()));
                }
            }
        }
    }
    section(&mut lines, "options", options);
    if !command.examples.is_empty() {
        lines.push(String::new());
        lines.push(terminal_ui::section("examples", style.color));
        for example in command.examples {
            for part in terminal_ui::hanging(example, 4, style.width.saturating_sub(2)) {
                lines.push(format!("  {part}"));
            }
        }
    }
    lines
}

/// `binit --help`: every command with its summary, by where it runs.
fn full_help(style: &Style) -> Vec<String> {
    use command_catalog::Scope;

    let mut lines = terminal_ui::hanging(
        "usage: binit [--state DIR] COMMAND [ARG...]",
        13,
        style.width,
    );
    for (title, scope) in [
        ("manager commands", Scope::Manager),
        ("current-shell commands", Scope::Shell),
    ] {
        lines.push(String::new());
        lines.push(terminal_ui::section(title, style.color));
        let rows: Vec<(String, String)> = command_catalog::COMMANDS
            .iter()
            .filter(|command| command.scope == scope)
            .map(|command| (command.name().to_owned(), command.summary().to_owned()))
            .collect();
        lines.extend(terminal_ui::definitions(&rows, style));
    }
    lines.push(String::new());
    lines.push(terminal_ui::section("global options", style.color));
    let globals: Vec<(String, String)> = command_catalog::GLOBAL_OPTIONS
        .iter()
        .map(|option| (option_term(option), option.summary.to_owned()))
        .collect();
    lines.extend(terminal_ui::definitions(&globals, style));
    lines.push(String::new());
    lines.extend(terminal_ui::kv_block(
        &[
            (
                "state",
                "--state DIR, $BINIT_STATE, $XDG_DATA_HOME/binit or $HOME/.local/share/binit"
                    .to_owned(),
            ),
            (
                "recovery",
                "BINIT_SAFE=1 bash --rcfile path/to/init.bash -i".to_owned(),
            ),
            ("help", "binit help COMMAND".to_owned()),
        ],
        style,
    ));
    lines
}

fn print_lines(lines: &[String]) {
    for line in lines {
        println!("{line}");
    }
}

/// Exit status 2, as for a usage error: the topic names no command.
fn unknown_topic(topic: &str) -> ! {
    eprintln!(
        "{} unknown command: {}",
        terminal_ui::err_bold("binit:", terminal_ui::stderr_color()),
        crate::releases::plain_text(topic)
    );
    std::process::exit(2);
}

pub(super) fn handle(args: &[OsString]) -> Result<bool> {
    let help_flag = |arg: &OsString| arg == "--help" || arg == "-h";
    if args.len() == 1 && (help_flag(&args[0]) || args[0] == "help") {
        print_lines(&full_help(&Style::stdout()));
        return Ok(true);
    }
    let topic = match args {
        [help, topic] if help == "help" => topic,
        [topic, flag] if help_flag(flag) => topic,
        // `binit candidate diff --help` asks about the command it belongs to.
        [topic, sub, flag]
            if help_flag(flag)
                && command_catalog::find(&topic.to_string_lossy()).is_some_and(|command| {
                    command.subcommands.iter().any(|form| sub == form.name)
                }) =>
        {
            topic
        }
        _ => return Ok(false),
    };
    let topic = topic.to_string_lossy();
    match command_catalog::find(&topic) {
        Some(command) => print_lines(&command_help(command, &Style::stdout())),
        None => unknown_topic(&topic),
    }
    Ok(true)
}

/// Facts the state directory gives without a running shell: the selected snapshot and how many
/// plugins it declares.
fn static_facts(state: Option<&std::path::Path>, dash: &str) -> (String, String) {
    let Some(state) = state else {
        return (dash.to_owned(), dash.to_owned());
    };
    let selected = match super::candidate::selected_id(state) {
        Ok(Some(id)) => id,
        Ok(None) => return ("none".to_owned(), "none".to_owned()),
        Err(_) => return ("unreadable".to_owned(), dash.to_owned()),
    };
    let plugins = match super::read_lock(state, &selected) {
        Ok(lock) => {
            let catalog = super::manager::catalog(&lock);
            let disabled = catalog.iter().filter(|entry| !entry.enabled).count();
            let mut text = format!("{} declared", catalog.len());
            if disabled > 0 {
                text.push_str(&format!(", {disabled} disabled"));
            }
            text
        }
        Err(_) => "unreadable".to_owned(),
    };
    (terminal_ui::short_id(&selected).to_owned(), plugins)
}

/// Counts of plugin states in the running shell, in the order a reader looks for them.
fn live_counts(live: &super::manager::Live, style: &Style) -> String {
    let mut counts: Vec<(&str, usize)> = Vec::new();
    for plugin in &live.plugins {
        let label = match plugin.state.as_str() {
            "pending" | "loading" | "checking" => "waiting",
            "failed" | "unavailable" | "blocked" => "failed",
            other => super::manager::state_label(other),
        };
        match counts.iter_mut().find(|(name, _)| *name == label) {
            Some((_, count)) => *count += 1,
            None => counts.push((label, 1)),
        }
    }
    if counts.is_empty() {
        return "none".to_owned();
    }
    let order = ["loaded", "waiting", "failed", "unloaded", "undeclared"];
    counts.sort_by_key(|(label, _)| order.iter().position(|o| o == label).unwrap_or(order.len()));
    counts
        .iter()
        .map(|(label, count)| format!("{count} {}", terminal_ui::badge(label, style.color)))
        .collect::<Vec<_>>()
        .join(", ")
}

/// Bare `binit`: what Binit is running, then the commands most work starts from.
pub(super) fn overview(
    state: Option<&std::path::Path>,
    live: Option<&super::manager::Live>,
    style: &Style,
) -> Vec<String> {
    use command_catalog::Section;
    use terminal_ui::Paint;

    // A value that is not there reads `-`, as in the other tables.
    let dash = terminal_ui::DASH;
    let mut lines = vec![format!(
        "{} {}",
        style.paint("binit", Paint::Bold),
        env!("CARGO_PKG_VERSION")
    )];
    let (snapshot, declared) = static_facts(state, dash);
    let rows = match live {
        Some(live) => {
            let shell = format!("bash {}", crate::releases::plain_text(&live.bash));
            let snapshot = if snapshot == terminal_ui::short_id(&live.generation) {
                snapshot
            } else {
                format!(
                    "{}, next {snapshot}",
                    terminal_ui::short_id(&live.generation)
                )
            };
            let editor = match live.editor.as_str() {
                "on" => terminal_ui::badge("on", style.color),
                _ => style.paint("off", Paint::Dim),
            };
            vec![
                ("shell", shell),
                ("editor", editor),
                ("plugins", live_counts(live, style)),
                ("snapshot", snapshot),
            ]
        }
        None => vec![
            ("shell", style.paint("outside shell", Paint::Dim)),
            ("editor", style.paint(dash, Paint::Dim)),
            ("plugins", declared),
            ("snapshot", snapshot),
        ],
    };
    lines.extend(terminal_ui::kv_block(&rows, style));
    let term_width = command_catalog::COMMANDS
        .iter()
        .filter_map(|command| command.primary.as_ref())
        .map(|primary| primary.shown.len())
        .max()
        .unwrap_or(0);
    for section in Section::ALL {
        let mut primaries: Vec<_> = command_catalog::COMMANDS
            .iter()
            .filter_map(|command| command.primary.as_ref())
            .filter(|primary| primary.section == section)
            .collect();
        primaries.sort_by_key(|primary| primary.rank);
        lines.push(String::new());
        lines.push(terminal_ui::section(section.title(), style.color));
        let rows: Vec<(String, String)> = primaries
            .iter()
            .map(|primary| (primary.shown.to_owned(), primary.summary.to_owned()))
            .collect();
        lines.extend(terminal_ui::definitions_at(&rows, term_width, style));
    }
    lines.push(String::new());
    lines.push(style.paint("binit help COMMAND", Paint::Dim));
    lines
}

pub(super) fn print_overview(state: Option<&std::path::Path>, live: bool) -> Result<()> {
    let live = if live {
        Some(super::manager::Live::read()?)
    } else {
        None
    };
    print_lines(&overview(state, live.as_ref(), &Style::stdout()));
    Ok(())
}
