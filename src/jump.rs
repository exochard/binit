//! Fast Rust frecency directory jump database (`binit jump`).
//!
//! Stores visited directories with exponential half-life decay in `<state>/jump-frecency.tsv`
//! (mode 0600, atomic write, bounded to 2048 entries).

use crate::Result;
use crate::store::{atomic_write, private_dir};
use std::fs;
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

const MAX_ENTRIES: usize = 2048;
const MAX_DB_BYTES: usize = 512 * 1024;
const HALF_LIFE_SECS: f64 = 30.0 * 86_400.0;

#[derive(Clone, Debug)]
struct Entry {
    score: f64,
    last_seen: u64,
    path: String,
}

fn now_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn db_path(state: &Path) -> PathBuf {
    state.join("jump-frecency.tsv")
}

fn decayed_score(entry: &Entry, now: u64) -> f64 {
    let age = now.saturating_sub(entry.last_seen) as f64;
    entry.score * 0.5_f64.powf(age / HALF_LIFE_SECS)
}

fn load_entries(state: &Path) -> Result<Vec<Entry>> {
    let path = db_path(state);
    // Only a missing file means an empty database: saving after any other failure would replace it.
    let raw = match fs::read(&path) {
        Ok(raw) => raw,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(Vec::new()),
        Err(error) => return Err(error.into()),
    };
    let raw = String::from_utf8_lossy(&raw);
    let mut entries = Vec::new();
    for line in raw.lines() {
        let mut parts = line.splitn(3, '\t');
        let (Some(score_s), Some(ts_s), Some(dir)) = (parts.next(), parts.next(), parts.next())
        else {
            continue;
        };
        if let (Ok(score), Ok(last_seen)) = (score_s.parse::<f64>(), ts_s.parse::<u64>())
            && score.is_finite()
            && score > 0.0
            && !dir.is_empty()
            && !dir.contains(['\0', '\n', '\r', '\t'])
        {
            entries.push(Entry {
                score,
                last_seen,
                path: dir.to_string(),
            });
        }
    }
    Ok(entries)
}

/// Shells record visits at the same time. The lock spans reading and replacing the database, so
/// no visit is lost between the two.
fn lock(state: &Path) -> Result<fs::File> {
    private_dir(state)?;
    let file = fs::OpenOptions::new()
        .create(true)
        .append(true)
        .mode(0o600)
        .open(state.join("jump-frecency.lock"))?;
    file.lock()?;
    Ok(file)
}

fn save_entries(state: &Path, entries: &mut [Entry], now: u64) -> Result<()> {
    entries.sort_by(|a, b| decayed_score(b, now).total_cmp(&decayed_score(a, now)));
    let mut out = String::new();
    for e in entries.iter().take(MAX_ENTRIES) {
        let line = format!("{:.4}\t{}\t{}\n", e.score, e.last_seen, e.path);
        if out.len() + line.len() > MAX_DB_BYTES {
            break;
        }
        out.push_str(&line);
    }
    atomic_write(&db_path(state), out.as_bytes())
}

fn match_rank(path: &str, terms: &[String]) -> Option<f64> {
    if terms.is_empty() {
        return Some(1.0);
    }
    let lower = path.to_ascii_lowercase();
    let basename = Path::new(path)
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let mut pos = 0usize;
    let mut bonus = 1.0_f64;
    for term in terms {
        let needle = term.to_ascii_lowercase();
        if needle.is_empty() {
            continue;
        }
        let found = lower[pos..].find(&needle)?;
        pos += found + needle.len();
        if basename == needle {
            bonus *= 4.0;
        } else if basename.starts_with(&needle) {
            bonus *= 1.75;
        } else if basename.contains(&needle) {
            bonus *= 1.25;
        }
    }
    Some(bonus)
}

pub(crate) fn add(state: &Path, dir: &Path) -> Result<()> {
    let canonical = fs::canonicalize(dir)?;
    if !canonical.is_dir() {
        return Err(format!("not a directory: {}", dir.display()).into());
    }
    let text = canonical
        .to_str()
        .ok_or("directory path must be UTF-8")?
        .to_string();
    if text.contains(['\0', '\n', '\r', '\t']) {
        return Err("directory path contains unsupported control characters".into());
    }
    let _lock = lock(state)?;
    let now = now_secs();
    let mut entries = load_entries(state)?;
    if let Some(existing) = entries.iter_mut().find(|e| e.path == text) {
        existing.score = decayed_score(existing, now) + 1.0;
        existing.last_seen = now;
    } else {
        entries.push(Entry {
            score: 1.0,
            last_seen: now,
            path: text,
        });
    }
    save_entries(state, &mut entries, now)
}

pub(crate) fn ranked_matches(state: &Path, terms: &[String]) -> Result<Vec<(f64, String)>> {
    let now = now_secs();
    let entries = load_entries(state)?;
    let mut scored: Vec<(f64, String)> = entries
        .into_iter()
        .filter(|e| Path::new(&e.path).is_dir())
        .filter_map(|e| {
            let bonus = match_rank(&e.path, terms)?;
            Some((decayed_score(&e, now) * bonus, e.path))
        })
        .collect();
    scored.sort_by(|a, b| {
        b.0.partial_cmp(&a.0)
            .unwrap_or(std::cmp::Ordering::Equal)
            .then_with(|| a.1.len().cmp(&b.1.len()))
            .then_with(|| a.1.cmp(&b.1))
    });
    Ok(scored)
}

pub(crate) fn command(state: &Path, args: &[String]) -> Result<()> {
    let action = args.first().map(String::as_str).unwrap_or("list");
    match action {
        "add" => {
            let dir = args.get(1).ok_or("usage: binit jump add DIR")?;
            add(state, Path::new(dir))
        }
        "query" => {
            let matches = ranked_matches(state, &args[1..])?;
            let Some((_, best)) = matches.first() else {
                return Err("no matching directory".into());
            };
            println!("{best}");
            Ok(())
        }
        "list" => {
            for (score, path) in ranked_matches(state, &args[1..])? {
                println!("{score:.2}\t{path}");
            }
            Ok(())
        }
        "remove" => {
            let target = args.get(1).ok_or("usage: binit jump remove DIR")?;
            let target_str = fs::canonicalize(target)
                .ok()
                .and_then(|p| p.to_str().map(str::to_owned))
                .unwrap_or_else(|| target.clone());
            let _lock = lock(state)?;
            let now = now_secs();
            let mut entries = load_entries(state)?;
            entries.retain(|e| e.path != target_str && e.path != *target);
            save_entries(state, &mut entries, now)
        }
        "prune" => {
            let _lock = lock(state)?;
            let now = now_secs();
            let mut entries = load_entries(state)?;
            entries.retain(|e| Path::new(&e.path).is_dir());
            save_entries(state, &mut entries, now)
        }
        other => Err(format!(
            "unknown jump action: {other} (expected add, query, list, remove, or prune)"
        )
        .into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    #[test]
    fn ranks_directories_by_frecency_and_basename_match() {
        let state = crate::private_tempdir();
        let root = crate::private_tempdir();
        let a = root.path().join("projects/alpha");
        let b = root.path().join("projects/alpha-tools");
        let c = root.path().join("docs/notes");
        fs::create_dir_all(&a).unwrap();
        fs::create_dir_all(&b).unwrap();
        fs::create_dir_all(&c).unwrap();

        add(state.path(), &a).unwrap();
        add(state.path(), &b).unwrap();
        add(state.path(), &b).unwrap();
        add(state.path(), &c).unwrap();

        // Exact basename match boosts `alpha` when querying `alpha`.
        let m = ranked_matches(state.path(), &["alpha".into()]).unwrap();
        assert_eq!(m[0].1, fs::canonicalize(&a).unwrap().to_str().unwrap());

        // Multi-term ordered match narrows to `alpha-tools`.
        let m2 = ranked_matches(state.path(), &["proj".into(), "tools".into()]).unwrap();
        assert_eq!(m2.len(), 1);
        assert_eq!(m2[0].1, fs::canonicalize(&b).unwrap().to_str().unwrap());

        // Prune removes deleted directories.
        fs::remove_dir_all(&c).unwrap();
        command(state.path(), &["prune".into()]).unwrap();
        assert!(
            ranked_matches(state.path(), &["notes".into()])
                .unwrap()
                .is_empty()
        );
    }

    #[test]
    fn parallel_visits_are_all_kept() {
        let state = crate::private_tempdir();
        let root = crate::private_tempdir();
        std::thread::scope(|scope| {
            for index in 0..24 {
                let (state, dir) = (state.path(), root.path().join(format!("d{index}")));
                fs::create_dir(&dir).unwrap();
                scope.spawn(move || add(state, &dir).unwrap());
            }
        });
        assert_eq!(ranked_matches(state.path(), &[]).unwrap().len(), 24);
    }

    #[test]
    fn an_unreadable_database_is_not_replaced() {
        let state = crate::private_tempdir();
        add(state.path(), state.path()).unwrap();
        let database = db_path(state.path());
        let before = fs::read(&database).unwrap();
        fs::set_permissions(&database, fs::Permissions::from_mode(0o000)).unwrap();
        if fs::read(&database).is_ok() {
            return; // Root reads any file.
        }
        let root = crate::private_tempdir();
        assert!(add(state.path(), root.path()).is_err());
        fs::set_permissions(&database, fs::Permissions::from_mode(0o600)).unwrap();
        assert_eq!(fs::read(&database).unwrap(), before);
    }
}
