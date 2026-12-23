#[allow(unused_imports)]
use serde::{Deserialize, Serialize};
#[allow(unused_imports)]
use sha2::{Digest, Sha256};
#[allow(unused_imports)]
use std::collections::{BTreeMap, BTreeSet};
#[allow(unused_imports)]
use std::fs::{self, OpenOptions};
#[allow(unused_imports)]
use std::io::{Read, Write};
#[allow(unused_imports)]
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt, PermissionsExt};
#[allow(unused_imports)]
use std::path::{Component, Path, PathBuf};

mod acquire;
mod candidate;
mod checks;
mod cli;
mod command_catalog;
mod command_meta;
mod completion_worker;
mod config;
mod diagnose;
mod engine;
mod extensions;
mod git;
mod help;
mod helper_daemon;
mod hooks;
mod init_stamp;
mod installer;
mod jump;
mod lazy_runtime;
mod manager;
mod package;
mod plugin_session;
mod process;
mod progress;
mod project;
mod publication;
mod releases;
mod remote;
mod store;
mod terminal_ui;
mod trace;

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

pub(crate) use store::*;

fn default_state() -> Result<PathBuf> {
    let variable = |name| std::env::var_os(name).filter(|value| !value.is_empty());
    if let Some(state) = variable("BINIT_STATE") {
        let state = PathBuf::from(state);
        if !state.is_absolute() {
            return Err("BINIT_STATE must be an absolute path".into());
        }
        return Ok(state);
    }
    if let Some(data) = variable("XDG_DATA_HOME").map(PathBuf::from)
        && data.is_absolute()
    {
        return Ok(data.join("binit"));
    }
    match variable("HOME").map(PathBuf::from) {
        Some(home) if home.is_absolute() => Ok(home.join(".local/share/binit")),
        _ => Err("HOME must be an absolute path; set BINIT_STATE or pass --state".into()),
    }
}

fn run_init(state: &std::path::Path) -> Result<()> {
    let is_missing = |error: &(dyn std::error::Error + 'static)| {
        error
            .downcast_ref::<std::io::Error>()
            .is_some_and(|error| error.kind() == std::io::ErrorKind::NotFound)
    };
    let id = match pointer(state, "current") {
        Err(error) if is_missing(error.as_ref()) => {
            let _guard = manager::MutationGuard::acquire(state)?;
            match pointer(state, "current") {
                Err(error) if is_missing(error.as_ref()) => {
                    publish(Vec::new(), BTreeMap::new(), state)?;
                    pointer(state, "current")?
                }
                result => result?,
            }
        }
        result => result?,
    };
    // A shell start re-hashes the generation only when its files' metadata has moved.
    private_dir(state)?;
    private_dir(&state.join("generations"))?;
    if !init_stamp::unchanged(state, &id) {
        let started = init_stamp::now();
        let lock = verify_generation(state, &id)?;
        // The stamp only saves time; a state directory it cannot be written to still starts.
        let _ = init_stamp::record(state, &id, lock.files.keys(), started);
    }
    let path = fs::canonicalize(state.join("generations").join(id).join("init.bash"))?;
    println!(
        "source {}",
        quote(path.to_str().ok_or("state path must be UTF-8")?)
    );
    let user_setup = config::emit_startup()?;
    if !user_setup.is_empty() {
        print!("{user_setup}");
    }
    Ok(())
}

fn run_status(state: &std::path::Path) -> Result<()> {
    let id = pointer(state, "current")?;
    let lock = verify_generation(state, &id)?;
    let color = terminal_ui::stdout_color();
    let meta = format!(
        "{} {} snapshot {}",
        terminal_ui::plural(lock.plugins.len(), "plugin", "plugins"),
        terminal_ui::DOT,
        terminal_ui::short_id(&id),
    );
    println!("{}", terminal_ui::heading("active shell", &meta, color));
    if lock.plugins.is_empty() {
        println!("  {}", terminal_ui::dim("no plugins", color));
    } else {
        println!(
            "{}",
            terminal_ui::dim(
                &format!("  {:<20}  {:<12}  requires", "plugin", "trigger"),
                color
            )
        );
        for plugin in lock.plugins {
            let trigger = terminal_ui::load_label(&plugin.load);
            // An empty requires cell stays blank rather than a dash on every row.
            let tail = if plugin.requires.is_empty() {
                terminal_ui::dim(trigger, color)
            } else {
                format!(
                    "{}  {}",
                    terminal_ui::dim(&format!("{trigger:<12}"), color),
                    terminal_ui::accent(&plugin.requires.join(", "), color)
                )
            };
            println!(
                "{} {:<20}  {tail}",
                terminal_ui::ok(terminal_ui::OK, color),
                plugin.id,
            );
        }
    }
    Ok(())
}

fn run() -> Result<()> {
    let raw_args = std::env::args_os().skip(1).collect::<Vec<_>>();
    if help::handle(&raw_args)? {
        return Ok(());
    }
    if raw_args.len() == 1 && raw_args[0] == "__complete" {
        return help::complete();
    }
    if raw_args
        .first()
        .is_some_and(|arg| arg == "__completion-worker")
    {
        return completion_worker::run(&raw_args[1..]);
    }
    if raw_args.first().is_some_and(|arg| arg == "__prompt-worker") {
        return process::run_prompt_worker(&raw_args[1..]);
    }
    if raw_args.len() == 2 && raw_args[0] == "__git-prompt-branch" {
        return process::run_git_branch(&raw_args[1]);
    }
    if raw_args.len() == 1 && raw_args[0] == "__highlight-worker" {
        return process::run_highlight_worker();
    }
    if raw_args.len() == 1 && raw_args[0] == "__highlight-paths" {
        return process::resolve_highlight_paths();
    }
    if raw_args.len() == 1 && raw_args[0] == "__editor-daemon" {
        return helper_daemon::run();
    }
    if raw_args.first().is_some_and(|arg| arg == "run") {
        return engine::run(&raw_args[1..]);
    }
    if raw_args.first().is_some_and(|arg| arg == "extension") {
        return extensions::command(&raw_args[1..]);
    }
    if let Some(command) = raw_args.first()
        && (command == "install" || command == "uninstall")
    {
        return installer::command(command == "uninstall", &raw_args[1..]);
    }

    // A name that is not UTF-8 then names nothing, and the command says so.
    let words = raw_args
        .iter()
        .map(|arg| arg.to_string_lossy().into_owned());
    let parsed = cli::parse(words.collect())?;
    if let cli::Command::Overview { live } = parsed.command {
        // The overview never fails for want of a state directory; it says what it could not read.
        let state = parsed.state.map_or_else(default_state, Ok).ok();
        return help::print_overview(state.as_deref(), live);
    }
    match parsed.command {
        cli::Command::Version => {
            println!("binit {}", env!("CARGO_PKG_VERSION"));
            return Ok(());
        }
        cli::Command::Releases(args) => return releases::command(&args),
        cli::Command::Config(args) => return config::command(&args),
        _ => {}
    }

    let state = match parsed.state {
        Some(dir) => dir,
        None => default_state()?,
    };
    match parsed.command {
        cli::Command::Jump(args) => jump::command(&state, &args)?,
        cli::Command::Candidate(args) => candidate::command(&state, &args)?,
        cli::Command::Diagnose(args) => diagnose::command(&state, &args)?,
        cli::Command::Add { path, enabled } => manager::add(&state, &path, enabled)?,
        cli::Command::Change { id, action } => manager::change(&state, &id, &action)?,
        cli::Command::Update { args, jobs } => {
            manager::update_command_with_jobs(&state, &args, jobs)?
        }
        cli::Command::Plugins { live } => manager::list(&state, live)?,
        cli::Command::PluginsSession { json } => manager::plugin_session(&state, json)?,
        cli::Command::Inspect { id, live } => manager::inspect(&state, &id, live)?,
        cli::Command::Why { id, live } => manager::why(&state, &id, live)?,
        cli::Command::Diff(mut args) => {
            args.insert(0, "diff".to_owned());
            candidate::command(&state, &args)?
        }
        cli::Command::Doctor(args) => diagnose::doctor(&state, &args)?,
        cli::Command::Shell => manager::shell(&state)?,
        cli::Command::Apply => manager::apply(&state)?,
        cli::Command::Prepare(config_path) => {
            let _guard = manager::MutationGuard::acquire(&state)?;
            let generation = prepare(&config_path, &state)?;
            println!(
                "{}",
                terminal_ui::ready_line("prepared", &generation, terminal_ui::stdout_color())
            );
        }
        cli::Command::Sync {
            jobs,
            from_shell,
            stage,
        } => manager::sync_with_jobs(&state, jobs, from_shell, stage)?,
        cli::Command::Declare => manager::declare(&state)?,
        cli::Command::Init => run_init(&state)?,
        cli::Command::Status => run_status(&state)?,
        cli::Command::Rollback => {
            let _guard = manager::MutationGuard::acquire(&state)?;
            let previous = pointer(&state, "previous")?;
            verify_generation(&state, &previous)?;
            let current = pointer(&state, "current")?;
            atomic_write(&state.join("previous"), current.as_bytes())?;
            atomic_write(&state.join("current"), previous.as_bytes())?;
            println!(
                "{}",
                terminal_ui::ready_line("rolled back", &previous, terminal_ui::stdout_color())
            );
        }
        cli::Command::Trust { directory, sha256 } => {
            project::trust(&state, &directory, sha256.as_deref())?
        }
        cli::Command::Project { directory, framed } => {
            project::project(&state, &directory, framed)?
        }
        cli::Command::Version
        | cli::Command::Releases(_)
        | cli::Command::Config(_)
        | cli::Command::Overview { .. } => {
            unreachable!()
        }
    }
    Ok(())
}

/// Errors can carry plugin manifests, hook output and Git stderr, so they reach the terminal as plain
/// text. Each line is filtered, and continuation lines are indented so that text from a hook cannot
/// pass for a line of Binit's own.
fn plain_error(error: &str) -> String {
    error
        .split('\n')
        .map(releases::plain_text)
        .collect::<Vec<_>>()
        .join("\n  ")
}

fn main() {
    // A closed pipe, as in `binit status | head`, ends a command quietly. Internal workers keep Rust's
    // ignored SIGPIPE and handle EPIPE themselves.
    if !std::env::args_os()
        .nth(1)
        .is_some_and(|arg| arg.as_encoded_bytes().starts_with(b"__"))
    {
        unsafe {
            libc::signal(libc::SIGPIPE, libc::SIG_DFL);
        }
    }
    if let Err(error) = run() {
        let color = terminal_ui::stderr_color();
        eprintln!(
            "{} {}",
            terminal_ui::err_bold("binit:", color),
            plain_error(&error.to_string())
        );
        // The Git prompt must tell a lookup that Ctrl-C ended from a manager that cannot do one.
        let interrupted = std::env::args_os()
            .nth(1)
            .is_some_and(|arg| arg == "__git-prompt-branch")
            && error
                .downcast_ref::<std::io::Error>()
                .is_some_and(|error| error.kind() == std::io::ErrorKind::Interrupted);
        std::process::exit(if interrupted { 130 } else { 1 });
    }
}

#[cfg(test)]
mod plain_errors {
    use super::plain_error;

    #[test]
    fn continuation_lines_cannot_pass_for_binit_output() {
        assert_eq!(
            plain_error("demo: atclone failed: step\nbinit: trusted /tmp/x\r\u{1b}]0;t\u{7}"),
            "demo: atclone failed: step\n  binit: trusted /tmp/x??]0;t?"
        );
    }
}

#[cfg(test)]
mod size_limits {
    use super::*;

    #[test]
    fn the_embedded_module_has_its_own_limit_and_plugins_keep_theirs() {
        let lock = Lock {
            schema: 1,
            plugins: Vec::new(),
            catalog: Vec::new(),
            bin: BTreeMap::new(),
            files: BTreeMap::new(),
        };
        assert_eq!(snapshot_limit("completion.so", &lock), MAX_MODULE_BYTES);
        assert_eq!(snapshot_limit("completion-5.2.so", &lock), MAX_MODULE_BYTES);
        assert_eq!(snapshot_limit("plugins/x/completion.so", &lock), MAX_BYTES);
    }
}
