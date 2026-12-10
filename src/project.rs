//! Trusted project profile (`.binit-project.toml`) validation, approval, and framing.

use crate::Result;
use crate::releases;
use crate::store::{atomic_write, hash, private_dir, read_regular, text};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs;
use std::io::Write;
use std::path::{Component, Path, PathBuf};

pub(crate) const PROJECT_FILE: &str = ".binit-project.toml";

#[derive(Deserialize, Default)]
#[serde(deny_unknown_fields)]
pub(crate) struct Project {
    #[serde(default)]
    pub(crate) label: String,
    #[serde(default)]
    pub(crate) env: BTreeMap<String, String>,
    #[serde(default)]
    pub(crate) path_prepend: Vec<String>,
    #[serde(default)]
    pub(crate) python_venv: Option<String>,
    #[serde(default)]
    pub(crate) node_bin: bool,
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Trust {
    pub(crate) path: String,
    pub(crate) sha256: String,
}

fn validate_project(project: &Project) -> Result<()> {
    if project.label.len() > 80
        || project.label.chars().any(char::is_control)
        || project.env.len() > 64
    {
        return Err("invalid project label or too many variables".into());
    }
    if project.path_prepend.len() > 16
        || (project.python_venv.is_some() && project.env.contains_key("VIRTUAL_ENV"))
    {
        return Err("too many path entries or VIRTUAL_ENV conflicts with python_venv".into());
    }
    for name in project
        .path_prepend
        .iter()
        .chain(project.python_venv.iter())
    {
        if name.is_empty()
            || name.len() > 4096
            || name.contains(':')
            || name.chars().any(char::is_control)
            || Path::new(name)
                .components()
                .any(|part| !matches!(part, Component::Normal(_) | Component::CurDir))
        {
            return Err("project helper paths must stay relative to the profile directory".into());
        }
    }
    for (key, value) in &project.env {
        let safe_key = !key.is_empty()
            && key.len() <= 64
            && key
                .bytes()
                .all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b == b'_')
            && !key.as_bytes()[0].is_ascii_digit()
            && ![
                "PATH",
                "POSIXLY_CORRECT",
                "IFS",
                "ENV",
                "CDPATH",
                "SHELLOPTS",
                "BASHOPTS",
                "GLOBIGNORE",
                "PROMPT_COMMAND",
                "HOME",
                "SHELL",
                "PWD",
                "OLDPWD",
                "SHLVL",
                "RANDOM",
                "SECONDS",
                "LINENO",
                "FUNCNAME",
                "DIRSTACK",
                "PIPESTATUS",
                "EUID",
                "UID",
                "GROUPS",
                "PPID",
                "OPTIND",
                "OPTARG",
                "REPLY",
                "PS0",
                "PS1",
                "PS2",
                "PS3",
                "PS4",
            ]
            .contains(&key.as_str())
            && ![
                "BASH", "BINIT_", "HIST", "EPOCH", "COMP_", "LC_", "LD_", "DYLD_",
            ]
            .iter()
            .any(|prefix| key.starts_with(prefix))
            && key != "LANG";
        if !safe_key || value.contains('\0') || value.len() > 8192 {
            return Err(format!("unsupported project variable: {key}").into());
        }
    }
    Ok(())
}

fn read_project(directory: &Path) -> Result<(PathBuf, Vec<u8>, Project)> {
    let directory = fs::canonicalize(directory)?;
    let path = directory.join(PROJECT_FILE);
    let bytes = read_regular(&path)?;
    let project: Project = toml::from_str(std::str::from_utf8(&bytes)?)?;
    validate_project(&project)?;
    Ok((path, bytes, project))
}

/// Approves a project file and prints what was approved. With `reviewed`, approves only content
/// whose digest matches it, so a change between review and approval is refused.
pub(crate) fn trust(state: &Path, directory: &Path, reviewed: Option<&str>) -> Result<()> {
    let (path, bytes, project) = read_project(directory)?;
    let digest = hash(&bytes);
    if reviewed.is_some_and(|reviewed| reviewed != digest) {
        return Err(format!("trust: content changed since review: sha256 {digest}").into());
    }
    let path = path
        .to_str()
        .ok_or("project path must be UTF-8")?
        .to_owned();
    private_dir(state)?;
    private_dir(&state.join("trust"))?;
    let record = Trust {
        path: path.clone(),
        sha256: digest,
    };
    atomic_write(
        &state
            .join("trust")
            .join(format!("{}.toml", hash(path.as_bytes()))),
        toml::to_string_pretty(&record)?.as_bytes(),
    )?;
    println!(
        "trusted {} at {}",
        releases::plain_text(&path),
        record.sha256
    );
    println!("label  {}", releases::plain_text(&project.label));
    for (key, value) in &project.env {
        println!("env    {key}={}", value.escape_default());
    }
    for directory in &project.path_prepend {
        println!("path   {}", directory.escape_default());
    }
    if let Some(venv) = &project.python_venv {
        println!("venv   {}", venv.escape_default());
    }
    if project.node_bin {
        println!("node   node_modules/.bin");
    }
    Ok(())
}

fn project_helper_directory(root: &Path, path: &Path) -> Result<String> {
    let path = fs::canonicalize(root.join(path))?;
    if !path.is_dir() || !path.starts_with(root) {
        return Err("project helper directory leaves the trusted profile directory".into());
    }
    let name = path.to_str().ok_or("project helper path must be UTF-8")?;
    if name.contains(':') || name.chars().any(char::is_control) {
        return Err("project helper path contains a colon or control character".into());
    }
    Ok(name.to_owned())
}

pub(crate) fn project(state: &Path, directory: &Path, framed: bool) -> Result<()> {
    let directory = fs::canonicalize(directory)?;
    let root = directory.as_path();
    let mut out = std::io::stdout().lock();
    if framed {
        let file = root.join(PROJECT_FILE);
        let name = file.to_str().ok_or("project path must be UTF-8")?;
        write!(out, ":profile\0{name}\0")?;
    }
    let (path, bytes, project) = read_project(root)?;
    let name = path.to_str().ok_or("project path must be UTF-8")?;
    private_dir(state)?;
    private_dir(&state.join("trust"))?;
    let record: Trust = toml::from_str(&text(
        &state
            .join("trust")
            .join(format!("{}.toml", hash(name.as_bytes()))),
    )?)?;
    if record.path != name || record.sha256 != hash(&bytes) {
        return Err("project content changed since it was trusted".into());
    }
    if !framed
        && (!project.path_prepend.is_empty() || project.python_venv.is_some() || project.node_bin)
    {
        return Err("project helpers require --framed".into());
    }
    let mut directories = Vec::new();
    for name in &project.path_prepend {
        directories.push(project_helper_directory(root, Path::new(name))?);
    }
    let venv = project
        .python_venv
        .as_ref()
        .map(|name| {
            let root_path = Path::new(name);
            let environment = project_helper_directory(root, root_path)?;
            directories.push(project_helper_directory(root, &root_path.join("bin"))?);
            Ok::<_, Box<dyn std::error::Error>>(environment)
        })
        .transpose()?;
    let node = Path::new("node_modules/.bin");
    if project.node_bin && root.join(node).try_exists()? {
        directories.push(project_helper_directory(root, node)?);
    }
    write!(out, ":label\0{}\0", project.label)?;
    for (key, value) in project.env {
        write!(out, "{key}\0{value}\0")?;
    }
    if let Some(venv) = venv {
        write!(out, "VIRTUAL_ENV\0{venv}\0")?;
    }
    for name in directories {
        write!(out, ":path\0{name}\0")?;
    }
    if framed {
        out.write_all(b":end\0ok\0")?;
    }
    Ok(())
}
