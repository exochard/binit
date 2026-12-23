//! Fast Rust frecency directory jump database (`binit jump`).
//!
//! Stores visited directories with exponential half-life decay in `<state>/jump-frecency.tsv`
//! (mode 0600, atomic write, bounded to 2048 entries).

use crate::Result;
use crate::store::{private_dir, write_atomic};
use std::fs;
use std::io::Read;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Component, Path, PathBuf};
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
    // Losing the last visits to a power cut costs less than a disk flush on every cd.
    write_atomic(&db_path(state), out.as_bytes(), 0o600, false)
}

fn match_rank(path: &str, terms: &[String]) -> Option<f64> {
    if terms.is_empty() {
        return Some(1.0);
    }
    let lower = path.to_lowercase();
    let basename = Path::new(path)
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("")
        .to_lowercase();
    let mut pos = 0usize;
    let mut bonus = 1.0_f64;
    for term in terms {
        let needle = term.to_lowercase();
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

/// The directory the caller is in, by the name `cd` gave it when that name still leads here.
fn working_directory() -> Result<PathBuf> {
    let here = fs::metadata(".")?;
    if let Some(name) = std::env::var_os("PWD").map(PathBuf::from)
        && name.is_absolute()
        && fs::metadata(&name).is_ok_and(|m| (m.dev(), m.ino()) == (here.dev(), here.ino()))
    {
        return Ok(name);
    }
    Ok(std::env::current_dir()?)
}

/// One spelling per path, read as `cd` reads it: links keep their names, while `.`, `..` and extra
/// slashes go.
fn logical_path(path: &Path) -> Result<PathBuf> {
    let mut whole = if path.is_absolute() {
        PathBuf::new()
    } else {
        working_directory()?
    };
    whole.push(path);
    let mut plain = PathBuf::from("/");
    for part in whole.components() {
        match part {
            Component::Normal(name) => plain.push(name),
            Component::ParentDir => {
                plain.pop();
            }
            _ => {}
        }
    }
    Ok(plain)
}

/// The text a directory is stored under.
fn stored_name(dir: &str) -> Result<String> {
    let path = logical_path(Path::new(dir))?;
    if !fs::metadata(&path)
        .map_err(|error| format!("{dir}: {error}"))?
        .is_dir()
    {
        return Err(format!("not a directory: {dir}").into());
    }
    let text = path.to_str().ok_or("directory path must be UTF-8")?;
    if text.contains(['\0', '\n', '\r', '\t']) {
        return Err("directory path contains unsupported control characters".into());
    }
    Ok(text.to_string())
}

fn visit(entries: &mut Vec<Entry>, path: String, score: f64, last_seen: u64, now: u64) {
    let new = Entry {
        score,
        last_seen: last_seen.min(now),
        path,
    };
    if let Some(existing) = entries.iter_mut().find(|e| e.path == new.path) {
        let latest = existing.last_seen.max(new.last_seen);
        existing.score = decayed_score(existing, latest) + decayed_score(&new, latest);
        existing.last_seen = latest;
    } else {
        entries.push(new);
    }
}

/// Records a visit to each directory. One that cannot be recorded is named and left out; the call
/// fails when none was recorded.
pub(crate) fn add(state: &Path, dirs: &[String]) -> Result<()> {
    let (mut names, mut refused) = (Vec::new(), Vec::new());
    for dir in dirs {
        match stored_name(dir) {
            Ok(name) => names.push(name),
            Err(error) => refused.push(error),
        }
    }
    if names.is_empty() {
        return Err(refused.swap_remove(0));
    }
    for error in refused {
        eprintln!("binit: visit not recorded: {error}");
    }
    let _lock = lock(state)?;
    let now = now_secs();
    let mut entries = load_entries(state)?;
    for name in names {
        visit(&mut entries, name, 1.0, now, now);
    }
    save_entries(state, &mut entries, now)
}

/// The first unused name among `<list>.imported`, `<list>.imported.2` and so on.
fn imported_name(list: &Path) -> PathBuf {
    let mut name = list.as_os_str().to_owned();
    name.push(".imported");
    let mut free = PathBuf::from(&name);
    let mut number = 1;
    while free.symlink_metadata().is_ok() {
        number += 1;
        let mut numbered = name.clone();
        numbered.push(format!(".{number}"));
        free = numbered.into();
    }
    free
}

/// Takes over a visit list of `count<TAB>last visit<TAB>path` lines and renames it, so it is read
/// once. Lines that do not parse are left out; a file without any other line stays as it is.
fn import(state: &Path, list: &Path) -> Result<()> {
    let _lock = lock(state)?;
    let file = fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(list)?;
    let meta = file.metadata()?;
    // SAFETY: geteuid has no preconditions.
    if !meta.is_file() || meta.uid() != unsafe { libc::geteuid() } {
        return Err(format!("not a regular file of this user: {}", list.display()).into());
    }
    let mut raw = Vec::new();
    file.take(MAX_DB_BYTES as u64 + 1).read_to_end(&mut raw)?;
    if raw.len() > MAX_DB_BYTES {
        return Err(format!("visit list is larger than 512 KiB: {}", list.display()).into());
    }
    let now = now_secs();
    let mut entries = load_entries(state)?;
    let mut taken = 0;
    for line in String::from_utf8_lossy(&raw).lines() {
        let mut parts = line.splitn(3, '\t');
        let (Some(Ok(count)), Some(Ok(last)), Some(path)) = (
            parts.next().map(str::parse::<u32>),
            parts.next().map(str::parse::<u64>),
            parts.next(),
        ) else {
            continue;
        };
        if count > 0 && path.starts_with('/') && !path.contains(char::is_control) {
            let path = logical_path(Path::new(path))?
                .to_string_lossy()
                .into_owned();
            visit(&mut entries, path, f64::from(count), last, now);
            taken += 1;
        }
    }
    if taken == 0 && !raw.is_empty() {
        return Err(format!("no count, time and path lines in {}", list.display()).into());
    }
    save_entries(state, &mut entries, now)?;
    fs::rename(list, imported_name(list))?;
    Ok(())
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
    let words = match args.get(1..).unwrap_or_default() {
        [first, rest @ ..] if first == "--" => rest,
        words => words,
    };
    match action {
        "add" if words.is_empty() => Err("usage: binit jump add DIR...".into()),
        "add" => add(state, words),
        "import" => {
            let [list] = words else {
                return Err("usage: binit jump import FILE".into());
            };
            import(state, Path::new(list))
        }
        "query" => {
            let matches = ranked_matches(state, words)?;
            let Some((_, best)) = matches.first() else {
                return Err("no matching directory".into());
            };
            println!("{best}");
            Ok(())
        }
        "list" => {
            for (score, path) in ranked_matches(state, words)? {
                println!("{score:.2}\t{path}");
            }
            Ok(())
        }
        "remove" => {
            let [target] = words else {
                return Err("usage: binit jump remove DIR".into());
            };
            let logical = logical_path(Path::new(target))
                .ok()
                .and_then(|p| p.to_str().map(str::to_owned));
            let resolved = fs::canonicalize(target)
                .ok()
                .and_then(|p| p.to_str().map(str::to_owned));
            let _lock = lock(state)?;
            let now = now_secs();
            let mut entries = load_entries(state)?;
            // The path as given wins, so forgetting a link keeps the directory it leads to.
            let recorded = [Some(target.clone()), logical, resolved]
                .into_iter()
                .flatten()
                .find(|name| entries.iter().any(|e| e.path == *name));
            let Some(name) = recorded else {
                return Err(format!("no recorded visits: {target}").into());
            };
            entries.retain(|e| e.path != name);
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
            "unknown jump action: {other} (expected add, query, list, remove, prune, or import)"
        )
        .into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    fn text(path: &Path) -> String {
        path.to_str().unwrap().to_owned()
    }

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

        add(state.path(), &[text(&a)]).unwrap();
        add(state.path(), &[text(&b)]).unwrap();
        add(state.path(), &[text(&b)]).unwrap();
        add(state.path(), &[text(&c)]).unwrap();

        // Exact basename match boosts `alpha` when querying `alpha`.
        let m = ranked_matches(state.path(), &["alpha".into()]).unwrap();
        assert_eq!(m[0].1, text(&a));

        // Multi-term ordered match narrows to `alpha-tools`.
        let m2 = ranked_matches(state.path(), &["proj".into(), "tools".into()]).unwrap();
        assert_eq!(m2.len(), 1);
        assert_eq!(m2[0].1, text(&b));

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
                scope.spawn(move || add(state, &[text(&dir)]).unwrap());
            }
        });
        assert_eq!(ranked_matches(state.path(), &[]).unwrap().len(), 24);
    }

    #[test]
    fn an_unreadable_database_is_not_replaced() {
        let state = crate::private_tempdir();
        add(state.path(), &[text(state.path())]).unwrap();
        let database = db_path(state.path());
        let before = fs::read(&database).unwrap();
        fs::set_permissions(&database, fs::Permissions::from_mode(0o000)).unwrap();
        if fs::read(&database).is_ok() {
            return; // Root reads any file.
        }
        let root = crate::private_tempdir();
        assert!(add(state.path(), &[text(root.path())]).is_err());
        fs::set_permissions(&database, fs::Permissions::from_mode(0o600)).unwrap();
        assert_eq!(fs::read(&database).unwrap(), before);
    }

    #[test]
    fn a_link_keeps_its_name_and_terms_ignore_case() {
        let state = crate::private_tempdir();
        let root = crate::private_tempdir();
        let real = root.path().join("ÉTUDES");
        let link = root.path().join("link");
        fs::create_dir(&real).unwrap();
        std::os::unix::fs::symlink(&real, &link).unwrap();
        add(state.path(), &[text(&link), text(&real)]).unwrap();
        let found = ranked_matches(state.path(), &["études".into()]).unwrap();
        assert_eq!(found.len(), 1);
        command(state.path(), &["remove".into(), text(&link)]).unwrap();
        let left = ranked_matches(state.path(), &[]).unwrap();
        assert_eq!(left[0].1, text(&real));
        assert!(command(state.path(), &["remove".into(), text(&link.join("x"))]).is_err());
    }

    #[test]
    fn a_visit_list_is_imported_once() {
        let state = crate::private_tempdir();
        let root = crate::private_tempdir();
        let dir = text(root.path());
        add(state.path(), std::slice::from_ref(&dir)).unwrap();
        let list = state.path().join("visits");
        let now = now_secs();
        fs::write(
            &list,
            format!("7\t{now}\t{dir}\nbroken\n0\t1\t/zero\n3\t{now}\trelative\n"),
        )
        .unwrap();
        let import = ["import".into(), text(&list)];
        command(state.path(), &import).unwrap();
        let found = ranked_matches(state.path(), &[]).unwrap();
        assert_eq!(found.len(), 1);
        assert!((found[0].0 - 8.0).abs() < 0.01, "{}", found[0].0);
        assert!(!list.exists() && state.path().join("visits.imported").exists());
        assert!(command(state.path(), &import).is_err());
        std::os::unix::fs::symlink(state.path().join("visits.imported"), &list).unwrap();
        assert!(command(state.path(), &import).is_err());
        fs::remove_file(&list).unwrap();

        // A file in another format stays, and an earlier imported list is not replaced.
        fs::write(&list, format!("12.0\t{dir}\n")).unwrap();
        assert!(command(state.path(), &import).is_err());
        assert!(list.exists());
        let year_ago = now - 365 * 86_400;
        fs::write(&list, format!("100\t{year_ago}\t{dir}/\n")).unwrap();
        command(state.path(), &import).unwrap();
        assert!(state.path().join("visits.imported.2").exists());
        let found = ranked_matches(state.path(), &[]).unwrap();
        assert!((found[0].0 - 8.02).abs() < 0.02, "{}", found[0].0);
    }

    #[test]
    fn each_directory_has_one_spelling_and_a_bad_one_stops_no_other() {
        let state = crate::private_tempdir();
        let root = crate::private_tempdir();
        let dir = text(root.path());
        let gone = format!("{dir}/gone");
        let spellings = [
            gone.clone(),
            dir.clone(),
            format!("{dir}/"),
            format!("{dir}/./"),
            format!("{dir}//x/.."),
        ];
        add(state.path(), &spellings).unwrap();
        let found = ranked_matches(state.path(), &[]).unwrap();
        assert_eq!(found.len(), 1);
        assert!((found[0].0 - 4.0).abs() < 0.01, "{}", found[0].0);
        assert_eq!(found[0].1, dir);
        let error = add(state.path(), &[gone]).unwrap_err().to_string();
        assert!(error.contains("gone"), "{error}");
        command(state.path(), &["remove".into(), format!("{dir}/")]).unwrap();
        assert!(ranked_matches(state.path(), &[]).unwrap().is_empty());
    }
}
