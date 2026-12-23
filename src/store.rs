//! Content-addressed generation store, lock verification, and atomic state I/O.

use crate::{
    Result, acquire, git, init_stamp, lazy_runtime, manager, package, publication, remote,
};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, OpenOptions};
use std::io::{Read, Write};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::{Component, Path, PathBuf};

pub(crate) const MAX_BYTES: u64 = 2 * 1024 * 1024;
/// Binit's own native module, which the binary embeds; a debug build with a grammar exceeds 2 MiB.
pub(crate) const MAX_MODULE_BYTES: u64 = 16 * 1024 * 1024;
pub(crate) const MAX_FILES: usize = 128;

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Config {
    pub(crate) schema: u32,
    pub(crate) plugins: Vec<PluginPath>,
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct PluginPath {
    pub(crate) path: PathBuf,
    #[serde(default = "yes")]
    pub(crate) enabled: bool,
}

fn yes() -> bool {
    true
}

#[derive(Clone, PartialEq, Eq, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Plugin {
    pub(crate) schema: u32,
    pub(crate) id: String,
    pub(crate) entry: String,
    pub(crate) load: String,
    #[serde(default)]
    pub(crate) delay_ms: u64,
    #[serde(default)]
    pub(crate) event: String,
    #[serde(default)]
    pub(crate) when: String,
    #[serde(default)]
    pub(crate) watch: Vec<String>,
    #[serde(default)]
    pub(crate) requires: Vec<String>,
    #[serde(default)]
    pub(crate) depends: Vec<String>,
    #[serde(default)]
    pub(crate) completions: Vec<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub(crate) commands: Vec<String>,
    /// `PATH:NAME` items: package files exposed as programs on PATH.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub(crate) bin: Vec<String>,
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Lock {
    pub(crate) schema: u32,
    pub(crate) plugins: Vec<Plugin>,
    #[serde(default)]
    pub(crate) catalog: Vec<manager::Installed>,
    /// Program name to the plugin that provides it.
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub(crate) bin: BTreeMap<String, String>,
    pub(crate) files: BTreeMap<String, String>,
}

pub(crate) fn hash(bytes: &[u8]) -> String {
    format!("{:x}", Sha256::digest(bytes))
}

pub(crate) fn quote(text: &str) -> String {
    format!("'{}'", text.replace('\'', "'\\''"))
}

pub(crate) fn text(path: &Path) -> Result<String> {
    let bytes = read_regular(path)?;
    Ok(String::from_utf8(bytes)?)
}

pub(crate) fn read_regular(path: &Path) -> Result<Vec<u8>> {
    read_regular_limit(path, MAX_BYTES)
}

pub(crate) fn read_regular_limit(path: &Path, limit: u64) -> Result<Vec<u8>> {
    let meta = fs::symlink_metadata(path)?;
    if !meta.is_file() || meta.len() > limit {
        return Err(format!(
            "expected a regular file of at most {} MiB: {}",
            limit / (1024 * 1024),
            path.display()
        )
        .into());
    }
    let mut bytes = Vec::new();
    OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(path)?
        .take(limit + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() as u64 > limit {
        return Err("file exceeds size limit".into());
    }
    Ok(bytes)
}

pub(crate) fn snapshot_limit(file: &str, lock: &Lock) -> u64 {
    if matches!(file, "completion.so" | "completion-5.2.so") {
        return MAX_MODULE_BYTES;
    }
    let program = file
        .strip_prefix("bin/")
        .is_some_and(|name| lock.bin.contains_key(name))
        || lock.plugins.iter().any(|plugin| {
            file.strip_prefix(&format!("plugins/{}/", plugin.id))
                .is_some_and(|path| {
                    plugin
                        .bin
                        .iter()
                        .any(|item| split_bin(item).is_some_and(|(entry, _)| entry == path))
                })
        });
    if program {
        acquire::MAX_PROGRAM_BYTES
    } else {
        MAX_BYTES
    }
}

pub(crate) fn snapshot_file(root: &Path, file: &str, lock: &Lock) -> Result<Vec<u8>> {
    read_regular_limit(&root.join(file), snapshot_limit(file, lock))
}

pub(crate) fn snapshot_hash(root: &Path, file: &str, lock: &Lock) -> Result<String> {
    let limit = snapshot_limit(file, lock);
    let path = root.join(file);
    let meta = fs::symlink_metadata(&path)?;
    if !meta.is_file() || meta.len() > limit {
        return Err(format!(
            "expected a regular file of at most {} MiB: {}",
            limit / (1024 * 1024),
            path.display()
        )
        .into());
    }
    let mut input = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(path)?
        .take(limit + 1);
    let mut digest = Sha256::new();
    let mut buffer = [0; 16384];
    let mut total = 0u64;
    loop {
        let count = match input.read(&mut buffer) {
            Ok(count) => count,
            Err(error) if error.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(error.into()),
        };
        if count == 0 {
            break;
        }
        total += count as u64;
        if total > limit {
            return Err("file exceeds size limit".into());
        }
        digest.update(&buffer[..count]);
    }
    Ok(format!("{:x}", digest.finalize()))
}

pub(crate) fn private_dir(path: &Path) -> Result<()> {
    if !path.exists() {
        // Only the state directory is private; its parents keep their usual mode.
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent)?;
        }
        match fs::DirBuilder::new().mode(0o700).create(path) {
            // Another shell created it first; the check below still applies to it.
            Err(error) if error.kind() != std::io::ErrorKind::AlreadyExists => {
                return Err(error.into());
            }
            _ => {}
        }
    }
    check_private_dir(path)
}

pub(crate) fn check_private_dir(path: &Path) -> Result<()> {
    let meta = fs::symlink_metadata(path)?;
    // State contains executable startup files and must belong to this user.
    let current_uid = unsafe { libc::geteuid() };
    if !meta.is_dir() || meta.uid() != current_uid || meta.permissions().mode() & 0o077 != 0 {
        return Err(format!(
            "state directory must be a private directory (mode 700): {}",
            path.display()
        )
        .into());
    }
    Ok(())
}

/// Tests that hand a temporary directory to code requiring a private state
/// directory must not depend on the caller's umask.
#[cfg(test)]
pub(crate) fn private_tempdir() -> tempfile::TempDir {
    tempfile::Builder::new()
        .permissions(fs::Permissions::from_mode(0o700))
        .tempdir()
        .unwrap()
}

pub(crate) fn atomic_write(path: &Path, bytes: &[u8]) -> Result<()> {
    atomic_write_mode(path, bytes, 0o600)
}

pub(crate) fn atomic_write_mode(path: &Path, bytes: &[u8], mode: u32) -> Result<()> {
    write_atomic(path, bytes, mode, true)
}

pub(crate) fn write_atomic(path: &Path, bytes: &[u8], mode: u32, sync: bool) -> Result<()> {
    let parent = path.parent().ok_or("missing parent")?;
    private_dir(parent)?;
    let temp = parent.join(format!(".write-{}-{}", std::process::id(), unique()));
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(mode)
        .open(&temp)?;
    let written = (|| {
        file.write_all(bytes)?;
        // The umask must not change the mode that verification expects.
        file.set_permissions(fs::Permissions::from_mode(mode))?;
        if sync {
            file.sync_all()?;
        }
        fs::rename(&temp, path)
    })();
    // A full disk must not collect partial files.
    if written.is_err() {
        let _ = fs::remove_file(&temp);
    }
    Ok(written?)
}

pub(crate) fn unique() -> u128 {
    static SEQUENCE: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
    let sequence = SEQUENCE.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
    let clock = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    (clock << 64) | u128::from(sequence)
}

pub(crate) fn valid_name(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 64
        && name.as_bytes()[0].is_ascii_alphabetic()
        && name
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
}

pub(crate) fn valid_relative(path: &str) -> bool {
    !path.is_empty()
        && Path::new(path)
            .components()
            .all(|c| matches!(c, Component::Normal(_)))
        && !path.contains(['\n', '\r', '\0'])
}

pub(crate) fn valid_command_name(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 64
        && name.as_bytes()[0].is_ascii_alphanumeric()
        && name
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'+' | b'-'))
}

pub(crate) fn split_bin(item: &str) -> Option<(&str, &str)> {
    item.rsplit_once(':')
        .filter(|(path, name)| package::valid_declared_file(path) && valid_command_name(name))
}

pub(crate) fn validate_plugin(plugin: &Plugin) -> Result<()> {
    if plugin.schema != 1
        || !valid_name(&plugin.id)
        || !valid_relative(&plugin.entry)
        || !plugin.entry.ends_with(".bash")
        || ![
            "startup",
            "prompt",
            "wait",
            "completion",
            "command",
            "timed",
            "event",
            "watch",
        ]
        .contains(&plugin.load.as_str())
        || plugin
            .requires
            .iter()
            .chain(&plugin.depends)
            .chain(&plugin.completions)
            .chain(&plugin.commands)
            .any(|s| !valid_name(s))
        || (plugin.load == "completion") == plugin.completions.is_empty()
        || (plugin.load == "command") == plugin.commands.is_empty()
        || plugin
            .commands
            .iter()
            .any(|s| s == "binit" || s.starts_with("__binit_"))
        || plugin.delay_ms > 86_400_000
        || (!plugin.event.is_empty() && !valid_name(&plugin.event))
        || (!plugin.when.is_empty()
            && (!valid_name(&plugin.when) || plugin.when.starts_with("__binit_")))
        || (plugin.load == "event" && plugin.event.is_empty())
        || (plugin.load == "watch" && plugin.watch.is_empty())
        || plugin.watch.len() > 128
        || plugin
            .watch
            .iter()
            .any(|path| !Path::new(path).is_absolute() || path.contains([',', '\n', '\r', '\0']))
        || plugin.bin.iter().any(|s| split_bin(s).is_none())
    {
        return Err(format!("invalid plugin manifest: {}", plugin.id).into());
    }
    Ok(())
}

pub(crate) fn collect(
    root: &Path,
    relative: &Path,
    files: &mut BTreeMap<String, Vec<u8>>,
) -> Result<()> {
    if relative.components().count() > 16 {
        return Err("plugin directory nesting exceeds 16 levels".into());
    }
    let mut entries = fs::read_dir(root.join(relative))?.collect::<std::io::Result<Vec<_>>>()?;
    entries.sort_by_key(|entry| entry.file_name());
    for entry in entries {
        // A local checkout is a package source, not a snapshot of Git's database.
        if entry.file_name() == ".git" {
            continue;
        }
        let rel = relative.join(entry.file_name());
        let name = rel.to_str().ok_or("plugin paths must be UTF-8")?;
        if !valid_relative(name) {
            return Err("invalid package path".into());
        }
        let meta = fs::symlink_metadata(entry.path())?;
        if meta.is_dir() {
            collect(root, &rel, files)?;
        } else if meta.is_file() {
            files.insert(name.to_owned(), read_regular(&entry.path())?);
        } else {
            return Err(format!(
                "symlinks and special files are not supported: {}",
                entry.path().display()
            )
            .into());
        }
        if files.len() > MAX_FILES
            || files.values().map(Vec::len).sum::<usize>() > MAX_BYTES as usize
        {
            return Err("plugin package exceeds 128 files or 2 MiB".into());
        }
    }
    Ok(())
}

fn visit(
    id: &str,
    plugins: &BTreeMap<String, Plugin>,
    pending: &mut BTreeSet<String>,
    done: &mut BTreeSet<String>,
    order: &mut Vec<String>,
) -> Result<()> {
    if done.contains(id) {
        return Ok(());
    }
    let plugin = plugins
        .get(id)
        .ok_or_else(|| format!("missing dependency: {id}"))?;
    if !pending.insert(id.to_owned()) {
        return Err(format!("dependency cycle at {id}").into());
    }
    for dependency in &plugin.depends {
        visit(dependency, plugins, pending, done, order)?;
    }
    pending.remove(id);
    done.insert(id.to_owned());
    order.push(id.to_owned());
    Ok(())
}

pub(crate) fn prepare(config: &Path, state: &Path) -> Result<String> {
    let config_path = fs::canonicalize(config)?;
    let bytes = read_regular(&config_path)?;
    let generation = install_config(&config_path, &bytes, state)?;
    select_generation(state, &generation)?;
    Ok(generation)
}

pub(crate) fn install_config(config_path: &Path, bytes: &[u8], state: &Path) -> Result<String> {
    let config: Config = toml::from_str(std::str::from_utf8(bytes)?)?;
    if config.schema != 1 {
        return Err("unsupported config schema".into());
    }
    if config.plugins.len() > 64 {
        return Err("at most 64 plugins are supported".into());
    }
    let mut plugins = BTreeMap::new();
    let mut packages = BTreeMap::new();
    let mut catalog = Vec::new();
    for spec in config.plugins {
        let path = config_path.parent().unwrap().join(spec.path);
        let (item, files) = manager::package(&path, spec.enabled)?;
        let plugin = &item.plugin;
        if plugins.contains_key(&plugin.id) {
            return Err(format!("duplicate plugin: {}", plugin.id).into());
        }
        plugins.insert(plugin.id.clone(), plugin.clone());
        catalog.push(item);
        packages.extend(files);
    }
    install_generation(catalog, packages, state)
}

fn registration(order: &[String], plugins: &BTreeMap<String, Plugin>) -> String {
    if order.is_empty() {
        return String::new();
    }
    let mut ids = String::from("__binit_ids+=(");
    let mut prompt_ids = Vec::new();
    let mut tables: Vec<String> = [
        "entry",
        "load_kind",
        "requires",
        "depends",
        "state",
        "load_us",
        "hook_us",
        "hook_calls",
        "commands",
        "completions",
        "reason",
        "delay_ms",
        "event",
        "when",
        "watch",
    ]
    .iter()
    .map(|name| format!("__binit_{name}+=("))
    .collect();
    let mut owners = String::new();
    for id in order {
        let p = &plugins[id];
        let key = quote(id);
        ids.push_str(&format!(" {key}"));
        if p.load == "prompt" {
            prompt_ids.push(key.clone());
        }
        let values = [
            format!(
                "\"$__binit_generation_dir\"/{}",
                quote(&format!("plugins/{id}/{}", p.entry))
            ),
            quote(&p.load),
            quote(&p.requires.join(" ")),
            quote(&p.depends.join(" ")),
            "pending".into(),
            "0".into(),
            "0".into(),
            "0".into(),
            quote(&p.commands.join(" ")),
            quote(&p.completions.join(" ")),
            "''".into(),
            p.delay_ms.to_string(),
            quote(&p.event),
            quote(&p.when),
            quote(&p.watch.join(",")),
        ];
        for (table, value) in tables.iter_mut().zip(values) {
            table.push_str(&format!(" [{key}]={value}"));
        }
        for command in &p.completions {
            owners.push_str(&format!(
                "__binit_completion_owner[{}]={key}\n",
                quote(command)
            ));
        }
        for command in &p.commands {
            owners.push_str(&format!(
                "__binit_command_owner[{}]={key}\n",
                quote(command)
            ));
        }
    }
    let mut text = ids + " )\n";
    if !prompt_ids.is_empty() {
        text.push_str(&format!(
            "__binit_prompt_ids+=( {} )\n",
            prompt_ids.join(" ")
        ));
    }
    for table in tables {
        text.push_str(&table);
        text.push_str(" )\n");
    }
    text + &owners
}

fn line_key(declaration: &[String]) -> String {
    declaration
        .iter()
        .map(|argument| format!("{}:{argument}", argument.len()))
        .collect()
}

pub(crate) fn publish(
    catalog: Vec<manager::Installed>,
    packages: BTreeMap<String, Vec<u8>>,
    state: &Path,
) -> Result<String> {
    let generation = install_generation(catalog, packages, state)?;
    select_generation(state, &generation)?;
    Ok(generation)
}

pub(crate) fn install_generation(
    catalog: Vec<manager::Installed>,
    mut packages: BTreeMap<String, Vec<u8>>,
    state: &Path,
) -> Result<String> {
    if catalog.len() > 64 {
        return Err("at most 64 plugins are supported".into());
    }
    let mut plugins = BTreeMap::new();
    let mut ids = BTreeSet::new();
    let mut completions = BTreeSet::new();
    let mut commands = BTreeSet::new();
    for item in &catalog {
        validate_plugin(&item.plugin)?;
        if !ids.insert(item.plugin.id.as_str()) {
            return Err(format!("duplicate plugin id: {}", item.plugin.id).into());
        }
        if !item.enabled {
            continue;
        }
        package::check_snapshot_minimum(&item.plugin.id, &packages)?;
        for command in &item.plugin.completions {
            if !completions.insert(command.clone()) {
                return Err(format!("duplicate completion: {command}").into());
            }
        }
        for command in &item.plugin.commands {
            if !commands.insert(command.clone()) {
                return Err(format!("duplicate command trigger: {command}").into());
            }
        }
        plugins.insert(item.plugin.id.clone(), item.plugin.clone());
    }
    let mut order = Vec::new();
    let mut pending = BTreeSet::new();
    let mut done = BTreeSet::new();
    for id in plugins.keys() {
        visit(id, &plugins, &mut pending, &mut done, &mut order)?;
    }
    // Programs of enabled plugins are copied to bin/NAME in the generation.
    let mut bin = BTreeMap::new();
    for item in catalog.iter().filter(|item| item.enabled) {
        let id = &item.plugin.id;
        for entry in &item.plugin.bin {
            let (path, name) = split_bin(entry).ok_or("invalid bin entry")?;
            let bytes = packages
                .get(&format!("plugins/{id}/{path}"))
                .ok_or_else(|| format!("plugin {id}: bin file is missing: {path}"))?
                .clone();
            if let Some(other) = bin.insert(name.to_owned(), id.clone()) {
                return Err(format!(
                    "duplicate command {name}: provided by plugins {other} and {id}"
                )
                .into());
            }
            packages.insert(format!("bin/{name}"), bytes);
        }
    }
    private_dir(state)?;
    let state = fs::canonicalize(state)?;
    let executable = std::env::current_exe()?;
    let mut init = format!(
        "# Generated initialization plan; changes require prepare.\n[[ $- == *i* && ${{BINIT_SAFE-0}} != 1 ]] || return 0\n[[ ${{__binit_active-0}} != 1 ]] || return 0\nBINIT_STATE_DIR={}\nif [[ -n ${{__binit_check_state-}} ]]; then BINIT_STATE_DIR=$__binit_check_state; fi\n__binit_manager={}\n__binit_generation_dir=${{BASH_SOURCE[0]%/*}}\n[[ ${{BASH_SOURCE[0]}} == */* ]] || __binit_generation_dir=.\n[[ $__binit_generation_dir == /* ]] || __binit_generation_dir=$PWD/$__binit_generation_dir\nsource \"$__binit_generation_dir/runtime.bash\" || return\n",
        quote(state.to_str().ok_or("state path must be UTF-8")?),
        quote(executable.to_str().ok_or("binary path must be UTF-8")?)
    );
    init.push_str(if cfg!(binit_dual_native) {
        "__binit_native_layout=dual\n"
    } else {
        "__binit_native_layout=single\n"
    });
    if !bin.is_empty() {
        let directory = state.join("generations");
        if directory
            .to_str()
            .ok_or("state path must be UTF-8")?
            .contains(':')
        {
            return Err("the state path must not contain ':' when plugins provide commands".into());
        }
        init.push_str(
            "case :$PATH: in *:\"$__binit_generation_dir/bin\":*) ;; *) PATH=$__binit_generation_dir/bin${PATH:+:$PATH} ;; esac\n__binit_has_bin=1\n",
        );
    }
    init.push_str(&registration(&order, &plugins));
    let mut activate = Vec::new();
    let mut startup_only = true;
    for id in &order {
        let declaration = catalog
            .iter()
            .find(|item| item.plugin.id == *id)
            .map(|item| item.declaration.as_slice())
            .unwrap_or_default();
        if declaration.is_empty() {
            activate.push(quote(id));
            let plugin = &plugins[id];
            startup_only &= plugin.load == "startup"
                && plugin.when.is_empty()
                && plugin.completions.is_empty()
                && plugin.commands.is_empty();
        } else {
            init.push_str(&format!(
                "__binit_declare_line {} {}\n",
                quote(&line_key(declaration)),
                quote(id)
            ));
        }
    }
    // Startup plugins may initialize editor capabilities before prompt hooks run.
    if order.is_empty() {
        init.push_str("if [[ ${BINIT_LOGS-0} == 1 && ${BINIT_COMPLETION_MENU-1} == 1 ]]; then __binit_load_completion >/dev/null 2>&1 || :; fi\n");
    } else {
        init.push_str("if [[ ${BINIT_COMPLETION_MENU-1} == 1 ]]; then __binit_load_completion >/dev/null 2>&1 || :; fi\n");
    }
    init.push_str("if [[ ${BINIT_LOGS-0} == 1 ]]; then __binit_log_start; fi\n");
    if !activate.is_empty() {
        init.push_str(&format!(
            "__binit_activate_plugins {}{}\n",
            if startup_only { "--startup-only " } else { "" },
            activate.join(" ")
        ));
    }
    init.push_str("__binit_activate_shell\n");
    packages.insert("init.bash".into(), init.into_bytes());
    let (runtime, deferred) = lazy_runtime::split(lazy_runtime::SOURCE, !order.is_empty())?;
    let runtime = runtime + include_str!("../runtime/completion-module.bash");
    packages.insert("runtime.bash".into(), runtime.into_bytes());
    for (name, text) in deferred {
        packages.insert(name, text.into_bytes());
    }
    #[cfg(feature = "completion-menu")]
    packages.insert(
        "completion.so".into(),
        include_bytes!(concat!(env!("OUT_DIR"), "/completion.so")).to_vec(),
    );
    #[cfg(binit_dual_native)]
    packages.insert(
        "completion-5.2.so".into(),
        include_bytes!(concat!(env!("OUT_DIR"), "/completion-5.2.so")).to_vec(),
    );
    let lock = Lock {
        schema: 2,
        plugins: order.iter().map(|id| plugins[id].clone()).collect(),
        catalog,
        bin,
        files: packages
            .iter()
            .map(|(name, bytes)| (name.clone(), hash(bytes)))
            .collect(),
    };
    let lock_bytes = toml::to_string_pretty(&lock)?.into_bytes();
    let generation = hash(&lock_bytes);
    private_dir(&state.join("generations"))?;
    let destination = state.join("generations").join(&generation);
    if !destination.exists() {
        let staging =
            state
                .join("generations")
                .join(format!(".staging-{}-{}", std::process::id(), unique()));
        private_dir(&staging)?;
        publication::write_staging(&staging, packages, &lock_bytes)?;
        fs::rename(staging, &destination)?;
    }
    verify_generation(&state, &generation)?;
    Ok(generation)
}

// The caller holds the mutation lock and has verified this generation.
pub(crate) fn select_generation(state: &Path, generation: &str) -> Result<()> {
    let state = fs::canonicalize(state)?;
    match pointer(&state, "current") {
        Ok(current) if current != generation => {
            atomic_write(&state.join("previous"), current.as_bytes())?;
        }
        _ => {}
    }
    atomic_write(&state.join("current"), generation.as_bytes())?;
    Ok(())
}

pub(crate) fn valid_digest(digest: &str) -> bool {
    digest.len() == 64
        && digest
            .bytes()
            .all(|b| b.is_ascii_hexdigit() && !b.is_ascii_uppercase())
}

pub(crate) fn pointer(state: &Path, name: &str) -> Result<String> {
    let value = text(&state.join(name))?;
    if !valid_digest(&value) {
        return Err(format!("invalid {name} generation pointer").into());
    }
    Ok(value)
}

/// Full verification. A failure also drops the generation's init stamp, so `binit init` cannot keep
/// skipping checks that any other command has seen fail.
pub(crate) fn verify_generation(state: &Path, id: &str) -> Result<Lock> {
    let result = verify_generation_checks(state, id);
    if result.is_err() && valid_digest(id) {
        init_stamp::forget(state, id);
    }
    result
}

/// A generation's lock, checked against its digest but without hashing the generation's files.
/// For read-only summaries such as the bare `binit` overview; anything that sources or copies
/// plugin files verifies the whole generation.
pub(crate) fn read_lock(state: &Path, id: &str) -> Result<Lock> {
    if !valid_digest(id) {
        return Err("invalid generation".into());
    }
    let bytes = read_regular(&state.join("generations").join(id).join("lock.toml"))?;
    if hash(&bytes) != id {
        return Err("lock content does not match generation".into());
    }
    let lock: Lock = toml::from_str(std::str::from_utf8(&bytes)?)?;
    if ![1, 2].contains(&lock.schema) {
        return Err("unsupported lock schema".into());
    }
    Ok(lock)
}

pub(crate) fn verify_generation_checks(state: &Path, id: &str) -> Result<Lock> {
    if !valid_digest(id) {
        return Err("invalid generation".into());
    }
    check_private_dir(state)?;
    check_private_dir(&state.join("generations"))?;
    let root = state.join("generations").join(id);
    check_private_dir(&root).map_err(|error| format!("cannot open generation {id}: {error}"))?;
    let bytes = read_regular(&root.join("lock.toml"))?;
    if hash(&bytes) != id {
        return Err("lock content does not match generation".into());
    }
    let lock: Lock = toml::from_str(std::str::from_utf8(&bytes)?)?;
    if ![1, 2].contains(&lock.schema) {
        return Err("unsupported lock schema".into());
    }
    for origin in lock.catalog.iter().filter_map(|item| item.origin.as_ref()) {
        git::validate_origin(&origin.url, origin.ver.as_deref(), &origin.commit)?;
    }
    for item in lock.catalog.iter().filter(|item| item.asset.is_some()) {
        if remote::origin(&item.declaration)?
            != *item.asset.as_ref().ok_or("remote origin missing")?
        {
            return Err("remote origin does not match its declaration".into());
        }
    }
    for (file, expected) in &lock.files {
        if !valid_relative(file) {
            return Err("invalid locked path".into());
        }
        let mut path = root.clone();
        for component in Path::new(file).components() {
            path.push(component);
            if fs::symlink_metadata(&path)?.file_type().is_symlink() {
                return Err("symlink in generation".into());
            }
        }
        let meta = fs::symlink_metadata(&path)?;
        let program = file.strip_prefix("bin/");
        let mode = meta.permissions().mode() & 0o7777;
        let mode_ok = if program.is_some() {
            mode == 0o700
        } else {
            mode & 0o177 == 0
        };
        if meta.uid() != unsafe { libc::geteuid() } || !mode_ok {
            return Err(format!("unexpected owner or mode: {file}").into());
        }
        if snapshot_hash(&root, file, &lock)? != *expected {
            return Err(format!("content changed: {file}").into());
        }
        if let Some(name) = program {
            let owner = lock.bin.get(name).ok_or("program is not in the lock")?;
            if !valid_command_name(name) || !lock.plugins.iter().any(|plugin| plugin.id == *owner) {
                return Err(format!("invalid locked program: {name}").into());
            }
        }
    }
    let programs = lock
        .files
        .keys()
        .filter(|file| file.starts_with("bin/"))
        .count();
    if programs != lock.bin.len() {
        return Err("locked programs do not match the lock".into());
    }
    // bin/ holds exactly the locked programs and nothing else.
    match fs::symlink_metadata(root.join("bin")) {
        Ok(_) => {
            private_dir(&root.join("bin"))?;
            for entry in fs::read_dir(root.join("bin"))? {
                let name = entry?.file_name();
                let locked = name
                    .to_str()
                    .is_some_and(|name| lock.files.contains_key(&format!("bin/{name}")));
                if !locked {
                    return Err(
                        format!("unexpected file in bin: {}", name.to_string_lossy()).into(),
                    );
                }
            }
        }
        Err(error) if error.kind() == std::io::ErrorKind::NotFound && programs == 0 => {}
        Err(error) => return Err(error.into()),
    }
    Ok(lock)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_failed_write_leaves_no_partial_file() {
        let state = private_tempdir();
        // A directory in place of the target makes the final rename fail.
        fs::create_dir(state.path().join("current")).unwrap();
        assert!(atomic_write(&state.path().join("current"), b"text").is_err());
        assert_eq!(fs::read_dir(state.path()).unwrap().count(), 1);
    }
}
