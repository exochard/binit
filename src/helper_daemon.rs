//! Persistent per-shell sandboxed editor helper daemon (`binit __editor-daemon`).
//!
//! Communicates over a single length-prefixed Unix `SOCK_STREAM` socketpair (stdin/stdout).
//! Keeps an mtime-invalidated `$PATH` executable index and an in-memory + XDG disk cache for
//! manual-page options and `whatis` summaries, eliminating per-keystroke process spawns.

use crate::Result;
use crate::command_meta::{self, GitAliasCache};
use crate::process;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::collections::{HashMap, HashSet};
use std::ffi::{OsStr, OsString};
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt, PermissionsExt};
use std::os::unix::io::{FromRawFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex, mpsc};
use std::time::{Duration, Instant};

const MAX_REQUEST_BYTES: usize = 65_536;
const MAX_REPLY_BYTES: usize = 65_536;
const ENTRY_LIMIT: usize = 8_192;
const PAGE_LIMIT: usize = 2 * 1024 * 1024;
const CACHE_TTL_SECS: u64 = 7 * 24 * 3600;

const CHANNEL_HIGHLIGHT: u8 = 0;
const CHANNEL_SUGGESTION: u8 = 1;
const CHANNEL_OPTIONS: u8 = 2;
const CHANNEL_RPC: u8 = 3;
const CHANNEL_CANCEL: u8 = 0xff;

#[derive(Clone, Copy, PartialEq, Eq)]
struct DirStamp {
    dev: u64,
    ino: u64,
    mtime: i64,
    mtime_nsec: i64,
    ctime: i64,
    ctime_nsec: i64,
}

impl DirStamp {
    fn from_meta(meta: &fs::Metadata) -> Self {
        Self {
            dev: meta.dev(),
            ino: meta.ino(),
            mtime: meta.mtime(),
            mtime_nsec: meta.mtime_nsec(),
            ctime: meta.ctime(),
            ctime_nsec: meta.ctime_nsec(),
        }
    }
}

struct CachedDir {
    stamp: DirStamp,
    /// Sorted list of executable entry names in this PATH directory.
    sorted: Vec<Vec<u8>>,
    /// Fast exact membership set.
    exact: HashSet<Vec<u8>>,
}

/// Mtime-invalidated cache of `$PATH` directories so highlight and path-suggestion lookups never
/// re-scan thousands of directory entries on every keystroke.
pub(crate) struct PathCache {
    dirs: HashMap<PathBuf, CachedDir>,
}

impl PathCache {
    pub(crate) fn new() -> Self {
        Self {
            dirs: HashMap::new(),
        }
    }

    fn refresh(&mut self, dir: &Path) -> Option<&CachedDir> {
        let meta = fs::metadata(dir).ok()?;
        if !meta.is_dir() {
            self.dirs.remove(dir);
            return None;
        }
        let stamp = DirStamp::from_meta(&meta);
        let up_to_date = self.dirs.get(dir).is_some_and(|c| c.stamp == stamp);
        if !up_to_date {
            let Ok(entries) = fs::read_dir(dir) else {
                self.dirs.remove(dir);
                return None;
            };
            let mut sorted = Vec::new();
            let mut exact = HashSet::new();
            for entry in entries.take(ENTRY_LIMIT).flatten() {
                let name = entry.file_name();
                let full = dir.join(&name);
                if process::accessible_executable(&full) {
                    let bytes = name.as_bytes().to_vec();
                    if exact.insert(bytes.clone()) {
                        sorted.push(bytes);
                    }
                }
            }
            sorted.sort();
            self.dirs.insert(
                dir.to_path_buf(),
                CachedDir {
                    stamp,
                    sorted,
                    exact,
                },
            );
        }
        self.dirs.get(dir)
    }

    pub(crate) fn has_exact(&mut self, path_env: &[u8], cwd: &Path, name: &[u8]) -> bool {
        for part in path_env.split(|&b| b == b':') {
            if part.is_empty() {
                if process::accessible_executable(&cwd.join(OsStr::from_bytes(name))) {
                    return true;
                }
                continue;
            }
            let dir = if part.starts_with(b"/") {
                Path::new(OsStr::from_bytes(part)).to_path_buf()
            } else {
                cwd.join(OsStr::from_bytes(part))
            };
            if let Some(cached) = self.refresh(&dir)
                && cached.exact.contains(name)
            {
                return true;
            }
        }
        false
    }

    pub(crate) fn has_prefix(&mut self, path_env: &[u8], cwd: &Path, prefix: &[u8]) -> bool {
        if prefix.is_empty() {
            return false;
        }
        for part in path_env.split(|&b| b == b':') {
            if part.is_empty() {
                if begins_a_name_in(cwd, prefix) {
                    return true;
                }
                continue;
            }
            let dir = if part.starts_with(b"/") {
                Path::new(OsStr::from_bytes(part)).to_path_buf()
            } else {
                cwd.join(OsStr::from_bytes(part))
            };
            if let Some(cached) = self.refresh(&dir) {
                let idx = cached.sorted.partition_point(|e| e.as_slice() < prefix);
                if cached
                    .sorted
                    .get(idx)
                    .is_some_and(|e| e.starts_with(prefix))
                {
                    return true;
                }
            }
        }
        false
    }

    pub(crate) fn suggest_command(&mut self, path_env: &[u8], prefix: &[u8]) -> Option<Vec<u8>> {
        if prefix.is_empty() {
            return None;
        }
        let mut best: Option<Vec<u8>> = None;
        for part in path_env.split(|&b| b == b':') {
            // Never search empty or relative PATH entries while typing.
            if part.is_empty() || !part.starts_with(b"/") {
                continue;
            }
            let dir = Path::new(OsStr::from_bytes(part)).to_path_buf();
            let Some(cached) = self.refresh(&dir) else {
                continue;
            };
            if cached.exact.contains(prefix) {
                return None;
            }
            let idx = cached.sorted.partition_point(|e| e.as_slice() < prefix);
            for entry in &cached.sorted[idx..] {
                if !entry.starts_with(prefix) {
                    break;
                }
                let better = match &best {
                    None => true,
                    Some(current) => {
                        (entry.len(), entry.as_slice()) < (current.len(), current.as_slice())
                    }
                };
                if better {
                    best = Some(entry.clone());
                }
            }
        }
        best
    }
}

fn resolve_target(name: &[u8], cwd: &Path, home: &Path) -> Option<PathBuf> {
    if let Some(rest) = name.strip_prefix(b"~/") {
        if !home.is_absolute() {
            return None;
        }
        Some(home.join(OsStr::from_bytes(rest)))
    } else if name.starts_with(b"/") {
        Some(PathBuf::from(OsStr::from_bytes(name)))
    } else {
        Some(cwd.join(OsStr::from_bytes(name)))
    }
}

fn begins_a_name_in(directory: &Path, prefix: &[u8]) -> bool {
    if prefix.is_empty() {
        return false;
    }
    let Ok(entries) = fs::read_dir(directory) else {
        return false;
    };
    entries
        .take(ENTRY_LIMIT)
        .flatten()
        .any(|entry| entry.file_name().as_bytes().starts_with(prefix))
}

fn begins_a_name_rel(target: &Path) -> bool {
    let bytes = target.as_os_str().as_bytes();
    let (directory, prefix) = match bytes.iter().rposition(|&b| b == b'/') {
        Some(0) => (Path::new("/"), &bytes[1..]),
        Some(at) => (Path::new(OsStr::from_bytes(&bytes[..at])), &bytes[at + 1..]),
        None => (Path::new("."), bytes),
    };
    begins_a_name_in(directory, prefix)
}

pub(crate) fn resolve_highlight(
    cache: &mut PathCache,
    git_aliases: &mut GitAliasCache,
    cwd: &Path,
    frame: &[u8],
) -> Vec<u8> {
    if frame.last() != Some(&0) {
        return Vec::new();
    }
    let mut fields = frame[..frame.len() - 1].split(|&b| b == 0);
    let (Some(search), Some(path_env), Some(home_bytes)) =
        (fields.next(), fields.next(), fields.next())
    else {
        return Vec::new();
    };
    let home = Path::new(OsStr::from_bytes(home_bytes));
    let mut results = Vec::new();
    for item in fields {
        let Some((&kind, name)) = item.split_first() else {
            return Vec::new();
        };
        if results.len() == process::HIGHLIGHT_TOKEN_LIMIT || name.is_empty() {
            return Vec::new();
        }
        if kind == b's' {
            let found = if let Some(sep) = name.iter().position(|&b| b == 0x1f) {
                let cmd = std::str::from_utf8(&name[..sep]).ok();
                let sub = std::str::from_utf8(&name[sep + 1..]).ok();
                match (cmd, sub) {
                    (Some(c), Some(s)) if search == b"1" => command_meta::has_dynamic_subcommand(
                        cache,
                        git_aliases,
                        path_env,
                        cwd,
                        home,
                        c,
                        s,
                    ),
                    _ => false,
                }
            } else {
                false
            };
            results.push(if found { b's' } else { b'n' });
            continue;
        }
        let has_slash = name.contains(&b'/');
        let target = if has_slash || !matches!(kind, b'c' | b'b') {
            match resolve_target(name, cwd, home) {
                Some(path) => Some(path),
                None => {
                    results.push(b'?');
                    continue;
                }
            }
        } else {
            None
        };
        let result = match kind {
            b'c' => {
                if has_slash {
                    if target
                        .as_deref()
                        .is_some_and(process::accessible_executable)
                    {
                        b'e'
                    } else {
                        b'm'
                    }
                } else if search == b"1" && cache.has_exact(path_env, cwd, name) {
                    b'e'
                } else {
                    b'm'
                }
            }
            b'b' => {
                if has_slash {
                    let t = target.as_deref().unwrap();
                    if process::accessible_executable(t) {
                        b'e'
                    } else if begins_a_name_rel(t) {
                        b'r'
                    } else {
                        b'm'
                    }
                } else if search == b"1" && cache.has_exact(path_env, cwd, name) {
                    b'e'
                } else if search == b"1" && cache.has_prefix(path_env, cwd, name) {
                    b'r'
                } else {
                    b'm'
                }
            }
            b'p' | b'a' => process::existence(target.as_deref().unwrap()),
            b'o' => {
                let t = target.as_deref().unwrap();
                match process::existence(t) {
                    b'n' if t
                        .parent()
                        .is_none_or(|parent| parent.as_os_str().is_empty() || parent.is_dir()) =>
                    {
                        b'w'
                    }
                    other => other,
                }
            }
            b'q' => {
                let t = target.as_deref().unwrap();
                match process::existence(t) {
                    b'n' if begins_a_name_rel(t) => b'r',
                    other => other,
                }
            }
            _ => return Vec::new(),
        };
        results.push(result);
    }
    results
}

pub(crate) fn suggest_path(cache: &mut PathCache, cwd: &Path, frame: &[u8]) -> Vec<u8> {
    if frame.last() != Some(&0) {
        return Vec::new();
    }
    let mut fields = frame[..frame.len() - 1].split(|&b| b == 0);
    let (Some(tag), Some(path_env), Some(home_bytes), Some(item)) =
        (fields.next(), fields.next(), fields.next(), fields.next())
    else {
        return Vec::new();
    };
    if tag != b"S" {
        return Vec::new();
    }
    let Some((&kind, word)) = item.split_first() else {
        return Vec::new();
    };
    let command = kind == b'x';
    let dirs_only = kind == b'd';
    let home = Path::new(OsStr::from_bytes(home_bytes));
    let Some(typed) = process::unescape_word(word) else {
        return Vec::new();
    };
    let (prefix_len, name, is_dir) = if command && !typed.contains(&b'/') {
        let Some(found) = cache.suggest_command(path_env, &typed) else {
            return Vec::new();
        };
        (typed.len(), found, false)
    } else {
        let split = typed.iter().rposition(|&b| b == b'/');
        let (folder, base) = match split {
            Some(at) => (&typed[..=at], &typed[at + 1..]),
            None => (&b""[..], &typed[..]),
        };
        let directory = if folder.is_empty() {
            cwd.to_path_buf()
        } else if let Some(rest) = folder.strip_prefix(b"~/") {
            if !home.is_absolute() {
                return Vec::new();
            }
            home.join(OsStr::from_bytes(rest))
        } else if folder.starts_with(b"/") {
            PathBuf::from(OsStr::from_bytes(folder))
        } else {
            cwd.join(OsStr::from_bytes(folder))
        };
        let Ok(entries) = fs::read_dir(&directory) else {
            return Vec::new();
        };
        let mut best: Option<(Vec<u8>, bool)> = None;
        for entry in entries.take(ENTRY_LIMIT).flatten() {
            let fname = entry.file_name();
            let bytes = fname.as_bytes();
            if !bytes.starts_with(base) || (bytes.starts_with(b".") && !base.starts_with(b".")) {
                continue;
            }
            let is_dir = fs::metadata(entry.path()).is_ok_and(|m| m.is_dir());
            if dirs_only && !is_dir {
                continue;
            }
            if bytes.len() == base.len() && !is_dir {
                return Vec::new();
            }
            let better = match &best {
                None => true,
                Some((cur, _)) => (bytes.len(), bytes) < (cur.len(), cur.as_slice()),
            };
            if better {
                best = Some((bytes.to_vec(), is_dir));
            }
        }
        let Some((found, is_dir)) = best else {
            return Vec::new();
        };
        (base.len(), found, is_dir)
    };
    let mut suffix = Vec::new();
    for &byte in &name[prefix_len..] {
        if byte < b' ' || byte == 0x7f {
            return Vec::new();
        }
        if process::SHELL_SPECIAL.contains(&byte) {
            suffix.push(b'\\');
        }
        suffix.push(byte);
    }
    if is_dir {
        suffix.push(b'/');
    }
    if suffix.is_empty() || suffix.len() > 1024 {
        Vec::new()
    } else {
        suffix
    }
}

struct ManualCache {
    memory: HashMap<String, Vec<u8>>,
}

impl ManualCache {
    fn new() -> Self {
        Self {
            memory: HashMap::new(),
        }
    }

    fn cache_dir(home: &Path) -> Option<PathBuf> {
        if let Some(xdg) = std::env::var_os("XDG_CACHE_HOME") {
            let p = PathBuf::from(xdg);
            if p.is_absolute() {
                return Some(p.join("binit").join("man-v1"));
            }
        }
        if home.is_absolute() {
            return Some(home.join(".cache").join("binit").join("man-v1"));
        }
        None
    }

    fn tool_stamp(tool: &str, abs_path: &OsStr) -> String {
        for part in abs_path.as_bytes().split(|&b| b == b':') {
            if part.is_empty() {
                continue;
            }
            let candidate = Path::new(OsStr::from_bytes(part)).join(tool);
            if let Ok(meta) = fs::metadata(&candidate)
                && process::accessible_executable(&candidate)
            {
                return format!(
                    "{}:{}:{}:{}:{}",
                    candidate.display(),
                    meta.dev(),
                    meta.ino(),
                    meta.size(),
                    meta.mtime()
                );
            }
        }
        String::new()
    }

    fn key_hash(kind: &str, abs_path: &OsStr, tool_stamp: &str, names: &[&[u8]]) -> String {
        let mut hasher = Sha256::new();
        hasher.update(kind.as_bytes());
        hasher.update([0]);
        hasher.update(abs_path.as_bytes());
        hasher.update([0]);
        hasher.update(tool_stamp.as_bytes());
        for name in names {
            hasher.update([0]);
            hasher.update(name);
        }
        hasher
            .finalize()
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect()
    }

    fn read_disk(home: &Path, key: &str) -> Option<Vec<u8>> {
        let path = Self::cache_dir(home)?.join(key);
        let meta = fs::symlink_metadata(&path).ok()?;
        if !meta.is_file() || meta.len() > MAX_REPLY_BYTES as u64 {
            return None;
        }
        if let Ok(modified) = meta.modified()
            && let Ok(age) = modified.elapsed()
            && age > Duration::from_secs(CACHE_TTL_SECS)
        {
            let _ = fs::remove_file(&path);
            return None;
        }
        fs::read(&path).ok()
    }

    fn write_disk(home: &Path, key: &str, data: &[u8]) {
        let Some(dir) = Self::cache_dir(home) else {
            return;
        };
        if let Some(parent) = dir.parent() {
            let _ = fs::create_dir_all(parent);
        }
        if fs::create_dir_all(&dir).is_err() {
            return;
        }
        let _ = fs::set_permissions(&dir, fs::Permissions::from_mode(0o700));
        let tmp = dir.join(format!(".tmp-{}-{}", std::process::id(), key));
        if fs::write(&tmp, data).is_ok() {
            let _ = fs::set_permissions(&tmp, fs::Permissions::from_mode(0o600));
            let _ = fs::rename(&tmp, dir.join(key));
        } else {
            let _ = fs::remove_file(&tmp);
        }
    }

    fn lookup_options(
        &mut self,
        pages: &[&[u8]],
        path_env: &[u8],
        home: &Path,
        allow_help_fallback: bool,
    ) -> Vec<u8> {
        let abs_path = process::absolute_path(path_env);
        let stamp = Self::tool_stamp("man", &abs_path);
        let key = Self::key_hash("O", &abs_path, &stamp, pages);
        let mut out = if let Some(cached) = self.memory.get(&key) {
            cached.clone()
        } else if let Some(disk) = Self::read_disk(home, &key) {
            if self.memory.len() >= 512 {
                self.memory.clear();
            }
            self.memory.insert(key.clone(), disk.clone());
            disk
        } else {
            let mut fresh = b"O\n".to_vec();
            let mut completed = true;
            for &name in pages {
                if !process::manual_name(name) {
                    continue;
                }
                let mut cmd = Command::new("man");
                cmd.args(["-P", "cat", "--"])
                    .arg(OsStr::from_bytes(name))
                    .env_clear()
                    .env("PATH", &abs_path)
                    .env("HOME", home)
                    .env("MANWIDTH", "200")
                    .env("LC_ALL", "C.UTF-8")
                    .stdin(Stdio::null());
                let started = Instant::now();
                match process::capture_prompt_output(
                    cmd,
                    started + process::MANUAL_TIMEOUT,
                    PAGE_LIMIT,
                    true,
                ) {
                    Ok(Some(stdout)) => {
                        let mut listed = Vec::new();
                        for (opt, desc) in
                            process::parse_manual_options(&String::from_utf8_lossy(&stdout))
                        {
                            if listed.len() + opt.len() + desc.len() + 2
                                > process::OPTION_LIST_LIMIT
                            {
                                break;
                            }
                            listed.extend_from_slice(opt.as_bytes());
                            listed.push(b'\t');
                            listed.extend_from_slice(desc.as_bytes());
                            listed.push(b'\n');
                        }
                        if !listed.is_empty() {
                            fresh.extend_from_slice(&listed);
                            break;
                        }
                    }
                    Ok(None) => {
                        if started.elapsed() >= process::MANUAL_TIMEOUT {
                            completed = false;
                            break;
                        }
                    }
                    Err(_) => {
                        completed = false;
                        break;
                    }
                }
            }
            if !completed {
                return Vec::new();
            }
            if self.memory.len() >= 512 {
                self.memory.clear();
            }
            self.memory.insert(key.clone(), fresh.clone());
            Self::write_disk(home, &key, &fresh);
            fresh
        };
        if allow_help_fallback && out.len() <= 2 {
            out = self.lookup_help_fallback(pages, &abs_path, home, out);
        }
        out
    }

    fn lookup_help_fallback(
        &mut self,
        pages: &[&[u8]],
        abs_path: &OsStr,
        home: &Path,
        fallback: Vec<u8>,
    ) -> Vec<u8> {
        let Some(&base_bytes) = pages.last() else {
            return fallback;
        };
        let Ok(base) = std::str::from_utf8(base_bytes) else {
            return fallback;
        };
        let Some((binary, bin_stamp)) = command_meta::resolve_command_stamp(abs_path, base) else {
            return fallback;
        };
        let key = Self::key_hash("H", abs_path, &bin_stamp, pages);
        if let Some(cached) = self.memory.get(&key) {
            return cached.clone();
        }
        if let Some(disk) = Self::read_disk(home, &key) {
            if self.memory.len() >= 512 {
                self.memory.clear();
            }
            self.memory.insert(key, disk.clone());
            return disk;
        }
        let sub = pages.first().and_then(|first| {
            let text = std::str::from_utf8(first).ok()?;
            let prefix = format!("{base}-");
            text.strip_prefix(&prefix)
        });
        let parsed = sub
            .and_then(|s| command_meta::capture_help_options(&binary, Some(s), abs_path, home))
            .or_else(|| command_meta::capture_help_options(&binary, None, abs_path, home));
        let mut out = b"O\n".to_vec();
        if let Some(options) = parsed {
            for (opt, desc) in options {
                if out.len() + opt.len() + desc.len() + 2 > process::OPTION_LIST_LIMIT {
                    break;
                }
                out.extend_from_slice(opt.as_bytes());
                out.push(b'\t');
                out.extend_from_slice(desc.as_bytes());
                out.push(b'\n');
            }
        }
        if self.memory.len() >= 512 {
            self.memory.clear();
        }
        self.memory.insert(key.clone(), out.clone());
        Self::write_disk(home, &key, &out);
        out
    }

    fn lookup_summaries(&mut self, names: &[&[u8]], path_env: &[u8], home: &Path) -> Vec<u8> {
        let valid: Vec<&[u8]> = names
            .iter()
            .copied()
            .filter(|n| process::manual_name(n))
            .take(1024)
            .collect();
        let mut out = b"W\n".to_vec();
        if valid.is_empty() {
            return out;
        }
        let abs_path = process::absolute_path(path_env);
        let stamp = Self::tool_stamp("whatis", &abs_path);
        let key = Self::key_hash("W", &abs_path, &stamp, &valid);
        if let Some(cached) = self.memory.get(&key) {
            return cached.clone();
        }
        if let Some(disk) = Self::read_disk(home, &key) {
            if self.memory.len() >= 512 {
                self.memory.clear();
            }
            self.memory.insert(key, disk.clone());
            return disk;
        }
        let os_names: Vec<&OsStr> = valid.iter().map(|n| OsStr::from_bytes(n)).collect();
        let mut cmd = Command::new("whatis");
        cmd.args(["-l", "--"])
            .args(&os_names)
            .env_clear()
            .env("PATH", &abs_path)
            .env("HOME", home)
            .env("LC_ALL", "C.UTF-8")
            .stdin(Stdio::null());
        let started = Instant::now();
        let Ok(Some(stdout)) = process::capture_prompt_output(
            cmd,
            started + process::MANUAL_TIMEOUT,
            PAGE_LIMIT,
            false,
        ) else {
            return Vec::new();
        };
        let mut seen = HashSet::new();
        for (name, summary) in process::parse_summaries(&String::from_utf8_lossy(&stdout)) {
            if out.len() + name.len() + summary.len() + 2 > process::OPTION_LIST_LIMIT {
                break;
            }
            if seen.insert(name) {
                out.extend_from_slice(name.as_bytes());
                out.push(b'\t');
                out.extend_from_slice(summary.as_bytes());
                out.push(b'\n');
            }
        }
        if self.memory.len() >= 512 {
            self.memory.clear();
        }
        self.memory.insert(key.clone(), out.clone());
        Self::write_disk(home, &key, &out);
        out
    }
}

struct OptionsJob {
    req_id: u32,
    channel: u8,
    payload: Vec<u8>,
}

fn write_reply(
    writer: &Mutex<UnixStream>,
    req_id: u32,
    channel: u8,
    status: u8,
    payload: &[u8],
) -> io::Result<()> {
    let payload = if payload.len() > MAX_REPLY_BYTES {
        &payload[..MAX_REPLY_BYTES]
    } else {
        payload
    };
    let mut header = [0u8; 10];
    header[0..4].copy_from_slice(&(payload.len() as u32).to_le_bytes());
    header[4..8].copy_from_slice(&req_id.to_le_bytes());
    header[8] = channel;
    header[9] = status;
    let mut stream = writer.lock().unwrap();
    stream.write_all(&header)?;
    if !payload.is_empty() {
        stream.write_all(payload)?;
    }
    stream.flush()
}

fn read_exact_or_eof(stream: &mut UnixStream, buf: &mut [u8]) -> io::Result<bool> {
    let mut read = 0;
    while read < buf.len() {
        match stream.read(&mut buf[read..]) {
            Ok(0) => return Ok(false),
            Ok(n) => read += n,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        }
    }
    Ok(true)
}

const HISTORY_FILE_LIMIT: u64 = 4 * 1024 * 1024;
const HISTORY_KEEP_ENTRIES: usize = 4096;
const HISTORY_COMPACT_THRESHOLD: usize = 8192;

#[derive(Serialize, Deserialize)]
struct HistoryRecord {
    t: i64,
    s: i32,
    d: i64,
    c: String,
    x: String,
}

fn history_state_path(state_home: &Path, home: &Path) -> Option<PathBuf> {
    if state_home.is_absolute() {
        return Some(state_home.join("binit/history-context.jsonl"));
    }
    if home.is_absolute() {
        return Some(home.join(".local/state/binit/history-context.jsonl"));
    }
    None
}

fn clean_tsv_field(text: &str) -> String {
    text.chars()
        .map(|c| {
            if c == '\t' || c == '\n' || c == '\r' || c.is_control() {
                ' '
            } else {
                c
            }
        })
        .collect()
}

fn record_history_context(fields: &[&[u8]]) -> Vec<u8> {
    // fields: [state_home, home, cwd, status, duration_ms, ts, cmd]
    if fields.len() < 7 {
        return Vec::new();
    }
    let state_home = Path::new(OsStr::from_bytes(fields[0]));
    let home = Path::new(OsStr::from_bytes(fields[1]));
    let Some(path) = history_state_path(state_home, home) else {
        return Vec::new();
    };
    let (Ok(cwd), Ok(status_s), Ok(dur_s), Ok(ts_s), Ok(cmd)) = (
        std::str::from_utf8(fields[2]),
        std::str::from_utf8(fields[3]),
        std::str::from_utf8(fields[4]),
        std::str::from_utf8(fields[5]),
        std::str::from_utf8(fields[6]),
    ) else {
        return Vec::new();
    };
    let (Ok(status), Ok(duration), Ok(ts)) = (
        status_s.parse::<i32>(),
        dur_s.parse::<i64>(),
        ts_s.parse::<i64>(),
    ) else {
        return Vec::new();
    };
    if cmd.is_empty() || cmd.len() > 4096 || cwd.len() > 4096 {
        return Vec::new();
    }
    if let Some(parent) = path.parent() {
        if fs::create_dir_all(parent).is_err() {
            return Vec::new();
        }
        let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
    }
    let record = HistoryRecord {
        t: ts,
        s: status,
        d: duration,
        c: cwd.to_string(),
        x: cmd.to_string(),
    };
    let Ok(mut line) = serde_json::to_string(&record) else {
        return Vec::new();
    };
    line.push('\n');
    let Ok(mut file) = OpenOptions::new()
        .create(true)
        .append(true)
        .mode(0o600)
        .open(&path)
    else {
        return Vec::new();
    };
    if file.write_all(line.as_bytes()).is_err() {
        return Vec::new();
    }
    if let Ok(meta) = file.metadata()
        && meta.len() > 1024 * 1024
        && let Ok(raw) = fs::read_to_string(&path)
    {
        let lines: Vec<&str> = raw.lines().collect();
        if lines.len() > HISTORY_COMPACT_THRESHOLD {
            let tail = &lines[lines.len() - HISTORY_KEEP_ENTRIES..];
            let tmp = path.with_extension(format!("jsonl.tmp.{}", std::process::id()));
            let mut body = tail.join("\n");
            body.push('\n');
            if fs::write(&tmp, body).is_ok() {
                let _ = fs::set_permissions(&tmp, fs::Permissions::from_mode(0o600));
                let _ = fs::rename(&tmp, &path);
            } else {
                let _ = fs::remove_file(&tmp);
            }
        }
    }
    b"ok".to_vec()
}

fn load_history_context(fields: &[&[u8]]) -> Vec<u8> {
    // fields: [state_home, home, limit]
    if fields.len() < 3 {
        return Vec::new();
    }
    let state_home = Path::new(OsStr::from_bytes(fields[0]));
    let home = Path::new(OsStr::from_bytes(fields[1]));
    let limit = std::str::from_utf8(fields[2])
        .ok()
        .and_then(|s| s.parse::<usize>().ok())
        .unwrap_or(256)
        .min(1024);
    let Some(path) = history_state_path(state_home, home) else {
        return b"\n".to_vec();
    };
    let Ok(file) = fs::File::open(&path) else {
        return b"\n".to_vec();
    };
    let mut buf = Vec::new();
    if file.take(HISTORY_FILE_LIMIT).read_to_end(&mut buf).is_err() {
        return b"\n".to_vec();
    }
    let text = String::from_utf8_lossy(&buf);
    let mut out = Vec::new();
    let mut count = 0usize;
    for raw in text.lines().rev() {
        if count >= limit {
            break;
        }
        let Ok(rec) = serde_json::from_str::<HistoryRecord>(raw) else {
            continue;
        };
        if rec.x.is_empty() || rec.x.len() > 4096 || rec.c.len() > 4096 {
            continue;
        }
        let entry = format!(
            "{}\t{}\t{}\t{}\t{}\n",
            rec.t,
            rec.s,
            rec.d,
            clean_tsv_field(&rec.c),
            clean_tsv_field(&rec.x)
        );
        if out.len() + entry.len() > MAX_REPLY_BYTES {
            break;
        }
        out.extend_from_slice(entry.as_bytes());
        count += 1;
    }
    if out.is_empty() {
        out.push(b'\n');
    }
    out
}

pub(crate) fn handle_rpc(payload: &[u8]) -> Vec<u8> {
    if payload == b"ping" {
        return format!("pong:{}", std::process::id()).into_bytes();
    }
    let trimmed = payload.strip_suffix(&[0]).unwrap_or(payload);
    let parts: Vec<&[u8]> = trimmed.split(|&b| b == 0).collect();
    match parts.first().copied() {
        Some(b"hrec") => record_history_context(&parts[1..]),
        Some(b"hload") => load_history_context(&parts[1..]),
        _ => Vec::new(),
    }
}

fn handle_options_payload(cache: &mut ManualCache, payload: &[u8]) -> Vec<u8> {
    if payload.last() != Some(&0) {
        return Vec::new();
    }
    let mut fields = payload[..payload.len() - 1].split(|&b| b == 0);
    let (Some(tag), Some(path_env), Some(home_bytes)) =
        (fields.next(), fields.next(), fields.next())
    else {
        return Vec::new();
    };
    let home = Path::new(OsStr::from_bytes(home_bytes));
    let rest: Vec<&[u8]> = fields.collect();
    if tag == b"O" {
        cache.lookup_options(&rest, path_env, home, false)
    } else if tag == b"H" {
        cache.lookup_options(&rest, path_env, home, true)
    } else if tag == b"W" {
        cache.lookup_summaries(&rest, path_env, home)
    } else {
        Vec::new()
    }
}

pub(super) fn run() -> Result<()> {
    // Enforce no-network seccomp sandbox for the daemon and all its children.
    process::apply_network_sandbox()?;
    let fd = unsafe { libc::fcntl(libc::STDIN_FILENO, libc::F_DUPFD_CLOEXEC, 3) };
    if fd < 0 {
        return Err(io::Error::last_os_error().into());
    }
    let mut reader = UnixStream::from(unsafe { OwnedFd::from_raw_fd(fd) });
    let writer = Arc::new(Mutex::new(reader.try_clone()?));

    // Offload slow man/whatis lookups onto a dedicated thread so highlight & path suggestions
    // on the main loop stay sub-millisecond even during a cold manpage render.
    let (opt_tx, opt_rx) = mpsc::channel::<OptionsJob>();
    let opt_cancelled = Arc::new(std::sync::atomic::AtomicU32::new(0));
    let opt_cancelled_worker = Arc::clone(&opt_cancelled);
    let opt_writer = Arc::clone(&writer);
    let opt_thread = std::thread::spawn(move || {
        let mut cache = ManualCache::new();
        while let Ok(job) = opt_rx.recv() {
            if opt_cancelled_worker.load(std::sync::atomic::Ordering::Relaxed) == job.req_id {
                continue;
            }
            let reply = handle_options_payload(&mut cache, &job.payload);
            if opt_cancelled_worker.load(std::sync::atomic::Ordering::Relaxed) == job.req_id {
                continue;
            }
            let status = if reply.is_empty() { 1 } else { 0 };
            if write_reply(&opt_writer, job.req_id, job.channel, status, &reply).is_err() {
                break;
            }
        }
    });

    let mut path_cache = PathCache::new();
    let mut git_aliases = GitAliasCache::new();
    let mut len_buf = [0u8; 4];
    while read_exact_or_eof(&mut reader, &mut len_buf)? {
        let body_len = u32::from_le_bytes(len_buf) as usize;
        if !(7..=MAX_REQUEST_BYTES).contains(&body_len) {
            break;
        }
        let mut body = vec![0u8; body_len];
        if !read_exact_or_eof(&mut reader, &mut body)? {
            break;
        }
        let req_id = u32::from_le_bytes([body[0], body[1], body[2], body[3]]);
        let channel = body[4];
        let cwd_len = u16::from_le_bytes([body[5], body[6]]) as usize;
        if 7 + cwd_len > body.len() {
            break;
        }
        let cwd_bytes = &body[7..7 + cwd_len];
        let payload = &body[7 + cwd_len..];
        let cwd = if cwd_bytes.is_empty() {
            PathBuf::from(".")
        } else {
            PathBuf::from(OsString::from_vec(cwd_bytes.to_vec()))
        };

        match channel {
            CHANNEL_HIGHLIGHT => {
                let reply = resolve_highlight(&mut path_cache, &mut git_aliases, &cwd, payload);
                let status = if reply.is_empty() { 1 } else { 0 };
                if write_reply(&writer, req_id, channel, status, &reply).is_err() {
                    break;
                }
            }
            CHANNEL_SUGGESTION => {
                let reply = suggest_path(&mut path_cache, &cwd, payload);
                if write_reply(&writer, req_id, channel, 0, &reply).is_err() {
                    break;
                }
            }
            CHANNEL_OPTIONS => {
                let _ = opt_tx.send(OptionsJob {
                    req_id,
                    channel,
                    payload: payload.to_vec(),
                });
            }
            CHANNEL_RPC => {
                let reply = handle_rpc(payload);
                let status = if reply.is_empty() { 1 } else { 0 };
                if write_reply(&writer, req_id, channel, status, &reply).is_err() {
                    break;
                }
            }
            CHANNEL_CANCEL => {
                opt_cancelled.store(req_id, std::sync::atomic::Ordering::Relaxed);
            }
            _ => {
                let _ = write_reply(&writer, req_id, channel, 1, &[]);
            }
        }
    }
    drop(opt_tx);
    let _ = opt_thread.join();
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn path_cache_finds_and_invalidates_executables() {
        let dir = crate::private_tempdir();
        let bin = dir.path().join("mytool");
        fs::write(&bin, "#!/bin/sh\n").unwrap();
        fs::set_permissions(&bin, fs::Permissions::from_mode(0o755)).unwrap();
        let path_bytes = dir.path().as_os_str().as_bytes();
        let mut cache = PathCache::new();
        assert!(cache.has_exact(path_bytes, dir.path(), b"mytool"));
        assert!(!cache.has_exact(path_bytes, dir.path(), b"other"));
        assert!(cache.has_prefix(path_bytes, dir.path(), b"myt"));
        assert_eq!(
            cache.suggest_command(path_bytes, b"myt"),
            Some(b"mytool".to_vec())
        );
        // Exact match returns None for command suggestion.
        assert_eq!(cache.suggest_command(path_bytes, b"mytool"), None);
    }

    #[test]
    fn resolve_highlight_respects_explicit_cwd() {
        let dir = crate::private_tempdir();
        fs::write(dir.path().join("present.txt"), "ok").unwrap();
        let mut frame = Vec::new();
        for part in [
            &b"1"[..],
            b"/usr/bin",
            dir.path().as_os_str().as_bytes(),
            b"ppresent.txt",
            b"pmissing.txt",
        ] {
            frame.extend_from_slice(part);
            frame.push(0);
        }
        let mut cache = PathCache::new();
        let mut aliases = GitAliasCache::new();
        let res = resolve_highlight(&mut cache, &mut aliases, dir.path(), &frame);
        assert_eq!(res, b"pn");
    }

    #[test]
    fn resolve_highlight_discovers_git_aliases_and_path_subcommands() {
        let dir = crate::private_tempdir();
        fs::write(
            dir.path().join(".gitconfig"),
            "[alias]\n  lg = log --oneline\n",
        )
        .unwrap();
        let ext = dir.path().join("cargo-nextest");
        fs::write(&ext, "#!/bin/sh\n").unwrap();
        fs::set_permissions(&ext, fs::Permissions::from_mode(0o755)).unwrap();
        let mut frame = Vec::new();
        for part in [
            &b"1"[..],
            dir.path().as_os_str().as_bytes(),
            dir.path().as_os_str().as_bytes(),
            b"sgit\x1flg",
            b"scargo\x1fnextest",
            b"sgit\x1fnotanalias",
        ] {
            frame.extend_from_slice(part);
            frame.push(0);
        }
        let mut cache = PathCache::new();
        let mut aliases = GitAliasCache::new();
        let res = resolve_highlight(&mut cache, &mut aliases, dir.path(), &frame);
        assert_eq!(res, b"ssn");
    }

    #[test]
    fn suggest_path_supports_directory_only_mode() {
        let dir = crate::private_tempdir();
        fs::write(dir.path().join("alpha"), "file").unwrap();
        fs::create_dir(dir.path().join("alphadir")).unwrap();
        let mut frame = Vec::new();
        for part in [
            &b"S"[..],
            b"/usr/bin",
            dir.path().as_os_str().as_bytes(),
            b"dalph",
        ] {
            frame.extend_from_slice(part);
            frame.push(0);
        }
        let mut cache = PathCache::new();
        assert_eq!(suggest_path(&mut cache, dir.path(), &frame), b"adir/");
    }

    #[test]
    fn rpc_records_and_loads_persistent_history_context() {
        let dir = crate::private_tempdir();
        let home = dir.path().as_os_str().as_bytes();
        let mut rec = Vec::new();
        for part in [
            &b"hrec"[..],
            b"",
            home,
            b"/work/repo",
            b"0",
            b"42",
            b"1700000001",
            b"cargo test",
        ] {
            rec.extend_from_slice(part);
            rec.push(0);
        }
        assert_eq!(handle_rpc(&rec), b"ok");
        let mut load = Vec::new();
        for part in [&b"hload"[..], b"", home, b"16"] {
            load.extend_from_slice(part);
            load.push(0);
        }
        let reply = String::from_utf8(handle_rpc(&load)).unwrap();
        assert_eq!(reply, "1700000001\t0\t42\t/work/repo\tcargo test\n");
    }
}
