//! Data-driven CLI metadata discovery for the editor daemon:
//! - Git `[alias]` discovery from user gitconfig (mtime-cached, zero subprocesses)
//! - External `<cmd>-<subcommand>` executable discovery via `$PATH` cache
//! - Opt-in sandboxed `--help` option parser for commands without manual pages

use crate::helper_daemon::PathCache;
use crate::process;
use std::collections::{HashMap, HashSet};
use std::ffi::OsStr;
use std::fs;
use std::io::Read;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

const GITCONFIG_LIMIT: u64 = 256 * 1024;
const HELP_TIMEOUT: Duration = Duration::from_millis(400);
const HELP_OUTPUT_LIMIT: usize = 64 * 1024;
const HELP_OPTION_MAX: usize = 256;

#[derive(Clone, Copy, PartialEq, Eq)]
struct FileStamp {
    dev: u64,
    ino: u64,
    size: u64,
    mtime: i64,
    mtime_nsec: i64,
}

impl FileStamp {
    fn from_path(path: &Path) -> Option<Self> {
        let meta = fs::metadata(path).ok()?;
        if !meta.is_file() || meta.len() > GITCONFIG_LIMIT {
            return None;
        }
        Some(Self {
            dev: meta.dev(),
            ino: meta.ino(),
            size: meta.len(),
            mtime: meta.mtime(),
            mtime_nsec: meta.mtime_nsec(),
        })
    }
}

pub(crate) struct GitAliasCache {
    files: HashMap<PathBuf, (Option<FileStamp>, HashSet<String>)>,
}

impl GitAliasCache {
    pub(crate) fn new() -> Self {
        Self {
            files: HashMap::new(),
        }
    }

    pub(crate) fn has_alias(&mut self, home: &Path, name: &str) -> bool {
        if !valid_token(name) {
            return false;
        }
        let mut candidates = Vec::with_capacity(2);
        if let Some(xdg) = std::env::var_os("XDG_CONFIG_HOME")
            && !xdg.is_empty()
            && Path::new(&xdg).is_absolute()
        {
            candidates.push(PathBuf::from(xdg).join("git/config"));
        } else if home.is_absolute() {
            candidates.push(home.join(".config/git/config"));
        }
        if home.is_absolute() {
            candidates.push(home.join(".gitconfig"));
        }
        for path in candidates {
            if self.file_has_alias(&path, name) {
                return true;
            }
        }
        false
    }

    fn file_has_alias(&mut self, path: &Path, name: &str) -> bool {
        let stamp = FileStamp::from_path(path);
        let needs_reload = match self.files.get(path) {
            Some((cached, _)) => *cached != stamp,
            None => true,
        };
        if needs_reload {
            let aliases = if stamp.is_some() {
                read_bounded_file(path, GITCONFIG_LIMIT)
                    .map(|text| parse_git_aliases(&text))
                    .unwrap_or_default()
            } else {
                HashSet::new()
            };
            if self.files.len() >= 16 {
                self.files.clear();
            }
            self.files.insert(path.to_path_buf(), (stamp, aliases));
        }
        self.files
            .get(path)
            .is_some_and(|(_, aliases)| aliases.contains(name))
    }
}

fn read_bounded_file(path: &Path, limit: u64) -> Option<String> {
    let file = fs::File::open(path).ok()?;
    let mut buf = Vec::new();
    file.take(limit).read_to_end(&mut buf).ok()?;
    Some(String::from_utf8_lossy(&buf).into_owned())
}

pub(crate) fn parse_git_aliases(text: &str) -> HashSet<String> {
    let mut aliases = HashSet::new();
    let mut in_alias = false;
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
            continue;
        }
        if line.starts_with('[') {
            if let Some(end) = line.find(']') {
                let header = line[1..end].trim();
                in_alias = header.eq_ignore_ascii_case("alias");
            } else {
                in_alias = false;
            }
            continue;
        }
        if !in_alias {
            continue;
        }
        let Some((key, _)) = line.split_once('=') else {
            continue;
        };
        let name = key.trim();
        if valid_token(name) {
            aliases.insert(name.to_string());
        }
    }
    aliases
}

fn valid_token(text: &str) -> bool {
    !text.is_empty()
        && text.len() <= 64
        && text
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'+'))
}

pub(crate) fn has_dynamic_subcommand(
    path_cache: &mut PathCache,
    git_aliases: &mut GitAliasCache,
    path_env: &[u8],
    cwd: &Path,
    home: &Path,
    cmd: &str,
    sub: &str,
) -> bool {
    if !valid_token(cmd) || !valid_token(sub) {
        return false;
    }
    if cmd == "git" && git_aliases.has_alias(home, sub) {
        return true;
    }
    let composite = format!("{cmd}-{sub}");
    path_cache.has_exact(path_env, cwd, composite.as_bytes())
}

pub(crate) fn resolve_command_stamp(abs_path: &OsStr, cmd: &str) -> Option<(PathBuf, String)> {
    if !valid_token(cmd) {
        return None;
    }
    for part in abs_path.as_bytes().split(|&b| b == b':') {
        if part.is_empty() {
            continue;
        }
        let candidate = Path::new(OsStr::from_bytes(part)).join(cmd);
        if let Ok(meta) = fs::metadata(&candidate)
            && process::accessible_executable(&candidate)
        {
            let stamp = format!(
                "{}:{}:{}:{}:{}",
                candidate.display(),
                meta.dev(),
                meta.ino(),
                meta.size(),
                meta.mtime()
            );
            return Some((candidate, stamp));
        }
    }
    None
}

fn clean_description(raw: &str) -> String {
    let mut out = String::new();
    let mut prev_space = true;
    for ch in raw.chars() {
        if ch.is_control() {
            if !prev_space {
                out.push(' ');
                prev_space = true;
            }
            continue;
        }
        if ch.is_whitespace() {
            if !prev_space {
                out.push(' ');
                prev_space = true;
            }
        } else {
            out.push(ch);
            prev_space = false;
        }
        if out.len() >= 160 {
            break;
        }
    }
    out.trim().to_string()
}

fn extract_option_name(token: &str) -> Option<&str> {
    let trimmed = token.trim().trim_end_matches([',', ';', ':']);
    if !trimmed.starts_with('-') || trimmed.len() < 2 {
        return None;
    }
    if trimmed == "--" {
        return None;
    }
    let bytes = trimmed.as_bytes();
    let end = if bytes.starts_with(b"--") {
        let mut i = 2;
        while i < bytes.len()
            && (bytes[i].is_ascii_alphanumeric() || matches!(bytes[i], b'-' | b'_' | b'.'))
        {
            i += 1;
        }
        if i <= 2 {
            return None;
        }
        i
    } else {
        // Short option: -x (or -xARG / -x=ARG -> keep -x)
        if !bytes[1].is_ascii_alphanumeric() && bytes[1] != b'?' {
            return None;
        }
        2
    };
    Some(&trimmed[..end])
}

/// Split an option declaration header from its description.
/// Recognizes GNU (`-a, --all   desc`), clap (`-f, --file <PATH>  desc`),
/// argparse (`--foo BAR  desc`), and tab-separated layouts.
fn split_option_line(line: &str) -> Option<(Vec<String>, String)> {
    let trimmed = line.trim_start();
    if !trimmed.starts_with('-') || trimmed.starts_with("---") {
        return None;
    }
    let bytes = trimmed.as_bytes();
    // Find boundary between option spec and description: first run of >=2 spaces or a tab
    // after at least 2 bytes.
    let mut split_at = None;
    let mut i = 2;
    while i < bytes.len() {
        if bytes[i] == b'\t' {
            split_at = Some(i);
            break;
        }
        if bytes[i] == b' ' && i + 1 < bytes.len() && bytes[i + 1] == b' ' {
            split_at = Some(i);
            break;
        }
        i += 1;
    }
    let (spec, desc) = match split_at {
        Some(pos) => (&trimmed[..pos], clean_description(&trimmed[pos..])),
        None => (trimmed, String::new()),
    };
    let mut names = Vec::new();
    for piece in spec.split([',', '/']) {
        let first = piece.split_whitespace().next().unwrap_or("");
        if let Some(opt) = extract_option_name(first)
            && !names.iter().any(|existing| existing == opt)
        {
            names.push(opt.to_string());
        }
    }
    if names.is_empty() {
        return None;
    }
    Some((names, desc))
}

pub(crate) fn parse_help_options(text: &str) -> Vec<(String, String)> {
    let mut results: Vec<(String, String)> = Vec::new();
    let mut seen = HashSet::new();
    let lines: Vec<&str> = text.lines().collect();
    let mut idx = 0usize;
    while idx < lines.len() && results.len() < HELP_OPTION_MAX {
        let line = lines[idx];
        let indent = line.len() - line.trim_start().len();
        if indent <= 8
            && let Some((names, mut desc)) = split_option_line(line)
        {
            // If description is on the immediately following deeper-indented line (common in clap),
            // pick it up.
            if desc.is_empty() && idx + 1 < lines.len() {
                let next = lines[idx + 1];
                let next_trimmed = next.trim();
                let next_indent = next.len() - next.trim_start().len();
                if !next_trimmed.is_empty()
                    && next_indent > indent
                    && !next_trimmed.starts_with('-')
                {
                    desc = clean_description(next_trimmed);
                }
            }
            for name in names {
                if results.len() >= HELP_OPTION_MAX {
                    break;
                }
                if seen.insert(name.clone()) {
                    results.push((name, desc.clone()));
                }
            }
        }
        idx += 1;
    }
    results
}

pub(crate) fn capture_help_options(
    binary: &Path,
    subcommand: Option<&str>,
    abs_path: &OsStr,
    home: &Path,
) -> Option<Vec<(String, String)>> {
    let mut cmd = Command::new(binary);
    if let Some(sub) = subcommand {
        if !valid_token(sub) {
            return None;
        }
        cmd.arg(sub);
    }
    cmd.arg("--help")
        .env_clear()
        .env("PATH", abs_path)
        .env("HOME", home)
        .env("LC_ALL", "C")
        .env("NO_COLOR", "1")
        .env("TERM", "dumb")
        .env("COLUMNS", "120")
        .stdin(Stdio::null());
    let deadline = Instant::now() + HELP_TIMEOUT;
    let output = process::capture_prompt_output(cmd, deadline, HELP_OUTPUT_LIMIT, false)
        .ok()
        .flatten()?;
    if output.is_empty() {
        return None;
    }
    let parsed = parse_help_options(&String::from_utf8_lossy(&output));
    if parsed.is_empty() {
        None
    } else {
        Some(parsed)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    #[test]
    fn parses_git_aliases_and_ignores_other_sections() {
        let cfg = r#"
[user]
    name = Demo
[alias]
    co = checkout
    lg = log --oneline --graph
    # commented = ignored
    ; semi = ignored
[color]
    ui = auto
[Alias]
    st = status -sb
"#;
        let aliases = parse_git_aliases(cfg);
        assert!(aliases.contains("co"));
        assert!(aliases.contains("lg"));
        assert!(aliases.contains("st"));
        assert!(!aliases.contains("name"));
        assert!(!aliases.contains("ui"));
        assert!(!aliases.contains("commented"));
    }

    #[test]
    fn parses_gnu_clap_and_argparse_help_options() {
        let help = r#"Usage: demo [OPTIONS]

Options:
  -v, --verbose           Enable verbose output
  -o, --output <FILE>
      Write output to FILE
      --format[=FMT]      Output format (json or text)
  -h, --help              Show this message
"#;
        let parsed = parse_help_options(help);
        let map: HashMap<_, _> = parsed.into_iter().collect();
        assert_eq!(
            map.get("-v").map(String::as_str),
            Some("Enable verbose output")
        );
        assert_eq!(
            map.get("--verbose").map(String::as_str),
            Some("Enable verbose output")
        );
        assert_eq!(
            map.get("--output").map(String::as_str),
            Some("Write output to FILE")
        );
        assert_eq!(
            map.get("--format").map(String::as_str),
            Some("Output format (json or text)")
        );
        assert_eq!(
            map.get("--help").map(String::as_str),
            Some("Show this message")
        );
    }

    #[test]
    fn captures_help_options_from_local_script() {
        let dir = crate::private_tempdir();
        let tool = dir.path().join("demo-help-tool");
        fs::write(
            &tool,
            "#!/bin/sh\nprintf 'Options:\\n  -q, --quiet   Silence logs\\n  --dry-run     Preview only\\n'\n",
        )
        .unwrap();
        fs::set_permissions(&tool, fs::Permissions::from_mode(0o700)).unwrap();
        let parsed =
            capture_help_options(&tool, None, OsStr::new("/usr/bin:/bin"), dir.path()).unwrap();
        assert!(
            parsed
                .iter()
                .any(|(o, d)| o == "--quiet" && d == "Silence logs")
        );
        assert!(
            parsed
                .iter()
                .any(|(o, d)| o == "--dry-run" && d == "Preview only")
        );
    }
}
