//! Persistent per-shell sandboxed editor helper daemon (`binit __editor-daemon`).
//!
//! Communicates over a single length-prefixed Unix `SOCK_STREAM` socketpair (stdin/stdout).
//! Keeps an mtime-invalidated index of the names in `$PATH` directories and an in-memory + XDG disk cache for
//! manual-page options and `whatis` summaries, eliminating per-keystroke process spawns.

use crate::Result;
use crate::command_meta::{self, GitAliasCache};
use crate::process;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::collections::{HashMap, HashSet};
use std::ffi::{OsStr, OsString};
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Seek, Write};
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
const CHANNEL_GIT_STATUS: u8 = 4;
const CHANNEL_CANCEL: u8 = 0xff;

// Bounds of one Git status scan, as the git-prompt plugin's shell worker sets them.
const STATUS_SCAN: Duration = Duration::from_millis(700);
const STATUS_LOOKUP: Duration = Duration::from_secs(1);
const STATUS_OUTPUT_LIMIT: usize = 8 * 1024 * 1024;
const STATUS_ENTRY_LIMIT: usize = 16_384;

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
    /// Every entry name in this PATH directory, sorted. A mode change leaves the directory's own
    /// timestamps alone, so whether a name is executable is asked of the file at each lookup.
    sorted: Vec<Vec<u8>>,
}

/// The directories of a `PATH` value, with an empty or relative part read against `cwd`.
fn path_directories<'a>(path_env: &'a [u8], cwd: &'a Path) -> impl Iterator<Item = PathBuf> + 'a {
    path_env
        .split(|&b| b == b':')
        .map(move |part| cwd.join(OsStr::from_bytes(part)))
}

pub(crate) fn executable_on_path(path_env: &[u8], cwd: &Path, name: &[u8]) -> bool {
    path_directories(path_env, cwd)
        .any(|dir| process::accessible_executable(&dir.join(OsStr::from_bytes(name))))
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
            let mut sorted: Vec<Vec<u8>> = entries
                .flatten()
                .map(|entry| entry.file_name().into_vec())
                .collect();
            sorted.sort();
            self.dirs
                .insert(dir.to_path_buf(), CachedDir { stamp, sorted });
        }
        self.dirs.get(dir)
    }

    /// The entries of `dir` whose names begin with `prefix`, in name order.
    fn matching<'a>(
        &'a mut self,
        dir: &'a Path,
        prefix: &'a [u8],
    ) -> impl Iterator<Item = &'a [u8]> + 'a {
        let names = self
            .refresh(dir)
            .map_or(&[][..], |cached| cached.sorted.as_slice());
        let first = names.partition_point(|name| name.as_slice() < prefix);
        names[first..]
            .iter()
            .map(Vec::as_slice)
            .take_while(move |name| name.starts_with(prefix))
    }

    pub(crate) fn has_prefix(&mut self, path_env: &[u8], cwd: &Path, prefix: &[u8]) -> bool {
        !prefix.is_empty()
            && path_env.split(|&b| b == b':').any(|part| {
                let dir = cwd.join(OsStr::from_bytes(part));
                // Relative parts name a new directory after each cd, which is not worth an index.
                if !part.starts_with(b"/") {
                    return begins_a_name_in(&dir, prefix);
                }
                self.matching(&dir, prefix)
                    .any(|name| process::accessible_executable(&dir.join(OsStr::from_bytes(name))))
            })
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
            let dir = Path::new(OsStr::from_bytes(part));
            if process::accessible_executable(&dir.join(OsStr::from_bytes(prefix))) {
                return None;
            }
            for name in self.matching(dir, prefix) {
                let better = best
                    .as_ref()
                    .is_none_or(|current| (name.len(), name) < (current.len(), current.as_slice()));
                if better && process::accessible_executable(&dir.join(OsStr::from_bytes(name))) {
                    best = Some(name.to_vec());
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

/// Whether a file name matches one component of a shell pattern: `*`, `?`, brackets and backslash
/// escapes, as Bash reads them without `extglob`.
fn component_matches(pattern: &[u8], name: &[u8]) -> bool {
    fn literal(pattern: &[u8]) -> (u8, usize) {
        match pattern {
            [b'\\', next, ..] => (*next, 2),
            [byte, ..] => (*byte, 1),
            [] => (0, 0),
        }
    }
    /// The verdict on `character` and the length of the bracket, or `None` when it never closes.
    fn bracket(pattern: &[u8], character: &str) -> Option<(bool, usize)> {
        let text = std::str::from_utf8(pattern).ok()?;
        let wanted = character.chars().next()?;
        let mut rest = text.char_indices().skip(1).peekable();
        let negated = rest.next_if(|(_, c)| matches!(c, '!' | '^')).is_some();
        let (mut found, mut first) = (false, true);
        while let Some((at, mut low)) = rest.next() {
            if low == ']' && !first {
                return Some((found != negated, at + 1));
            }
            first = false;
            if low == '\\' {
                low = rest.next()?.1;
            }
            let mut high = low;
            let mut ahead = rest.clone();
            if ahead.next().is_some_and(|(_, c)| c == '-')
                && ahead.peek().is_some_and(|(_, c)| *c != ']')
            {
                rest.next();
                high = rest.next()?.1;
                if high == '\\' {
                    high = rest.next()?.1;
                }
            }
            found |= (low..=high).contains(&wanted);
        }
        None
    }
    let (mut p, mut n) = (0, 0);
    let mut star: Option<(usize, usize)> = None;
    while n < name.len() {
        let width = name[n..]
            .utf8_chunks()
            .next()
            .and_then(|chunk| chunk.valid().chars().next())
            .map_or(1, char::len_utf8);
        let step = match pattern.get(p) {
            Some(b'*') => {
                star = Some((p, n));
                p += 1;
                continue;
            }
            Some(b'?') => Some(1),
            Some(b'[') => {
                let verdict = std::str::from_utf8(&name[n..n + width])
                    .ok()
                    .and_then(|character| bracket(&pattern[p..], character));
                match verdict {
                    Some((true, used)) => Some(used),
                    Some((false, _)) => None,
                    None => (name[n] == b'[').then_some(1),
                }
            }
            Some(_) => {
                let (byte, used) = literal(&pattern[p..]);
                if byte == name[n] {
                    p += used;
                    n += 1;
                    continue;
                }
                None
            }
            None => None,
        };
        if let Some(used) = step {
            p += used;
            n += width;
        } else if let Some((at, from)) = star {
            p = at + 1;
            n = from + 1;
            star = Some((at, from + 1));
        } else {
            return false;
        }
    }
    pattern[p..].iter().all(|&byte| byte == b'*')
}

/// Shell options that change what a pattern matches, as the editor sends them.
const DOTGLOB: u8 = 1;
const NOCASEGLOB: u8 = 2;
const GLOBSTAR: u8 = 4;

fn lowercase(name: &[u8]) -> Vec<u8> {
    std::str::from_utf8(name).map_or_else(
        |_| name.to_ascii_lowercase(),
        |text| text.to_lowercase().into(),
    )
}

/// Whether a pattern matches a path: `p`, `n`, or `?` when it uses a character class or would take
/// reading more than `left` entries.
fn pattern_existence(pattern: &[u8], options: u8, cwd: &Path, home: &Path, left: &mut usize) -> u8 {
    fn search(
        at: &Path,
        parts: &[&[u8]],
        folder: bool,
        options: u8,
        left: &mut usize,
    ) -> Option<bool> {
        let Some((part, rest)) = parts.split_first() else {
            return Some(if folder {
                at.is_dir()
            } else {
                at.symlink_metadata().is_ok()
            });
        };
        if !part.iter().any(|byte| b"*?[".contains(byte)) {
            let mut name = Vec::with_capacity(part.len());
            let mut bytes = part.iter();
            while let Some(&byte) = bytes.next() {
                name.push(if byte == b'\\' {
                    *bytes.next().unwrap_or(&byte)
                } else {
                    byte
                });
            }
            let next = at.join(OsStr::from_bytes(&name));
            return search(&next, rest, folder, options, left);
        }
        // `**` stands for any number of directories, none included.
        let any_depth = options & GLOBSTAR != 0 && *part == b"**" && !rest.is_empty();
        if any_depth && search(at, rest, folder, options, left)? {
            return Some(true);
        }
        let Ok(entries) = fs::read_dir(at) else {
            return Some(false);
        };
        for entry in entries.flatten() {
            *left = left.checked_sub(1)?;
            let name = entry.file_name();
            let name = name.as_bytes();
            if name.starts_with(b".") && !part.starts_with(b".") && options & DOTGLOB == 0 {
                continue;
            }
            let found = if any_depth {
                entry.file_type().is_ok_and(|kind| kind.is_dir())
                    && search(&entry.path(), parts, folder, options, left)?
            } else {
                let matches = if options & NOCASEGLOB != 0 {
                    component_matches(&lowercase(part), &lowercase(name))
                } else {
                    component_matches(part, name)
                };
                matches && search(&entry.path(), rest, folder, options, left)?
            };
            if found {
                return Some(true);
            }
        }
        Some(false)
    }
    if pattern
        .windows(2)
        .any(|pair| matches!(pair, b"[:" | b"[." | b"[="))
    {
        return b'?';
    }
    let (root, rest) = match pattern {
        [b'~', b'/', rest @ ..] if home.is_absolute() => (home, rest),
        [b'~', b'/', ..] => return b'?',
        [b'/', rest @ ..] => (Path::new("/"), rest),
        _ => (cwd, pattern),
    };
    let parts: Vec<&[u8]> = rest
        .split(|&byte| byte == b'/')
        .filter(|part| !part.is_empty())
        .collect();
    match search(root, &parts, pattern.ends_with(b"/"), options, left) {
        Some(true) => b'p',
        Some(false) => b'n',
        None => b'?',
    }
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
    let mut entries_left = ENTRY_LIMIT;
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
                    (Some(c), Some(s)) if search == b"1" => {
                        command_meta::has_dynamic_subcommand(git_aliases, path_env, cwd, home, c, s)
                    }
                    _ => false,
                }
            } else {
                false
            };
            results.push(if found { b's' } else { b'n' });
            continue;
        }
        if matches!(kind, b'0'..=b'7') {
            results.push(pattern_existence(
                name,
                kind - b'0',
                cwd,
                home,
                &mut entries_left,
            ));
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
                } else if search == b"1" && executable_on_path(path_env, cwd, name) {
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
                } else if search == b"1" && executable_on_path(path_env, cwd, name) {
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

/// Shells share the context file, and compacting or deleting replaces it. Every writer holds this
/// lock, so no record is appended to a file that is about to disappear.
fn lock_history(path: &Path) -> io::Result<fs::File> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
        let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
    }
    let lock = OpenOptions::new()
        .create(true)
        .append(true)
        .mode(0o600)
        .open(path.with_extension("lock"))?;
    lock.lock()?;
    Ok(lock)
}

/// Writes the records that stay; the caller holds the lock.
fn replace_history(path: &Path, lines: &[&str]) -> io::Result<()> {
    // Follow a symlink, so the records are replaced where they are. The name is fixed: a rewrite
    // that was killed leaves its file for the next one to replace.
    let path = fs::canonicalize(path)?;
    let tmp = path.with_extension("jsonl.tmp");
    let mut body = lines.join("\n");
    if !body.is_empty() {
        body.push('\n');
    }
    let written = OpenOptions::new()
        .create(true)
        .write(true)
        .truncate(true)
        .mode(0o600)
        .open(&tmp)
        .and_then(|mut file| file.write_all(body.as_bytes()))
        .and_then(|()| fs::rename(&tmp, &path));
    if written.is_err() {
        let _ = fs::remove_file(&tmp);
    }
    written
}

/// Removes every record of a command the user deleted in the history picker.
fn delete_history_context(fields: &[&[u8]]) -> Vec<u8> {
    // fields: [state_home, home, cmd]
    let [state_home, home, command] = fields else {
        return Vec::new();
    };
    let state_home = Path::new(OsStr::from_bytes(state_home));
    let Some(path) = history_state_path(state_home, Path::new(OsStr::from_bytes(home))) else {
        return Vec::new();
    };
    let deleted = || -> io::Result<()> {
        if !path.exists() {
            return Ok(());
        }
        let _lock = lock_history(&path)?;
        let raw = fs::read(&path)?;
        let text = String::from_utf8_lossy(&raw);
        let kept: Vec<&str> = text
            .lines()
            .filter(|line| {
                serde_json::from_str::<HistoryRecord>(line).is_ok_and(|record| {
                    clean_tsv_field(&record.x).as_bytes() != *command
                        && record.x.as_bytes() != *command
                })
            })
            .collect();
        replace_history(&path, &kept)
    };
    if deleted().is_ok() {
        b"ok".to_vec()
    } else {
        Vec::new()
    }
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
    let Ok(_lock) = lock_history(&path) else {
        return Vec::new();
    };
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
        && let Ok(raw) = fs::read(&path)
    {
        let raw = String::from_utf8_lossy(&raw);
        let lines: Vec<&str> = raw.lines().collect();
        if lines.len() > HISTORY_COMPACT_THRESHOLD || meta.len() > HISTORY_FILE_LIMIT {
            let mut size = 0;
            let kept = lines
                .iter()
                .rev()
                .take(HISTORY_KEEP_ENTRIES)
                .take_while(|line| {
                    size += line.len() as u64 + 1;
                    size <= HISTORY_FILE_LIMIT / 2
                })
                .count();
            let _ = replace_history(&path, &lines[lines.len() - kept..]);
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
    let Ok(mut file) = fs::File::open(&path) else {
        return b"\n".to_vec();
    };
    // The newest records are at the end; a line cut at the start does not parse and is skipped.
    if let Ok(meta) = file.metadata()
        && meta.len() > HISTORY_FILE_LIMIT
        && file
            .seek(io::SeekFrom::End(-(HISTORY_FILE_LIMIT as i64)))
            .is_err()
    {
        return b"\n".to_vec();
    }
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
        Some(b"hdel") => delete_history_context(&parts[1..]),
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

/// One prompt's request for the Git status of its directory.
struct StatusJob {
    req_id: u32,
    cwd: PathBuf,
    env: Vec<(OsString, OsString)>,
}

/// The variables a status scan passes to Git: the command search path, the home and
/// configuration directories, and Git's own variables, such as `GIT_DIR` and `GIT_WORK_TREE`.
fn status_environment(payload: &[u8]) -> Vec<(OsString, OsString)> {
    payload
        .split(|byte| *byte == 0)
        .filter_map(|entry| {
            let split = entry.iter().position(|byte| *byte == b'=')?;
            let (name, value) = (&entry[..split], &entry[split + 1..]);
            let git = name.len() > 4
                && name.starts_with(b"GIT_")
                && name.iter().all(|byte| {
                    byte.is_ascii_uppercase() || byte.is_ascii_digit() || *byte == b'_'
                });
            // GIT_CONFIG makes `git config` read one file only, which would hide the
            // repository's own filters from the check while `git status` still runs them.
            let allowed = (git && name != b"GIT_CONFIG")
                || matches!(name, b"PATH" | b"HOME" | b"XDG_CONFIG_HOME");
            allowed.then(|| {
                (
                    OsString::from_vec(name.to_vec()),
                    OsString::from_vec(value.to_vec()),
                )
            })
        })
        .collect()
}

struct StatusScan<'a> {
    cwd: &'a Path,
    env: &'a [(OsString, OsString)],
    cancel: std::os::unix::io::RawFd,
}

impl StatusScan<'_> {
    /// Exit code and output of one Git command, or `None` when it was cancelled or timed out.
    fn git(&self, arguments: &[&str], timeout: Duration, limit: usize) -> Option<(i32, Vec<u8>)> {
        let mut command = Command::new("git");
        command
            .current_dir(self.cwd)
            .env_clear()
            .envs(self.env.iter().map(|(name, value)| (name, value)))
            .envs([
                ("LC_ALL", "C"),
                ("GIT_NO_LAZY_FETCH", "1"),
                ("GIT_ALLOW_PROTOCOL", ""),
                ("GIT_TERMINAL_PROMPT", "0"),
            ])
            .args([
                "--no-optional-locks",
                "-c",
                "core.fsmonitor=false",
                "-c",
                "core.hooksPath=/dev/null",
            ])
            .args(arguments)
            .stdin(Stdio::null());
        process::capture_status(command, Instant::now() + timeout, self.cancel, limit)
            .ok()
            .flatten()
    }

    /// The first line of a successful command's output, when it has one.
    fn line(&self, arguments: &[&str]) -> Option<String> {
        let (code, bytes) = self.git(arguments, STATUS_LOOKUP, 4096)?;
        let text = String::from_utf8(bytes).ok()?;
        let line = text.lines().next().unwrap_or("").trim_end();
        (code == 0 && !line.is_empty()).then(|| line.to_owned())
    }

    /// Git runs content filters while it hashes changed files. Filters from the user's own
    /// or the system configuration are trusted; one the repository defines is not, so the
    /// scan reports `status?` instead of running it. An answer Git cannot give counts as one.
    fn repository_filter(&self) -> bool {
        let Some((code, bytes)) = self.git(
            &[
                "config",
                "--show-scope",
                "--name-only",
                "-z",
                "--get-regexp",
                r"^filter\..*\.(clean|process)$",
            ],
            STATUS_LOOKUP,
            64 * 1024,
        ) else {
            return true;
        };
        if code != 0 && code != 1 {
            return true;
        }
        let fields: Vec<&[u8]> = bytes.split(|byte| *byte == 0).collect();
        fields
            .chunks(2)
            .filter(|pair| pair.len() == 2)
            .any(|pair| !matches!(pair[0], b"global" | b"system" | b"command"))
    }

    /// The prompt text: what HEAD names, an operation in progress and the counts, in the
    /// format of the plugin's shell worker. `None` when HEAD cannot be named.
    fn describe(&self) -> Option<String> {
        let Some(git_dir) = self.line(&["rev-parse", "--absolute-git-dir"]) else {
            return Some(" ".to_owned());
        };
        let identity = self
            .line(&["symbolic-ref", "--quiet", "--short", "HEAD"])
            .or_else(|| self.line(&["describe", "--tags", "--exact-match", "HEAD"]))
            .or_else(|| self.line(&["rev-parse", "--short", "HEAD"]))?;
        let mut text = truncate_bytes(&identity, 48).to_owned();
        text.push_str(&status_action(Path::new(&git_dir)));
        if self.repository_filter() {
            text.push_str(" status?");
            return Some(text);
        }
        let counts = self
            .git(
                &[
                    "status",
                    "--porcelain=v2",
                    "-z",
                    "--branch",
                    "--ahead-behind",
                    "--show-stash",
                    "--untracked-files=all",
                    "--ignore-submodules=dirty",
                ],
                STATUS_SCAN,
                STATUS_OUTPUT_LIMIT,
            )
            .filter(|(code, _)| *code == 0)
            .and_then(|(_, bytes)| status_counts(&bytes));
        text.push_str(counts.as_deref().unwrap_or(" status?"));
        Some(text)
    }
}

fn truncate_bytes(text: &str, limit: usize) -> &str {
    let mut end = text.len().min(limit);
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    &text[..end]
}

/// Ahead, behind, stash, conflicted, staged, unstaged and untracked counts from
/// `git status --porcelain=v2 -z --branch --show-stash`, each shown only when nonzero.
fn status_counts(output: &[u8]) -> Option<String> {
    let number = |text: &[u8]| -> Option<u64> {
        std::str::from_utf8(text)
            .ok()
            .filter(|text| !text.is_empty() && text.bytes().all(|byte| byte.is_ascii_digit()))?
            .parse()
            .ok()
    };
    let (mut ahead, mut behind, mut stash) = (0, 0, 0);
    let (mut staged, mut unstaged, mut conflicted, mut untracked) = (0, 0, 0, 0);
    let mut records = output
        .split(|byte| *byte == 0)
        .filter(|record| !record.is_empty());
    let mut entries = 0;
    while let Some(record) = records.next() {
        if let Some(counts) = record.strip_prefix(b"# branch.ab ") {
            let (plus, minus) = counts.split_at(counts.iter().position(|byte| *byte == b' ')?);
            ahead = number(plus.strip_prefix(b"+")?)?;
            behind = number(minus.strip_prefix(b" -")?)?;
        } else if let Some(count) = record.strip_prefix(b"# stash ") {
            stash = number(count)?;
        } else if record.len() > 4 && (record[0] == b'1' || record[0] == b'2') && record[1] == b' '
        {
            staged += usize::from(record[2] != b'.');
            unstaged += usize::from(record[3] != b'.');
            if record[0] == b'2' {
                records.next()?;
            }
        } else if record.starts_with(b"u ") {
            conflicted += 1;
        } else if record.starts_with(b"? ") {
            untracked += 1;
        }
        entries += 1;
        if entries > STATUS_ENTRY_LIMIT {
            return None;
        }
    }
    let mut text = String::new();
    for (mark, count) in [
        ('^', ahead as usize),
        ('v', behind as usize),
        ('*', stash as usize),
        ('~', conflicted),
        ('+', staged),
        ('!', unstaged),
        ('?', untracked),
    ] {
        if count != 0 {
            text.push_str(&format!(" {mark}{count}"));
        }
    }
    Some(text)
}

/// A rebase, merge, revert, cherry-pick or bisect in progress, with rebase progress.
fn status_action(git_dir: &Path) -> String {
    // The repository is untrusted: a FIFO, a device or a huge file in its place must neither
    // block the scan thread nor fill memory, so open without waiting and read a few bytes of a
    // regular file only.
    let read = |name: &str| -> Option<String> {
        let mut file = fs::OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY)
            .open(git_dir.join(name))
            .ok()?;
        if !file.metadata().ok()?.is_file() {
            return None;
        }
        let mut text = Vec::with_capacity(16);
        (&mut file).take(16).read_to_end(&mut text).ok()?;
        let text = String::from_utf8_lossy(&text).into_owned();
        Some(text.lines().next().unwrap_or("").to_owned())
    };
    let progress = |next: &str, last: &str| -> String {
        match (read(next), read(last)) {
            (Some(step), Some(total))
                if !step.is_empty()
                    && !total.is_empty()
                    && step.bytes().all(|byte| byte.is_ascii_digit())
                    && total.bytes().all(|byte| byte.is_ascii_digit()) =>
            {
                format!(" {step}/{total}")
            }
            _ => String::new(),
        }
    };
    if git_dir.join("rebase-merge").is_dir() {
        format!(
            " rebase{}",
            progress("rebase-merge/msgnum", "rebase-merge/end")
        )
    } else if git_dir.join("rebase-apply").is_dir() {
        format!(
            " rebase{}",
            progress("rebase-apply/next", "rebase-apply/last")
        )
    } else if git_dir.join("MERGE_HEAD").is_file() {
        " merge".to_owned()
    } else if git_dir.join("REVERT_HEAD").is_file() {
        " revert".to_owned()
    } else if git_dir.join("CHERRY_PICK_HEAD").is_file() {
        " cherry-pick".to_owned()
    } else if git_dir.join("sequencer/todo").is_file() {
        match read("sequencer/todo")
            .as_deref()
            .and_then(|line| line.split_whitespace().next())
        {
            Some("pick") => " cherry-pick".to_owned(),
            Some("revert") => " revert".to_owned(),
            _ => String::new(),
        }
    } else if git_dir.join("BISECT_LOG").is_file() {
        " bisect".to_owned()
    } else {
        String::new()
    }
}

/// Scans run one at a time on their own thread, so a large repository never delays typing.
/// Only the newest request is scanned: a scan that a newer request or a cancel overtakes is
/// stopped and sends nothing.
fn spawn_status_thread(
    writer: Arc<Mutex<UnixStream>>,
) -> io::Result<(
    mpsc::Sender<StatusJob>,
    OwnedFd,
    Arc<std::sync::atomic::AtomicU32>,
)> {
    let mut pipe = [0; 2];
    if unsafe { libc::pipe2(pipe.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0 {
        return Err(io::Error::last_os_error());
    }
    let (cancel_read, cancel_write) =
        unsafe { (OwnedFd::from_raw_fd(pipe[0]), OwnedFd::from_raw_fd(pipe[1])) };
    let latest = Arc::new(std::sync::atomic::AtomicU32::new(0));
    let current = Arc::clone(&latest);
    let (sender, receiver) = mpsc::channel::<StatusJob>();
    std::thread::spawn(move || {
        use std::os::unix::io::AsRawFd;
        while let Ok(mut job) = receiver.recv() {
            while let Ok(newer) = receiver.try_recv() {
                job = newer;
            }
            let mut drained = [0u8; 64];
            while unsafe {
                libc::read(
                    cancel_read.as_raw_fd(),
                    drained.as_mut_ptr().cast(),
                    drained.len(),
                )
            } > 0
            {}
            let wanted = || current.load(std::sync::atomic::Ordering::Acquire) == job.req_id;
            if !wanted() {
                continue;
            }
            let scan = StatusScan {
                cwd: &job.cwd,
                env: &job.env,
                cancel: cancel_read.as_raw_fd(),
            };
            let text = scan.describe();
            if !wanted() {
                continue;
            }
            let (status, reply) = match text {
                Some(text) if !text.is_empty() => (0, text.into_bytes()),
                _ => (1, Vec::new()),
            };
            if write_reply(&writer, job.req_id, CHANNEL_GIT_STATUS, status, &reply).is_err() {
                break;
            }
        }
    });
    Ok((sender, cancel_write, latest))
}

/// Wakes a running scan so it stops; the scan thread drains the byte before the next one.
fn interrupt_status_scan(cancel: &OwnedFd) {
    use std::os::unix::io::AsRawFd;
    let byte = 1u8;
    unsafe { libc::write(cancel.as_raw_fd(), (&byte as *const u8).cast(), 1) };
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

    let (status_jobs, status_cancel, status_latest) = spawn_status_thread(Arc::clone(&writer))?;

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
            CHANNEL_GIT_STATUS => {
                status_latest.store(req_id, std::sync::atomic::Ordering::Release);
                interrupt_status_scan(&status_cancel);
                let _ = status_jobs.send(StatusJob {
                    req_id,
                    cwd: cwd.clone(),
                    env: status_environment(payload),
                });
            }
            CHANNEL_CANCEL => {
                opt_cancelled.store(req_id, std::sync::atomic::Ordering::Relaxed);
                if status_latest
                    .compare_exchange(
                        req_id,
                        0,
                        std::sync::atomic::Ordering::AcqRel,
                        std::sync::atomic::Ordering::Acquire,
                    )
                    .is_ok()
                {
                    interrupt_status_scan(&status_cancel);
                }
            }
            _ => {
                let _ = write_reply(&writer, req_id, channel, 1, &[]);
            }
        }
    }
    drop(opt_tx);
    drop(status_jobs);
    let _ = opt_thread.join();
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn patterns_match_as_the_shell_reads_them() {
        for (pattern, name, expected) in [
            ("*.txt", "a.txt", true),
            ("*.txt", "a.txt~", false),
            ("a*b*c", "aXbYbZc", true),
            ("a*b*c", "aXbY", false),
            ("?.pdf", "λ.pdf", true),
            ("?.pdf", "ab.pdf", false),
            ("[a-c]x", "bx", true),
            ("[!a-c]x", "bx", false),
            ("[]a]", "]", true),
            ("[λμ]*", "μs", true),
            ("[ab", "[ab", true),
            (r"a\**", "a*b", true),
            (r"a\**", "ab", false),
            ("**", "", true),
        ] {
            assert_eq!(
                component_matches(pattern.as_bytes(), name.as_bytes()),
                expected,
                "{pattern} against {name}"
            );
        }
        assert!(component_matches(b"*x", b"\xff\xfex"));
        let root = tempfile::tempdir().unwrap();
        fs::create_dir_all(root.path().join("My Docs/sub")).unwrap();
        fs::write(root.path().join("My Docs/a.pdf"), "").unwrap();
        fs::write(root.path().join(".hidden"), "").unwrap();
        for (pattern, options, expected) in [
            (r"My\ Docs/*.pdf", 0, b'p'),
            ("~/My*/a.pdf", 0, b'p'),
            ("*/*/", 0, b'p'),
            ("*/*.txt", 0, b'n'),
            ("*.pdf/", 0, b'n'),
            ("*idden", 0, b'n'),
            ("*idden", DOTGLOB, b'p'),
            (".h*", 0, b'p'),
            ("my*", 0, b'n'),
            ("my*", NOCASEGLOB, b'p'),
            ("**/*.pdf", GLOBSTAR, b'p'),
            ("**/s*", GLOBSTAR, b'p'),
            ("**/My*", GLOBSTAR, b'p'),
            ("**/My*", 0, b'n'),
            ("[[:alpha:]]*", 0, b'?'),
        ] {
            let mut left = ENTRY_LIMIT;
            assert_eq!(
                pattern_existence(
                    pattern.as_bytes(),
                    options,
                    root.path(),
                    root.path(),
                    &mut left
                ),
                expected,
                "{pattern} {options}"
            );
        }
    }

    #[test]
    fn status_counts_follow_the_shell_worker_format() {
        let output = b"# branch.oid 0123\0# branch.head trunk\0# branch.ab +2 -1\0# stash 3\0\
            1 M. N... 100644 100644 100644 a b staged\0\
            1 .M N... 100644 100644 100644 a b changed\0\
            2 R. N... 100644 100644 100644 a b R100 new\0old\0\
            u UU N... 100644 100644 100644 100644 a b c conflict\0? untracked\0";
        assert_eq!(
            status_counts(output).as_deref(),
            Some(" ^2 v1 *3 ~1 +2 !1 ?1")
        );
        assert_eq!(status_counts(b"# branch.head trunk\0").as_deref(), Some(""));
        assert_eq!(status_counts(b"# branch.ab +x -1\0"), None);
    }

    #[test]
    fn status_action_reads_neither_fifos_nor_devices() {
        let root = tempfile::tempdir().unwrap();
        let rebase = root.path().join("rebase-merge");
        fs::create_dir(&rebase).unwrap();
        let fifo = std::ffi::CString::new(rebase.join("msgnum").as_os_str().as_bytes()).unwrap();
        assert_eq!(unsafe { libc::mkfifo(fifo.as_ptr(), 0o600) }, 0);
        std::os::unix::fs::symlink("/dev/zero", rebase.join("end")).unwrap();
        assert_eq!(status_action(root.path()), " rebase");
        fs::remove_file(rebase.join("msgnum")).unwrap();
        fs::write(rebase.join("msgnum"), "2\n").unwrap();
        fs::remove_file(rebase.join("end")).unwrap();
        fs::write(rebase.join("end"), format!("5\n{}", "x".repeat(1 << 20))).unwrap();
        assert_eq!(status_action(root.path()), " rebase 2/5");
    }

    #[test]
    fn status_environment_keeps_only_what_git_reads() {
        let env = status_environment(
            b"PATH=/bin\0HOME=/h\0GIT_DIR=/r/.git\0GIT_lower=x\0LD_PRELOAD=/x.so\0BASH_ENV=/e\0GIT_=x\0GIT_CONFIG=/dev/null\0",
        );
        let names: Vec<_> = env.iter().map(|(name, _)| name.to_str().unwrap()).collect();
        assert_eq!(names, ["PATH", "HOME", "GIT_DIR"]);
    }

    #[test]
    fn status_scan_names_the_branch_and_counts_changes() {
        let root = tempfile::tempdir().unwrap();
        let repo = root.path().join("repo");
        fs::create_dir(&repo).unwrap();
        let env: Vec<(OsString, OsString)> = vec![
            ("PATH".into(), std::env::var_os("PATH").unwrap_or_default()),
            ("HOME".into(), root.path().into()),
            ("GIT_CONFIG_NOSYSTEM".into(), "1".into()),
            ("GIT_CONFIG_GLOBAL".into(), "/dev/null".into()),
        ];
        let git = |args: &[&str]| {
            let status = Command::new("git")
                .current_dir(&repo)
                .env_clear()
                .envs(env.iter().map(|(name, value)| (name, value)))
                .args([
                    "-c",
                    "user.name=Test",
                    "-c",
                    "user.email=test@example.invalid",
                ])
                .args(args)
                .stdout(Stdio::null())
                .status()
                .unwrap();
            assert!(status.success());
        };
        git(&["init", "-q", "-b", "trunk"]);
        fs::write(repo.join("tracked"), "one\n").unwrap();
        git(&["add", "tracked"]);
        git(&["commit", "-qm", "initial"]);
        fs::write(repo.join("tracked"), "two\n").unwrap();
        fs::write(repo.join("fresh"), "").unwrap();
        let scan = StatusScan {
            cwd: &repo,
            env: &env,
            cancel: -1,
        };
        assert_eq!(scan.describe().as_deref(), Some("trunk !1 ?1"));
        let outside = StatusScan {
            cwd: root.path(),
            env: &env,
            cancel: -1,
        };
        let mut ceiling = env.clone();
        ceiling.push((
            "GIT_CEILING_DIRECTORIES".into(),
            root.path().parent().unwrap().into(),
        ));
        let outside = StatusScan {
            env: &ceiling,
            ..outside
        };
        assert_eq!(outside.describe().as_deref(), Some(" "));
    }

    #[test]
    fn path_cache_finds_and_invalidates_executables() {
        let dir = crate::private_tempdir();
        let bin = dir.path().join("mytool");
        fs::write(&bin, "#!/bin/sh\n").unwrap();
        fs::set_permissions(&bin, fs::Permissions::from_mode(0o755)).unwrap();
        let path_bytes = dir.path().as_os_str().as_bytes();
        let mut cache = PathCache::new();
        assert!(executable_on_path(path_bytes, dir.path(), b"mytool"));
        assert!(!executable_on_path(path_bytes, dir.path(), b"other"));
        assert!(cache.has_prefix(path_bytes, dir.path(), b"myt"));
        assert_eq!(
            cache.suggest_command(path_bytes, b"myt"),
            Some(b"mytool".to_vec())
        );
        // Exact match returns None for command suggestion.
        assert_eq!(cache.suggest_command(path_bytes, b"mytool"), None);
        // A mode change does not touch the directory's timestamps, yet it decides the answer.
        fs::set_permissions(&bin, fs::Permissions::from_mode(0o644)).unwrap();
        assert!(!executable_on_path(path_bytes, dir.path(), b"mytool"));
        assert!(!cache.has_prefix(path_bytes, dir.path(), b"myt"));
        assert_eq!(cache.suggest_command(path_bytes, b"myt"), None);
        fs::set_permissions(&bin, fs::Permissions::from_mode(0o755)).unwrap();
        assert!(executable_on_path(path_bytes, dir.path(), b"mytool"));
        assert!(cache.has_prefix(path_bytes, dir.path(), b"myt"));
    }

    #[test]
    fn a_path_directory_has_no_entry_limit() {
        let dir = crate::private_tempdir();
        for index in 0..9000 {
            std::os::unix::fs::symlink("/bin/sh", dir.path().join(format!("c{index:04}"))).unwrap();
        }
        let path = dir.path().as_os_str().as_bytes();
        let mut cache = PathCache::new();
        for index in 0..9000 {
            let name = format!("c{index:04}");
            assert!(executable_on_path(path, dir.path(), name.as_bytes()));
            assert!(
                cache.has_prefix(path, dir.path(), name.as_bytes()),
                "{name}"
            );
        }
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

    fn history_request(parts: &[&[u8]]) -> Vec<u8> {
        let mut request = Vec::new();
        for part in parts {
            request.extend_from_slice(part);
            request.push(0);
        }
        handle_rpc(&request)
    }

    #[test]
    fn rpc_deletes_every_record_of_a_command() {
        let dir = crate::private_tempdir();
        let home = dir.path().as_os_str().as_bytes();
        for (cwd, command) in [
            (&b"/a"[..], &b"login --token x"[..]),
            (b"/a", b"make"),
            (b"/b", b"login --token x"),
        ] {
            let record: [&[u8]; 8] = [b"hrec", b"", home, cwd, b"0", b"1", b"1700000001", command];
            assert_eq!(history_request(&record), b"ok");
        }
        assert_eq!(
            history_request(&[b"hdel", b"", home, b"login --token x"]),
            b"ok"
        );
        let file = dir.path().join(".local/state/binit/history-context.jsonl");
        let text = fs::read_to_string(&file).unwrap();
        assert!(!text.contains("login") && text.contains("make"));
        // A linked file is rewritten in place, not replaced beside a copy that keeps the command.
        let real = dir.path().join("elsewhere.jsonl");
        fs::rename(&file, &real).unwrap();
        std::os::unix::fs::symlink(&real, &file).unwrap();
        assert_eq!(history_request(&[b"hdel", b"", home, b"make"]), b"ok");
        assert!(fs::symlink_metadata(&file).unwrap().is_symlink());
        assert_eq!(fs::read(&real).unwrap(), b"");
    }

    #[test]
    fn history_load_reads_the_newest_records_of_an_oversized_file() {
        let dir = crate::private_tempdir();
        let home = dir.path().as_os_str().as_bytes();
        let state = dir.path().join(".local/state/binit");
        fs::create_dir_all(&state).unwrap();
        let old = format!(
            "{{\"t\":1,\"s\":0,\"d\":0,\"c\":\"/\",\"x\":\"{}\"}}\n",
            "o".repeat(4000)
        );
        let mut body = old
            .repeat(HISTORY_FILE_LIMIT as usize / old.len() + 2)
            .into_bytes();
        body.extend_from_slice(b"\xff\n"); // One bad byte must not stop compaction.
        body.extend_from_slice(
            "{\"t\":2,\"s\":0,\"d\":0,\"c\":\"/\",\"x\":\"newest\"}\n".as_bytes(),
        );
        let file = state.join("history-context.jsonl");
        fs::write(&file, body).unwrap();
        let reply = history_request(&[b"hload", b"", home, b"1"]);
        assert_eq!(reply, b"2\t0\t0\t/\tnewest\n");
        let record: [&[u8]; 8] = [b"hrec", b"", home, b"/", b"0", b"1", b"3", b"after"];
        assert_eq!(history_request(&record), b"ok");
        assert!(fs::metadata(&file).unwrap().len() <= HISTORY_FILE_LIMIT / 2);
        assert!(fs::read_to_string(&file).unwrap().contains("after"));
    }
}
