//! Declarative user configuration (`config.toml`) for Binit's built-in editor,
//! highlighting, suggestions, history, abbreviations, prompt, and completion rules.

use crate::Result;
use crate::store::quote;
use serde::Deserialize;
use std::collections::BTreeMap;
use std::fs;
use std::io::Read;
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

const CONFIG_LIMIT: u64 = 128 * 1024;

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct UserConfig {
    pub(crate) editor: EditorSection,
    pub(crate) highlighting: HighlightingSection,
    pub(crate) suggestions: SuggestionsSection,
    pub(crate) history: HistorySection,
    pub(crate) abbreviations: AbbreviationsSection,
    pub(crate) prompt: PromptSection,
    pub(crate) commands: CommandsSection,
    pub(crate) completion: CompletionSection,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct EditorSection {
    pub(crate) menu: Option<bool>,
    pub(crate) highlighting: Option<bool>,
    pub(crate) suggestions: Option<bool>,
    pub(crate) history: Option<bool>,
    pub(crate) history_mode: Option<String>,
    pub(crate) abbreviations: Option<bool>,
    pub(crate) keys: Option<bool>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct HighlightingSection {
    pub(crate) extended: Option<bool>,
    pub(crate) errors: Option<bool>,
    pub(crate) styles: BTreeMap<String, String>,
    pub(crate) patterns: BTreeMap<String, String>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct SuggestionsSection {
    pub(crate) strategies: Option<Vec<String>>,
    pub(crate) accept: Option<String>,
    pub(crate) style: Option<String>,
    pub(crate) limit: Option<u32>,
    pub(crate) ignore: Option<String>,
    pub(crate) completion_ignore: Option<String>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct HistorySection {
    #[serde(rename = "match")]
    pub(crate) match_mode: Option<String>,
    pub(crate) scope: Option<String>,
    pub(crate) context: Option<bool>,
    pub(crate) delete: Option<bool>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct AbbreviationsSection {
    pub(crate) cursor: Option<String>,
    pub(crate) commands: BTreeMap<String, String>,
    pub(crate) anywhere: BTreeMap<String, String>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct PromptSection {
    pub(crate) format: Option<String>,
    pub(crate) separator: Option<String>,
    pub(crate) styles: BTreeMap<String, String>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct CommandsSection {
    pub(crate) precommands: Vec<String>,
    pub(crate) dir_commands: Vec<String>,
    pub(crate) subcommands: BTreeMap<String, Vec<String>>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub(crate) struct CompletionSection {
    pub(crate) triggers: Vec<String>,
    pub(crate) process_commands: Vec<String>,
    pub(crate) help_fallback: Option<bool>,
}

pub(crate) fn default_config_path() -> Option<PathBuf> {
    if let Some(explicit) = std::env::var_os("BINIT_CONFIG")
        && !explicit.is_empty()
    {
        let p = PathBuf::from(explicit);
        if p.is_absolute() {
            return Some(p);
        }
        return None;
    }
    if let Some(xdg) = std::env::var_os("XDG_CONFIG_HOME")
        && !xdg.is_empty()
    {
        let p = PathBuf::from(xdg);
        if p.is_absolute() {
            return Some(p.join("binit/config.toml"));
        }
    }
    if let Some(home) = std::env::var_os("HOME")
        && !home.is_empty()
    {
        let p = PathBuf::from(home);
        if p.is_absolute() {
            return Some(p.join(".config/binit/config.toml"));
        }
    }
    None
}

fn valid_sgr(text: &str) -> bool {
    !text.is_empty()
        && text.len() <= 23
        && !text.starts_with(';')
        && !text.ends_with(';')
        && !text.contains(";;")
        && text.bytes().all(|b| b.is_ascii_digit() || b == b';')
}

fn valid_word_token(text: &str) -> bool {
    !text.is_empty()
        && text.len() <= 64
        && text
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'+' | b'*'))
}

fn validate_config(cfg: &UserConfig) -> Result<()> {
    if let Some(mode) = &cfg.editor.history_mode
        && !matches!(mode.as_str(), "search" | "live")
    {
        return Err(format!("config: editor.history_mode must be search or live: {mode}").into());
    }
    for (k, v) in &cfg.highlighting.styles {
        if !valid_word_token(k) || !valid_sgr(v) {
            return Err(format!("config: invalid highlighting.styles entry {k}={v}").into());
        }
    }
    for (k, v) in &cfg.highlighting.patterns {
        if k.is_empty() || k.contains(['\n', '\r', '\0']) || !valid_sgr(v) {
            return Err(format!("config: invalid highlighting.patterns entry {k}").into());
        }
    }
    if let Some(strats) = &cfg.suggestions.strategies {
        if strats.is_empty() || strats.len() > 5 {
            return Err("config: suggestions.strategies must list 1 to 5 entries".into());
        }
        for s in strats {
            if !matches!(
                s.as_str(),
                "history" | "previous" | "completion" | "directory" | "path"
            ) {
                return Err(format!("config: unknown suggestion strategy: {s}").into());
            }
        }
    }
    if let Some(acc) = &cfg.suggestions.accept
        && !matches!(acc.as_str(), "full" | "word" | "character")
    {
        return Err(format!("config: invalid suggestions.accept: {acc}").into());
    }
    if let Some(style) = &cfg.suggestions.style
        && !matches!(
            style.as_str(),
            "dim-italic" | "dim" | "italic" | "plain" | "bold" | "underline"
        )
        && !valid_sgr(style)
    {
        return Err(format!("config: invalid suggestions.style: {style}").into());
    }
    if let Some(lim) = cfg.suggestions.limit
        && !(1..=4096).contains(&lim)
    {
        return Err("config: suggestions.limit must be between 1 and 4096".into());
    }
    if let Some(m) = &cfg.history.match_mode
        && !matches!(m.as_str(), "literal" | "words" | "fuzzy")
    {
        return Err(format!("config: invalid history.match: {m}").into());
    }
    if let Some(sc) = &cfg.history.scope
        && !matches!(sc.as_str(), "all" | "directory" | "session")
    {
        return Err(format!("config: invalid history.scope: {sc}").into());
    }
    for (k, v) in &cfg.prompt.styles {
        if k.is_empty() || k.contains(['\n', '\r', '\0']) || !valid_sgr(v) {
            return Err(format!("config: invalid prompt.styles entry {k}={v}").into());
        }
    }
    for (cmd, subs) in &cfg.commands.subcommands {
        if !valid_word_token(cmd) || subs.iter().any(|s| !valid_word_token(s)) {
            return Err(format!("config: invalid commands.subcommands entry for {cmd}").into());
        }
    }
    Ok(())
}

pub(crate) fn load_config(path: &Path) -> Result<UserConfig> {
    let meta = fs::metadata(path)?;
    let uid = unsafe { libc::geteuid() };
    if !meta.is_file() || meta.len() > CONFIG_LIMIT {
        return Err(format!(
            "config must be a regular file of at most 128 KiB: {}",
            path.display()
        )
        .into());
    }
    if meta.uid() != uid || (meta.mode() & 0o022) != 0 {
        return Err(format!(
            "config must belong to the current user and not be group/world writable: {}",
            path.display()
        )
        .into());
    }
    let mut bytes = Vec::new();
    fs::File::open(path)?
        .take(CONFIG_LIMIT + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() as u64 > CONFIG_LIMIT {
        return Err("config file exceeds 128 KiB".into());
    }
    let cfg: UserConfig = toml::from_str(std::str::from_utf8(&bytes)?)?;
    validate_config(&cfg)?;
    Ok(cfg)
}

fn emit_var(out: &mut String, name: &str, value: &str, force: bool) {
    if force {
        out.push_str(&format!("{name}={}\n", quote(value)));
    } else {
        out.push_str(&format!("[[ -v {name} ]] || {name}={}\n", quote(value)));
    }
}

fn emit_assoc(out: &mut String, name: &str, entries: &BTreeMap<String, String>, force: bool) {
    if entries.is_empty() {
        return;
    }
    out.push_str(&format!("declare -gA {name}\n"));
    for (k, v) in entries {
        if k.contains('\0') || v.contains('\0') {
            continue;
        }
        let qk = quote(k);
        let qv = quote(v);
        if force {
            out.push_str(&format!("{name}[{qk}]={qv}\n"));
        } else {
            out.push_str(&format!("[[ -v {name}[{qk}] ]] || {name}[{qk}]={qv}\n"));
        }
    }
}

pub(crate) fn emit_shell(cfg: &UserConfig, force: bool) -> String {
    let mut out = String::new();
    if let Some(v) = cfg.highlighting.extended {
        emit_var(
            &mut out,
            "BINIT_HIGHLIGHT_EXTENDED",
            if v { "1" } else { "0" },
            force,
        );
    }
    if let Some(v) = cfg.highlighting.errors {
        emit_var(
            &mut out,
            "BINIT_HIGHLIGHT_ERRORS",
            if v { "1" } else { "0" },
            force,
        );
    }
    if !cfg.highlighting.styles.is_empty() {
        let joined: Vec<String> = cfg
            .highlighting
            .styles
            .iter()
            .map(|(k, v)| format!("{k}={v}"))
            .collect();
        emit_var(&mut out, "BINIT_HIGHLIGHT_STYLES", &joined.join(","), force);
    }
    if !cfg.highlighting.patterns.is_empty() {
        let joined: Vec<String> = cfg
            .highlighting
            .patterns
            .iter()
            .map(|(k, v)| format!("{k}={v}"))
            .collect();
        emit_var(
            &mut out,
            "BINIT_HIGHLIGHT_PATTERNS",
            &joined.join("\n"),
            force,
        );
    }
    if let Some(strats) = &cfg.suggestions.strategies {
        emit_var(
            &mut out,
            "BINIT_SUGGESTION_STRATEGIES",
            &strats.join(","),
            force,
        );
    }
    if let Some(acc) = &cfg.suggestions.accept {
        emit_var(&mut out, "BINIT_SUGGESTION_ACCEPT", acc, force);
    }
    if let Some(style) = &cfg.suggestions.style {
        emit_var(&mut out, "BINIT_SUGGESTION_STYLE", style, force);
    }
    if let Some(limit) = cfg.suggestions.limit {
        emit_var(
            &mut out,
            "BINIT_SUGGESTION_LIMIT",
            &limit.to_string(),
            force,
        );
    }
    if let Some(ignore) = &cfg.suggestions.ignore {
        emit_var(&mut out, "BINIT_SUGGESTION_IGNORE", ignore, force);
    }
    if let Some(ci) = &cfg.suggestions.completion_ignore {
        emit_var(&mut out, "BINIT_SUGGESTION_COMPLETION_IGNORE", ci, force);
    }
    if let Some(mode) = &cfg.editor.history_mode {
        emit_var(&mut out, "BINIT_HISTORY_MODE", mode, force);
    }
    if let Some(m) = &cfg.history.match_mode {
        emit_var(&mut out, "BINIT_HISTORY_MATCH", m, force);
    }
    if let Some(sc) = &cfg.history.scope {
        emit_var(&mut out, "BINIT_HISTORY_SCOPE", sc, force);
    }
    if let Some(ctx) = cfg.history.context {
        emit_var(
            &mut out,
            "BINIT_HISTORY_CONTEXT",
            if ctx { "1" } else { "0" },
            force,
        );
    }
    if let Some(del) = cfg.history.delete {
        emit_var(
            &mut out,
            "BINIT_HISTORY_DELETE",
            if del { "1" } else { "0" },
            force,
        );
    }
    if let Some(cur) = &cfg.abbreviations.cursor {
        emit_var(&mut out, "BINIT_ABBREVIATION_CURSOR", cur, force);
    }
    emit_assoc(
        &mut out,
        "BINIT_ABBREVIATIONS",
        &cfg.abbreviations.commands,
        force,
    );
    emit_assoc(
        &mut out,
        "BINIT_ABBREVIATIONS_ANYWHERE",
        &cfg.abbreviations.anywhere,
        force,
    );
    if let Some(fmt) = &cfg.prompt.format {
        emit_var(&mut out, "BINIT_PROMPT_SEGMENT_FORMAT", fmt, force);
    }
    if let Some(sep) = &cfg.prompt.separator {
        emit_var(&mut out, "BINIT_PROMPT_SEPARATOR", sep, force);
    }
    emit_assoc(&mut out, "BINIT_PROMPT_STYLES", &cfg.prompt.styles, force);
    if !cfg.commands.precommands.is_empty() {
        emit_var(
            &mut out,
            "BINIT_PRECOMMANDS",
            &cfg.commands.precommands.join(","),
            force,
        );
    }
    if !cfg.commands.dir_commands.is_empty() {
        emit_var(
            &mut out,
            "BINIT_DIR_COMMANDS",
            &cfg.commands.dir_commands.join(","),
            force,
        );
    }
    if !cfg.commands.subcommands.is_empty() {
        let joined: Vec<String> = cfg
            .commands
            .subcommands
            .iter()
            .map(|(cmd, subs)| format!("{cmd}:{}", subs.join(",")))
            .collect();
        emit_var(&mut out, "BINIT_SUBCOMMANDS", &joined.join(";"), force);
    }
    if !cfg.completion.triggers.is_empty() {
        emit_var(
            &mut out,
            "BINIT_COMPLETION_TRIGGERS",
            &cfg.completion.triggers.join(","),
            force,
        );
    }
    if !cfg.completion.process_commands.is_empty() {
        emit_var(
            &mut out,
            "BINIT_PROCESS_COMMANDS",
            &cfg.completion.process_commands.join(","),
            force,
        );
    }
    if let Some(hf) = cfg.completion.help_fallback {
        emit_var(
            &mut out,
            "BINIT_HELP_FALLBACK",
            if hf { "1" } else { "0" },
            force,
        );
    }

    // Apply declarative editor feature toggles when running in an interactive shell.
    let mut toggles = Vec::new();
    if let Some(on) = cfg.editor.menu {
        toggles.push(format!(
            "builtin binit_complete {} >/dev/null 2>&1 || :",
            if on { "on" } else { "off" }
        ));
    }
    for (feat, val) in [
        ("highlighting", cfg.editor.highlighting),
        ("suggestions", cfg.editor.suggestions),
        ("history", cfg.editor.history),
        ("abbreviations", cfg.editor.abbreviations),
        ("keys", cfg.editor.keys),
    ] {
        if let Some(on) = val {
            if force && on {
                // Disable first on reload so updated BINIT_* options are re-parsed cleanly.
                toggles.push(format!(
                    "builtin binit_complete editor {feat} off >/dev/null 2>&1 || :"
                ));
            }
            let setting = if feat == "abbreviations" && on && !force {
                "auto"
            } else if on {
                "on"
            } else {
                "off"
            };
            toggles.push(format!(
                "builtin binit_complete editor {feat} {setting} >/dev/null 2>&1 || :"
            ));
        }
    }
    if !toggles.is_empty() {
        out.push_str(
            "if [[ $- == *i* ]] && __binit_load_completion >/dev/null 2>&1 && __binit_has_completion; then\n",
        );
        for line in toggles {
            out.push_str("  ");
            out.push_str(&line);
            out.push('\n');
        }
        out.push_str("fi\n");
    }
    out
}

pub(crate) fn emit_startup() -> Result<String> {
    let Some(path) = default_config_path() else {
        return Ok(String::new());
    };
    if !path.exists() {
        return Ok(String::new());
    }
    let cfg = load_config(&path)?;
    Ok(emit_shell(&cfg, false))
}

pub(crate) fn command(args: &[String]) -> Result<()> {
    let action = args.first().map(String::as_str).unwrap_or("path");
    let mut path_override: Option<PathBuf> = None;
    let mut force = false;
    let mut idx = 1usize;
    while idx < args.len() {
        match args[idx].as_str() {
            "--force" => {
                force = true;
                idx += 1;
            }
            "--path" => {
                let p = args.get(idx + 1).ok_or("--path needs a file path")?;
                path_override = Some(PathBuf::from(p));
                idx += 2;
            }
            other => return Err(format!("unknown config option: {other}").into()),
        }
    }
    let path = match path_override {
        Some(p) => p,
        None => default_config_path().ok_or("cannot determine config.toml path")?,
    };
    match action {
        "path" => {
            println!("{}", path.display());
            Ok(())
        }
        "check" => {
            if !path.exists() {
                return Err(format!("config file not found: {}", path.display()).into());
            }
            let _ = load_config(&path)?;
            println!("ok {}", path.display());
            Ok(())
        }
        "emit" => {
            if !path.exists() {
                return Ok(());
            }
            let cfg = load_config(&path)?;
            print!("{}", emit_shell(&cfg, force));
            Ok(())
        }
        other => {
            Err(format!("unknown config action: {other} (expected path, check, or emit)").into())
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    #[test]
    fn parses_and_emits_declarative_config_with_env_precedence() {
        let dir = crate::private_tempdir();
        let file = dir.path().join("config.toml");
        fs::write(
            &file,
            r#"
[editor]
highlighting = true
suggestions = true
abbreviations = true

[highlighting]
extended = true
errors = true
styles = { subcommand = "1;35" }
patterns = { "rm -rf *" = "1;37;41" }

[suggestions]
strategies = ["history", "path"]
style = "38;5;242"

[abbreviations]
cursor = "%"
commands = { gcmsg = 'git commit -m "%"' }
anywhere = { L = "| less" }

[prompt]
format = "<%s>"
styles = { git = "1;32" }

[completion]
help_fallback = true
"#,
        )
        .unwrap();
        fs::set_permissions(&file, fs::Permissions::from_mode(0o600)).unwrap();
        let cfg = load_config(&file).unwrap();
        let startup = emit_shell(&cfg, false);
        assert!(startup.contains("[[ -v BINIT_HIGHLIGHT_ERRORS ]] || BINIT_HIGHLIGHT_ERRORS='1'"));
        assert!(
            startup
                .contains("[[ -v BINIT_SUGGESTION_STYLE ]] || BINIT_SUGGESTION_STYLE='38;5;242'")
        );
        assert!(startup.contains("BINIT_ABBREVIATIONS['gcmsg']='git commit -m \"%\"'"));
        assert!(startup.contains("BINIT_ABBREVIATIONS_ANYWHERE['L']='| less'"));
        assert!(startup.contains("BINIT_PROMPT_STYLES['git']='1;32'"));
        assert!(startup.contains("binit_complete editor highlighting on"));

        let reload = emit_shell(&cfg, true);
        assert!(reload.contains("BINIT_HIGHLIGHT_ERRORS='1'\n"));
        assert!(reload.contains("binit_complete editor highlighting off"));
        assert!(reload.contains("binit_complete editor highlighting on"));
    }

    #[test]
    fn rejects_invalid_sgr_and_unknown_fields() {
        let dir = crate::private_tempdir();
        let bad_sgr = dir.path().join("bad.toml");
        fs::write(
            &bad_sgr,
            "[highlighting]\nstyles = { command = '31;evil' }\n",
        )
        .unwrap();
        fs::set_permissions(&bad_sgr, fs::Permissions::from_mode(0o600)).unwrap();
        assert!(load_config(&bad_sgr).is_err());

        let unknown = dir.path().join("unknown.toml");
        fs::write(&unknown, "[editor]\nmade_up = true\n").unwrap();
        fs::set_permissions(&unknown, fs::Permissions::from_mode(0o600)).unwrap();
        assert!(load_config(&unknown).is_err());
    }
}
