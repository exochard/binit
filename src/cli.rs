//! Structured CLI option and command parsing for the `binit` binary.

use crate::Result;
use std::path::PathBuf;

pub(crate) struct ParsedCli {
    pub(crate) state: Option<PathBuf>,
    pub(crate) command: Command,
}

pub(crate) enum Command {
    Version,
    /// Bare `binit`: a status block and the primary commands. `live` reads the shell's state
    /// from standard input.
    Overview {
        live: bool,
    },
    Releases(Vec<String>),
    Config(Vec<String>),
    Jump(Vec<String>),
    Candidate(Vec<String>),
    Diagnose(Vec<String>),
    Add {
        path: PathBuf,
        enabled: bool,
    },
    Change {
        id: String,
        action: String,
    },
    Update {
        args: Vec<String>,
        jobs: usize,
    },
    Plugins {
        live: bool,
    },
    PluginsSession {
        json: bool,
    },
    Inspect {
        id: String,
        live: bool,
    },
    Why {
        id: String,
        live: bool,
    },
    Diff(Vec<String>),
    Doctor(Vec<String>),

    Shell,
    Apply,
    Prepare(PathBuf),
    Sync {
        jobs: usize,
        from_shell: bool,
        stage: bool,
    },
    Declare,
    Init,
    Status,
    Rollback,
    Trust {
        directory: PathBuf,
        sha256: Option<String>,
    },
    Project {
        directory: PathBuf,
        framed: bool,
    },
}

pub(crate) fn parse(mut args: Vec<String>) -> Result<ParsedCli> {
    if let [flag] = args.as_slice()
        && (flag == "--version" || flag == "-V")
    {
        return Ok(ParsedCli {
            state: None,
            command: Command::Version,
        });
    }
    if args.first().is_some_and(|s| s == "releases") {
        return Ok(ParsedCli {
            state: None,
            command: Command::Releases(args.split_off(1)),
        });
    }
    if args.first().is_some_and(|s| s == "config") {
        return Ok(ParsedCli {
            state: None,
            command: Command::Config(args.split_off(1)),
        });
    }

    // Words after `--` are the command's own, even when they look like an option of the manager.
    let rest = args
        .iter()
        .position(|s| s == "--")
        .map_or_else(Vec::new, |at| args.split_off(at));

    let mut jobs = 4usize;
    if let Some(position) = args.iter().position(|s| s == "--jobs") {
        if !args.first().is_some_and(|s| s == "sync" || s == "update") {
            return Err("--jobs is supported only for sync and update".into());
        }
        jobs = args
            .get(position + 1)
            .ok_or("--jobs needs a count")?
            .parse()
            .map_err(|_| "--jobs must be between 1 and 8")?;
        if !(1..=8).contains(&jobs) {
            return Err("--jobs must be between 1 and 8".into());
        }
        args.drain(position..=position + 1);
        if args.iter().any(|s| s == "--jobs") {
            return Err("--jobs may only be specified once".into());
        }
    }

    let state = match args.iter().position(|s| s == "--state") {
        Some(pos) => {
            if pos + 1 >= args.len() {
                return Err("--state needs a directory".into());
            }
            let dir = PathBuf::from(args.remove(pos + 1));
            args.remove(pos);
            Some(dir)
        }
        None => None,
    };
    if args.iter().any(|s| s == "--state") {
        return Err("--state may only be specified once".into());
    }

    let mut from_shell = false;
    if let Some(position) = args.iter().position(|s| s == "--stdin") {
        args.remove(position);
        let allowed = match args.as_slice() {
            [] => true,
            [first, ..] if first == "sync" => true,
            [first] if first == "plugins" => true,
            [first, second, ..] if first == "plugins" && second == "--session" => true,
            [first, _] if first == "inspect" || first == "why" => true,
            _ => false,
        };
        if !allowed {
            return Err(
                "--stdin is supported only for sync, plugins, inspect, why and bare binit".into(),
            );
        }
        from_shell = true;
    }

    args.extend(rest);
    if args.is_empty() {
        return Ok(ParsedCli {
            state,
            command: Command::Overview { live: from_shell },
        });
    }

    let head = args.first().ok_or("missing command")?.clone();
    let command = match (head.as_str(), args.len()) {
        ("candidate", _) => Command::Candidate(args.split_off(1)),
        ("diagnose", _) => Command::Diagnose(args.split_off(1)),
        ("jump", _) => Command::Jump(args.split_off(1)),
        ("add", 2) => Command::Add {
            path: PathBuf::from(&args[1]),
            enabled: true,
        },
        ("add", 3) if args[2] == "--disabled" => Command::Add {
            path: PathBuf::from(&args[1]),
            enabled: false,
        },
        ("enable" | "disable" | "remove", 2) => Command::Change {
            id: args[1].clone(),
            action: head,
        },
        ("update", _) => Command::Update {
            args: args.split_off(1),
            jobs,
        },
        ("plugins", 1) => Command::Plugins { live: from_shell },
        ("plugins", 2 | 3)
            if args[1] == "--session" && (args.len() == 2 || args[2] == "--json") =>
        {
            if !from_shell {
                return Err("binit plugins --session requires an initialized shell".into());
            }
            Command::PluginsSession {
                json: args.len() == 3,
            }
        }
        ("inspect", 2) => Command::Inspect {
            id: args[1].clone(),
            live: from_shell,
        },
        ("why", 2) => Command::Why {
            id: args[1].clone(),
            live: from_shell,
        },
        ("diff", _) => Command::Diff(args.split_off(1)),
        ("doctor", _) => Command::Doctor(args.split_off(1)),

        ("shell", 1) => Command::Shell,
        ("apply", 1) => Command::Apply,
        ("prepare", 2) => Command::Prepare(PathBuf::from(&args[1])),
        ("sync", 1) => Command::Sync {
            jobs,
            from_shell,
            stage: false,
        },
        ("sync", 2) if args[1] == "--stage" => Command::Sync {
            jobs,
            from_shell,
            stage: true,
        },
        ("declare", 1) => Command::Declare,
        ("init", 1) => Command::Init,
        ("status", 1) => Command::Status,
        ("rollback", 1) => Command::Rollback,
        ("trust", 2) => Command::Trust {
            directory: PathBuf::from(&args[1]),
            sha256: None,
        },
        ("trust", 4) if args[2] == "--sha256" => Command::Trust {
            directory: PathBuf::from(&args[1]),
            sha256: Some(args[3].clone()),
        },
        ("project", 2) => Command::Project {
            directory: PathBuf::from(&args[1]),
            framed: false,
        },
        ("project", 3) if args[2] == "--framed" => Command::Project {
            directory: PathBuf::from(&args[1]),
            framed: true,
        },
        _ => return Err("unknown command; run binit --help".into()),
    };

    Ok(ParsedCli { state, command })
}
