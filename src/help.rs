use super::{Result, command_catalog, terminal_ui};
use std::ffi::OsString;
use std::io::{self, IsTerminal, Read};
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

const GUIDE: &str = concat!(
    "usage: binit COMMAND [ARG...]\n",
    "\n",
    "plugins\n",
    "  plugins --session       compare with next shell\n",
    "  inspect ID              show source and load rules\n",
    "  sync --stage            stage current declarations\n",
    "  update --check          preview plugin updates\n",
    "  update --stage          stage plugin updates\n",
    "\n",
    "candidate\n",
    "  candidate diff          review staged changes\n",
    "  candidate check PLAN    run staged checks\n",
    "  candidate select        use checked snapshot\n",
    "  rollback                use previous snapshot\n",
    "\n",
    "current shell\n",
    "  profile                 show plugin state and load time\n",
    "  logs                    show recorded lifecycle events\n",
    "  report ID               show recorded plugin effects\n",
    "  completions             list managed completions\n",
    "  editor                  show enabled editor features\n",
    "\n",
    "all commands     binit --help\n",
    "command help     binit help COMMAND",
);

fn print_guide() {
    let terminal = io::stdout().is_terminal();
    let width = terminal_ui::width(terminal, libc::STDOUT_FILENO);
    let style = terminal_ui::color(terminal);
    for line in GUIDE.lines() {
        if let Some((command, description)) =
            line.strip_prefix("  ").and_then(|row| row.split_once("  "))
        {
            let command = command.trim_end();
            let description = description.trim_start();
            if width < 60 {
                if command.len() + description.len() + 4 <= width {
                    println!(
                        "  {}  {}",
                        terminal_ui::bold(command, style),
                        terminal_ui::dim(description, style)
                    );
                } else {
                    println!(
                        "  {}\n    {}",
                        terminal_ui::bold(command, style),
                        terminal_ui::dim(description, style)
                    );
                }
            } else {
                let padded = format!("{command:<22}");
                println!(
                    "  {}  {}",
                    terminal_ui::bold(&padded, style),
                    terminal_ui::dim(description, style)
                );
            }
        } else if style && matches!(line, "plugins" | "candidate" | "current shell") {
            println!("{}", terminal_ui::accent_bold(line, style));
        } else if style && line.starts_with("usage:") {
            println!("{}", terminal_ui::bold(line, style));
        } else if style && (line.starts_with("all commands") || line.starts_with("command help")) {
            println!("{}", terminal_ui::dim(line, style));
        } else {
            println!("{line}");
        }
    }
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
    if args.is_empty() {
        print_guide();
        return Ok(true);
    }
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
