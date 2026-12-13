use super::*;
use std::os::fd::AsRawFd;

#[derive(Clone, PartialEq, Eq, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Installed {
    pub(super) plugin: Plugin,
    pub(super) enabled: bool,
    pub(super) source: Option<PathBuf>,
    /// The arguments of the `binit plugin` line that produced this entry.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub(super) declaration: Vec<String>,
    /// The Git source and the commit it is pinned to.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(super) origin: Option<Origin>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(super) asset: Option<remote::Origin>,
}

#[derive(Clone, PartialEq, Eq, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Origin {
    pub(super) url: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub(super) ver: Option<String>,
    pub(super) commit: String,
}

pub(super) struct MutationGuard(fs::File);
impl MutationGuard {
    pub(super) fn acquire(state: &Path) -> Result<Self> {
        private_dir(state)?;
        let file = OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .mode(0o600)
            .custom_flags(libc::O_NOFOLLOW)
            .open(state.join(".mutation.lock"))?;
        let metadata = file.metadata()?;
        let uid = unsafe { libc::geteuid() };
        if !metadata.is_file()
            || metadata.uid() != uid
            || metadata.permissions().mode() & 0o077 != 0
        {
            return Err("mutation lock must be a private regular file".into());
        }
        // The descriptor owns the lock; process exit releases it after failures.
        if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
            return Err("another Binit change is running; retry when it finishes".into());
        }
        Ok(Self(file))
    }
}
impl Drop for MutationGuard {
    fn drop(&mut self) {
        unsafe { libc::flock(self.0.as_raw_fd(), libc::LOCK_UN) };
    }
}

struct Plan {
    catalog: Vec<Installed>,
    packages: BTreeMap<String, Vec<u8>>,
}

impl Plan {
    fn replace(&mut self, position: usize, item: Installed, files: BTreeMap<String, Vec<u8>>) {
        let prefix = format!("plugins/{}/", self.catalog[position].plugin.id);
        self.packages.retain(|name, _| !name.starts_with(&prefix));
        self.packages.extend(files);
        self.catalog[position] = item;
    }
}

pub(super) fn catalog(lock: &Lock) -> Vec<Installed> {
    if lock.schema == 1 {
        lock.plugins
            .iter()
            .cloned()
            .map(|plugin| Installed {
                plugin,
                enabled: true,
                source: None,
                declaration: Vec::new(),
                origin: None,
                asset: None,
            })
            .collect()
    } else {
        lock.catalog.clone()
    }
}

fn current(state: &Path) -> Result<Plan> {
    if !state.join("current").exists() {
        return Ok(Plan {
            catalog: Vec::new(),
            packages: BTreeMap::new(),
        });
    }
    let id = pointer(state, "current")?;
    let lock = verify_generation(state, &id)?;
    let root = state.join("generations").join(id);
    let catalog = catalog(&lock);
    let mut packages = BTreeMap::new();
    for name in lock
        .files
        .keys()
        .filter(|name| name.starts_with("plugins/"))
    {
        packages.insert(name.clone(), snapshot_file(&root, name, &lock)?);
    }
    Ok(Plan { catalog, packages })
}

pub(super) fn package(
    path: &Path,
    enabled: bool,
) -> Result<(Installed, BTreeMap<String, Vec<u8>>)> {
    let (plugin, files) = package::read(path)?;
    installed(
        plugin,
        files,
        Some(fs::canonicalize(path)?),
        enabled,
        Vec::new(),
        None,
    )
}

fn installed(
    plugin: Plugin,
    files: BTreeMap<String, Vec<u8>>,
    source: Option<PathBuf>,
    enabled: bool,
    declaration: Vec<String>,
    origin: Option<Origin>,
) -> Result<(Installed, BTreeMap<String, Vec<u8>>)> {
    let files = files
        .into_iter()
        .map(|(name, bytes)| (format!("plugins/{}/{name}", plugin.id), bytes))
        .collect();
    Ok((
        Installed {
            plugin,
            enabled,
            source,
            declaration,
            origin,
            asset: None,
        },
        files,
    ))
}

struct Stage(PathBuf);
impl Stage {
    fn new(state: &Path, files: BTreeMap<String, Vec<u8>>) -> Result<Self> {
        let parent = state.join("tmp");
        private_dir(&parent)?;
        let stage = Self(parent.join(format!("checkout-{}-{}", std::process::id(), unique())));
        fs::DirBuilder::new().mode(0o700).create(&stage.0)?;
        for (path, bytes) in files {
            if !package::valid_declared_file(&path) {
                return Err("unsafe staging path".into());
            }
            let path = stage.0.join(path);
            fs::create_dir_all(path.parent().ok_or("staging parent missing")?)?;
            OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o600)
                .open(path)?
                .write_all(&bytes)?;
        }
        Ok(stage)
    }
}
impl Drop for Stage {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn hook(
    argv: &[String],
    directory: &Path,
    event: Option<&'static str>,
    progress: Option<&progress::FetchProgress>,
    reporter: Option<&progress::RowReporter>,
) -> Result<()> {
    if let Some(event) = event {
        let keys = package::line_keys(argv)?;
        if let Some(script) = keys.get(event).filter(|script| !script.is_empty()) {
            let id = if let Some(id) = keys.get("id") {
                id.to_string()
            } else if directory.join("plugin.toml").is_file() {
                package::parse_manifest(&read_regular(&directory.join("plugin.toml"))?)?
                    .0
                    .id
            } else if let Some(source) = git::parse_source(&argv[0])? {
                source.name
            } else {
                Path::new(&argv[0])
                    .file_name()
                    .and_then(|name| name.to_str())
                    .unwrap_or("plugin")
                    .to_owned()
            };
            if let Some(row) = reporter {
                row.running_hook(event);
            }
            let _pause = progress.map(progress::FetchProgress::pause);
            let output = hooks::run(script, directory, &id, event)?;
            if progress.is_some() && !output.is_empty() {
                let mut stderr = std::io::stderr().lock();
                let _ = stderr.write_all(&output);
                if !output.ends_with(b"\n") {
                    let _ = stderr.write_all(b"\n");
                }
                let _ = stderr.flush();
            }
        }
    }
    Ok(())
}

fn line_package(
    state: &Path,
    argv: &[String],
    event: Option<&'static str>,
    progress: Option<&progress::FetchProgress>,
    reporter: Option<&progress::RowReporter>,
) -> Result<(Installed, BTreeMap<String, Vec<u8>>)> {
    let keys = package::line_keys(argv)?;
    let staging =
        if event.is_some_and(|event| keys.get(event).is_some_and(|script| !script.is_empty())) {
            let root = Path::new(&argv[0]);
            if !root.is_absolute() || !fs::symlink_metadata(root)?.is_dir() {
                return Err("hook source must be an absolute directory, not a symlink".into());
            }
            let mut files = BTreeMap::new();
            collect(root, Path::new(""), &mut files)?;
            let executable = files
                .keys()
                .filter(|path| {
                    fs::metadata(root.join(path))
                        .is_ok_and(|meta| meta.permissions().mode() & 0o111 != 0)
                })
                .cloned()
                .collect::<Vec<_>>();
            let stage = Stage::new(state, files)?;
            for path in executable {
                fs::set_permissions(stage.0.join(path), fs::Permissions::from_mode(0o700))?;
            }
            Some(stage)
        } else {
            None
        };
    let (plugin, files) = if let Some(stage) = &staging {
        hook(argv, &stage.0, event, progress, reporter)?;
        package::git_line(
            argv,
            &stage.0,
            Path::new(&argv[0])
                .file_name()
                .and_then(|name| name.to_str())
                .unwrap_or("plugin"),
        )?
    } else {
        package::line(argv)?
    };
    let source = Some(fs::canonicalize(&argv[0])?);
    installed(plugin, files, source, true, argv.to_vec(), None)
}

/// Pins a Git line to `commit` and builds its package from a checkout.
#[allow(clippy::too_many_arguments)]
fn git_package(
    state: &Path,
    argv: &[String],
    remote: &git::Remote,
    mirror: &Path,
    commit: &str,
    event: Option<&'static str>,
    progress: Option<&progress::FetchProgress>,
    reporter: Option<&progress::RowReporter>,
) -> Result<(Installed, BTreeMap<String, Vec<u8>>)> {
    let ver = git::line_ver(argv)?;
    let listing = git::list(mirror, commit)?;
    let keys = package::line_keys(argv)?;
    let paths =
        if event.is_some_and(|event| keys.get(event).is_some_and(|script| !script.is_empty())) {
            None
        } else {
            package::git_paths(
                argv,
                &remote.name,
                &|path| listing.has(path),
                &listing.paths(),
            )?
        };
    let checkout = git::Checkout::create(state, mirror, &listing, paths.as_deref())?;
    hook(argv, checkout.root(), event, progress, reporter)?;
    let (plugin, mut files) = package::git_line(argv, checkout.root(), &remote.name)?;
    if paths.is_some()
        && !checkout.root().join("plugin.toml").exists()
        && let Some(manifest) = listing.manifest(mirror)?
    {
        package::preserve_minimum(&plugin.id, &mut files, &manifest)?;
    }
    let origin = Origin {
        url: remote.url.clone(),
        ver,
        commit: commit.to_owned(),
    };
    installed(plugin, files, None, true, argv.to_vec(), Some(origin))
}

fn remote_package(
    state: &Path,
    argv: &[String],
    event: Option<&'static str>,
    progress: Option<&progress::FetchProgress>,
    reporter: Option<&progress::RowReporter>,
) -> Result<(Installed, BTreeMap<String, Vec<u8>>)> {
    package::check_keys(argv)?;
    let origin = remote::origin(argv)?;
    let stage = Stage::new(state, remote::materialize(state, argv, &origin)?)?;
    for item in package::line_keys(argv)?
        .get("bin")
        .into_iter()
        .flat_map(|value| value.split(','))
    {
        let (path, _) = package::bin_item(item)?;
        let path = stage.0.join(path);
        if fs::symlink_metadata(&path).is_ok_and(|meta| meta.is_file()) {
            fs::set_permissions(path, fs::Permissions::from_mode(0o700))?;
        }
    }
    hook(argv, &stage.0, event, progress, reporter)?;
    let (plugin, files) = package::downloaded_line(argv, &stage.0)?;
    let (mut item, files) = installed(plugin, files, None, true, argv.to_vec(), None)?;
    item.asset = Some(origin);
    Ok((item, files))
}

fn require_catalog(entry: &Installed) -> Result<()> {
    if entry.declaration.is_empty() {
        return Ok(());
    }
    Err(format!(
        "{} is managed by a binit plugin line; edit the line and run binit sync",
        entry.plugin.id
    )
    .into())
}

/// One line per change: outcome first, then the short snapshot prefix.
fn announce(change: &str, generation: &str) {
    println!(
        "{}",
        terminal_ui::ready_line(change, generation, terminal_ui::stdout_color())
    );
}

pub(super) fn add(state: &Path, path: &Path, enabled: bool) -> Result<()> {
    let _guard = MutationGuard::acquire(state)?;
    let mut plan = current(state)?;
    let (item, files) = package(path, enabled)?;
    let id = item.plugin.id.clone();
    if plan.catalog.iter().any(|entry| entry.plugin.id == id) {
        return Err(format!("plugin already installed: {id}; use binit update {id}").into());
    }
    plan.catalog.push(item);
    plan.packages.extend(files);
    let generation = publish(plan.catalog, plan.packages, state)?;
    announce(
        &format!("added {id}{}", if enabled { "" } else { " (disabled)" }),
        &generation,
    );
    Ok(())
}

pub(super) fn change(state: &Path, id: &str, action: &str) -> Result<()> {
    let _guard = MutationGuard::acquire(state)?;
    let mut plan = current(state)?;
    let position = plan
        .catalog
        .iter()
        .position(|entry| entry.plugin.id == id)
        .ok_or_else(|| format!("plugin not installed: {id}"))?;
    require_catalog(&plan.catalog[position])?;
    match action {
        "enable" => plan.catalog[position].enabled = true,
        "disable" => plan.catalog[position].enabled = false,
        "remove" => {
            plan.catalog.remove(position);
            let prefix = format!("plugins/{id}/");
            plan.packages.retain(|name, _| !name.starts_with(&prefix));
        }
        _ => return Err("unknown plugin action".into()),
    }
    let generation = publish(plan.catalog, plan.packages, state)?;
    let verb = match action {
        "enable" => "enabled",
        "disable" => "disabled",
        _ => "removed",
    };
    announce(&format!("{verb} {id}"), &generation);
    Ok(())
}

type Mirrors = BTreeMap<String, (PathBuf, bool)>;

fn line_display_name(argv: &[String]) -> String {
    if let Some(id) = argv[1..].iter().find_map(|arg| arg.strip_prefix("id="))
        && !id.is_empty()
    {
        return id.to_owned();
    }
    if let Ok(Some(remote)) = git::parse_source(&argv[0]) {
        return git::display_name(&argv[0], &remote);
    }
    let path = Path::new(&argv[0]);
    if path.is_absolute()
        && path.join("plugin.toml").is_file()
        && let Ok(bytes) = read_regular(&path.join("plugin.toml"))
        && let Ok((manifest, _)) = package::parse_manifest(&bytes)
    {
        return manifest.id;
    }
    path.file_name()
        .and_then(|name| name.to_str())
        .filter(|name| !name.is_empty())
        .unwrap_or(&argv[0])
        .to_owned()
}

struct PrefetchRequest {
    source: String,
    refresh: bool,
    ver: Option<String>,
    kept_pin: Option<String>,
    row_index: usize,
}

struct PrefetchTask {
    key: String,
    source: String,
    refresh: bool,
    ver: Option<String>,
    kept_pin: Option<String>,
    /// False when lines sharing this remote ask for different revisions, so
    /// the row cannot name a single pin.
    single_pin: bool,
    rows: Vec<usize>,
}

fn progress_sink_many(reporters: &[progress::RowReporter]) -> Option<git::ProgressSink> {
    if reporters.is_empty() {
        return None;
    }
    let reporters = reporters.to_vec();
    Some(Box::new(move |update| match update {
        git::FetchUpdate::Receiving { percent, bytes } => {
            for reporter in &reporters {
                reporter.receiving(percent, bytes);
            }
        }
        git::FetchUpdate::Resolving { percent } => {
            for reporter in &reporters {
                reporter.resolving(percent);
            }
        }
    }))
}

fn preview_pin(mirror: &Path, remote: &git::Remote, task: &PrefetchTask) -> Option<String> {
    if !task.single_pin {
        return None;
    }
    if let Some(commit) = &task.kept_pin {
        return Some(commit.chars().take(7).collect());
    }
    // `fresh` keeps this to local lookups, including the check that a
    // declared commit is on a branch or tag of the remote.
    git::pin(mirror, &remote.url, task.ver.as_deref(), true)
        .ok()
        .map(|commit| commit.chars().take(7).collect())
}

/// Network work is grouped by mirror. Threads finish before packages and hooks
/// are prepared, and publishing still happens once after all preparations.
fn prefetch_mirrors(
    state: &Path,
    requests: Vec<PrefetchRequest>,
    jobs: usize,
    progress: Option<&progress::FetchProgress>,
) -> Result<Mirrors> {
    use std::sync::Mutex;
    use std::sync::atomic::{AtomicUsize, Ordering};

    if !(1..=8).contains(&jobs) {
        return Err("jobs must be between 1 and 8".into());
    }
    let mut tasks: Vec<PrefetchTask> = Vec::new();
    let mut indices: BTreeMap<String, usize> = BTreeMap::new();
    for request in requests {
        let remote = git::parse_source(&request.source)
            .map_err(|error| git::line_error(&request.source, error))?
            .ok_or("Git origin on a local line")?;
        let key = git::normalize(&remote.url);
        if let Some(&index) = indices.get(&key) {
            let task = &mut tasks[index];
            task.refresh |= request.refresh;
            task.single_pin &= task.ver == request.ver && task.kept_pin == request.kept_pin;
            task.rows.push(request.row_index);
        } else {
            indices.insert(key.clone(), tasks.len());
            tasks.push(PrefetchTask {
                key,
                source: request.source,
                refresh: request.refresh,
                ver: request.ver,
                kept_pin: request.kept_pin,
                single_pin: true,
                rows: vec![request.row_index],
            });
        }
    }
    if tasks.is_empty() {
        return Ok(BTreeMap::new());
    }
    // Creating the shared directory once avoids races in private_dir's
    // create-then-verify path; each worker owns a distinct mirror staging dir.
    private_dir(&state.join("sources"))?;
    let next = AtomicUsize::new(0);
    // Foreground SSH can prompt on the terminal, so allow only one such
    // acquisition at a time while other transports continue in parallel.
    let ssh = Mutex::new(());
    let results = Mutex::new(
        std::iter::repeat_with(|| None)
            .take(tasks.len())
            .collect::<Vec<Option<std::result::Result<(PathBuf, bool), String>>>>(),
    );
    std::thread::scope(|scope| {
        for _ in 0..jobs.min(tasks.len()) {
            scope.spawn(|| {
                loop {
                    let index = next.fetch_add(1, Ordering::Relaxed);
                    let Some(task) = tasks.get(index) else {
                        break;
                    };
                    let reporters: Vec<progress::RowReporter> = progress
                        .map(|ui| task.rows.iter().map(|&row| ui.reporter(row)).collect())
                        .unwrap_or_default();
                    let result = (|| -> Result<(PathBuf, bool)> {
                        let remote =
                            git::parse_source(&task.source)?.ok_or("Git origin on a local line")?;
                        let _ssh_guard = if git::is_ssh_url(&remote.url) {
                            Some(ssh.lock().map_err(|_| "SSH acquisition lock poisoned")?)
                        } else {
                            None
                        };
                        let _pause_guard = if _ssh_guard.is_some() {
                            progress.map(progress::FetchProgress::pause)
                        } else {
                            None
                        };
                        for row in &reporters {
                            row.start();
                        }
                        let (mirror, created) = git::ensure_with_progress(
                            state,
                            &remote,
                            progress_sink_many(&reporters),
                        )?;
                        if task.refresh && !created {
                            git::refresh_with_progress(
                                &mirror,
                                &remote.url,
                                progress_sink_many(&reporters),
                            )?;
                        }
                        let pin = preview_pin(&mirror, &remote, task);
                        for row in &reporters {
                            row.finish(pin.clone(), None, false);
                        }
                        Ok((mirror, created || task.refresh))
                    })()
                    .map_err(|error| {
                        let reason = progress::short_reason(&error.to_string());
                        for row in &reporters {
                            row.fail(reason.clone());
                        }
                        git::line_error(&task.source, error).to_string()
                    });
                    results.lock().expect("mirror result lock")[index] = Some(result);
                }
            });
        }
    });
    let results = results
        .into_inner()
        .map_err(|_| "mirror result lock poisoned")?;
    let mut mirrors = BTreeMap::new();
    for (task, result) in tasks.into_iter().zip(results) {
        let prepared = result
            .ok_or("missing mirror result")?
            .map_err(|error| -> Box<dyn std::error::Error> { error.into() })?;
        mirrors.insert(task.key, prepared);
    }
    Ok(mirrors)
}

fn start_prefetch_session(
    state: &Path,
    action: progress::FetchAction,
    row_names: Vec<String>,
    requests: Vec<PrefetchRequest>,
    jobs: usize,
) -> Result<(Option<progress::FetchProgress>, Mirrors)> {
    let progress = progress::FetchProgress::start(action, row_names);
    match prefetch_mirrors(state, requests, jobs, progress.as_ref()) {
        Ok(mirrors) => Ok((progress, mirrors)),
        Err(error) => {
            if let Some(progress) = progress {
                progress.finish();
            }
            Err(error)
        }
    }
}

fn fail_row(
    reporter: Option<&progress::RowReporter>,
    error: Box<dyn std::error::Error>,
) -> Box<dyn std::error::Error> {
    if let Some(row) = reporter {
        row.fail(progress::short_reason(&error.to_string()));
    }
    error
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum UpdateMode {
    Apply,
    Check,
    Stage,
}

pub(super) fn update_command_with_jobs(state: &Path, args: &[String], jobs: usize) -> Result<()> {
    if !(1..=8).contains(&jobs) {
        return Err("jobs must be between 1 and 8".into());
    }
    let mut mode = UpdateMode::Apply;
    let mut targets = Vec::new();
    for arg in args {
        let requested = match arg.as_str() {
            "--check" => UpdateMode::Check,
            "--stage" => UpdateMode::Stage,
            _ => {
                targets.push(arg.as_str());
                continue;
            }
        };
        if mode != UpdateMode::Apply {
            return Err("specify either --check or --stage once".into());
        }
        mode = requested;
    }
    let _guard = MutationGuard::acquire(state)?;
    let plan = current(state)?;
    if mode != UpdateMode::Check && (1..=2).contains(&targets.len()) {
        let catalog = plan
            .catalog
            .iter()
            .any(|entry| entry.plugin.id == targets[0] && entry.declaration.is_empty());
        let installed = |id: &str| plan.catalog.iter().any(|entry| entry.plugin.id == id);
        // Treat the second argument as a replacement path only for a catalog
        // plugin and only if it does not name an installed plugin.
        if catalog && (targets.len() == 1 || !installed(targets[1])) {
            return update_catalog(state, plan, targets[0], targets.get(1).map(Path::new), mode);
        }
    }
    update_lines(state, plan, &targets, mode, jobs)
}

fn update_lines(
    state: &Path,
    mut plan: Plan,
    ids: &[&str],
    mode: UpdateMode,
    jobs: usize,
) -> Result<()> {
    let check = mode == UpdateMode::Check;
    git::clean_leftovers(state);
    let mut targets = Vec::new();
    if ids.is_empty() {
        for (position, entry) in plan.catalog.iter().enumerate() {
            if !entry.declaration.is_empty() {
                targets.push(position);
            }
        }
        if targets.is_empty() {
            println!("no declared plugins to update");
            return Ok(());
        }
    }
    for id in ids {
        let position = plan
            .catalog
            .iter()
            .position(|entry| entry.plugin.id == *id)
            .ok_or_else(|| format!("plugin not installed: {id}"))?;
        let entry = &plan.catalog[position];
        if entry.declaration.is_empty() {
            return Err(format!("{id} is a catalog plugin; use binit update {id} [PATH]").into());
        }
        if !targets.contains(&position) {
            targets.push(position);
        }
    }
    let mut requests = Vec::new();
    for (row_index, &position) in targets.iter().enumerate() {
        let entry = &plan.catalog[position];
        if let Some(origin) = &entry.origin
            && !origin.ver.as_deref().is_some_and(git::valid_commit)
        {
            package::check_keys(&entry.declaration)?;
            requests.push(PrefetchRequest {
                source: entry.declaration[0].clone(),
                refresh: true,
                ver: origin.ver.clone(),
                kept_pin: None,
                row_index,
            });
        }
    }
    let row_names = targets
        .iter()
        .map(|&position| plan.catalog[position].plugin.id.clone())
        .collect();
    let action = if check {
        progress::FetchAction::Check
    } else {
        progress::FetchAction::Update
    };
    let (progress, mirrors) = start_prefetch_session(state, action, row_names, requests, jobs)?;
    let mut changes = Vec::new();
    // Results print after the generation is prepared, so a failure shows no
    // moves. In a terminal, per-plugin statuses live in the progress rows and
    // only `--check` move details print below the finished rows.
    let mut report = Vec::new();
    let mut check_moves = Vec::new();
    let tty_rows = progress.is_some();
    // Plugins this run leaves where they are. Rows say "pinned", "kept" or
    // "local"; the action for each kind prints once after the rows.
    let mut held = Held::default();
    let loop_result = (|| -> Result<()> {
        for (row_index, position) in targets.into_iter().enumerate() {
            let entry = plan.catalog[position].clone();
            let id = entry.plugin.id.clone();
            let reporter = progress.as_ref().map(|ui| ui.reporter(row_index));
            let record_fail = |error| fail_row(reporter.as_ref(), error);
            if let Some(asset) = &entry.asset {
                if let Some(row) = &reporter {
                    row.finish(
                        Some(terminal_ui::short_id(&asset.sha256).to_owned()),
                        Some("pinned".to_owned()),
                        false,
                    );
                }
                held.digest += 1;
                if !tty_rows {
                    let color = terminal_ui::stdout_color();
                    let line = format!(
                        "{} {:<20}  {}  {}",
                        terminal_ui::dim(terminal_ui::DOT, color),
                        id,
                        terminal_ui::accent(terminal_ui::short_id(&asset.sha256), color),
                        terminal_ui::dim("pinned", color)
                    );
                    if check {
                        check_moves.push(line);
                    } else {
                        report.push(line);
                    }
                }
                continue;
            }
            let wrap = |error: Box<dyn std::error::Error>| -> Box<dyn std::error::Error> {
                record_fail(git::line_error(&entry.declaration[0], error))
            };
            let unchanged_id = |item: &Installed| -> Result<()> {
                if item.plugin.id == id {
                    return Ok(());
                }
                Err(wrap(
                    format!(
                        "the plugin id would change from {id} to {}; edit the line (for example add id={id} and files=) and run binit sync",
                        item.plugin.id
                    )
                    .into(),
                ))
            };
            let Some(origin) = &entry.origin else {
                if check || ids.is_empty() {
                    let keys = package::line_keys(&entry.declaration).map_err(&wrap)?;
                    let has_hook = |event| keys.get(event).is_some_and(|script| !script.is_empty());
                    if has_hook("atclone") && !has_hook("atpull") {
                        if let Some(row) = &reporter {
                            row.finish(Some("local".to_owned()), Some("kept".to_owned()), false);
                        }
                        held.kept += 1;
                        if !tty_rows {
                            let color = terminal_ui::stdout_color();
                            let line = format!(
                                "{} {:<20}  {}  {}",
                                terminal_ui::dim(terminal_ui::DOT, color),
                                id,
                                terminal_ui::dim("local", color),
                                terminal_ui::dim("kept", color)
                            );
                            if check {
                                check_moves.push(line);
                            } else {
                                report.push(line);
                            }
                        }
                        continue;
                    }
                    if check {
                        if let Some(row) = &reporter {
                            row.finish(Some("local".to_owned()), None, false);
                        }
                        held.local += 1;
                        if !tty_rows {
                            let color = terminal_ui::stdout_color();
                            check_moves.push(format!(
                                "{} {:<20}  {}",
                                terminal_ui::dim(terminal_ui::DOT, color),
                                id,
                                terminal_ui::dim("local", color)
                            ));
                        }
                        continue;
                    }
                }
                if let Some(row) = &reporter {
                    row.snapshotting();
                }
                let (item, files) = line_package(
                    state,
                    &entry.declaration,
                    Some("atpull"),
                    progress.as_ref(),
                    reporter.as_ref(),
                )
                .map_err(&wrap)?;
                unchanged_id(&item)?;
                let prefix = format!("plugins/{id}/");
                let unchanged = item == entry
                    && plan
                        .packages
                        .range(prefix.clone()..)
                        .take_while(|(name, _)| name.starts_with(&prefix))
                        .eq(&files);
                if let Some(row) = &reporter {
                    row.finish(
                        Some("local".to_owned()),
                        Some(if unchanged { "unchanged" } else { "refreshed" }.to_owned()),
                        !unchanged,
                    );
                }
                if !tty_rows {
                    let color = terminal_ui::stdout_color();
                    if unchanged {
                        report.push(format!(
                            "{} {:<20}  {}",
                            terminal_ui::ok(terminal_ui::OK, color),
                            id,
                            terminal_ui::dim("unchanged", color)
                        ));
                    } else {
                        report.push(format!(
                            "{} {:<20}  {}",
                            terminal_ui::highlight(terminal_ui::CHANGED, color),
                            id,
                            terminal_ui::highlight("refreshed", color)
                        ));
                    }
                }
                changes.push((position, item, files));
                continue;
            };
            if origin.ver.as_deref().is_some_and(git::valid_commit) {
                if let Some(row) = &reporter {
                    row.finish(
                        Some(terminal_ui::short_id(&origin.commit).to_owned()),
                        Some("pinned".to_owned()),
                        false,
                    );
                }
                held.commit += 1;
                if !tty_rows {
                    let color = terminal_ui::stdout_color();
                    let line = format!(
                        "{} {:<20}  {}  {}",
                        terminal_ui::dim(terminal_ui::DOT, color),
                        id,
                        terminal_ui::accent(terminal_ui::short_id(&origin.commit), color),
                        terminal_ui::dim("pinned", color)
                    );
                    if check {
                        check_moves.push(line);
                    } else {
                        report.push(line);
                    }
                }
                continue;
            }
            package::check_keys(&entry.declaration).map_err(&wrap)?;
            let remote = git::parse_source(&entry.declaration[0])
                .map_err(&wrap)?
                .ok_or("Git origin on a local line")?;
            let (mirror, _) = mirrors
                .get(&git::normalize(&remote.url))
                .ok_or("missing prepared mirror")?;
            let commit =
                git::pin(mirror, &remote.url, origin.ver.as_deref(), true).map_err(&wrap)?;
            let short_new = terminal_ui::short_id(&commit);
            let short_old = terminal_ui::short_id(&origin.commit);
            let color = terminal_ui::stdout_color();
            if commit == origin.commit {
                if let Some(row) = &reporter {
                    row.finish(
                        Some(short_new.to_owned()),
                        Some("up to date".to_owned()),
                        false,
                    );
                }
                if !tty_rows {
                    let line = format!(
                        "{} {:<20}  {}  {}",
                        terminal_ui::ok(terminal_ui::OK, color),
                        id,
                        terminal_ui::accent(short_new, color),
                        terminal_ui::dim("up to date", color)
                    );
                    if check {
                        check_moves.push(line);
                    } else {
                        report.push(line);
                    }
                }
                continue;
            }
            let moved = format!(
                "{} {:<20}  {} -> {}",
                terminal_ui::highlight(terminal_ui::CHANGED, color),
                id,
                terminal_ui::dim(short_old, color),
                terminal_ui::accent(short_new, color)
            );
            if check {
                let (count, log) = git::changes(mirror, &origin.commit, &commit);
                if let Some(row) = &reporter {
                    let status = match count {
                        Some(count) => format!(
                            "from {short_old} ({})",
                            terminal_ui::plural(count as usize, "commit", "commits")
                        ),
                        None => format!("from {short_old}"),
                    };
                    row.finish(Some(short_new.to_owned()), Some(status), true);
                }
                match count {
                    Some(count) => check_moves.push(format!(
                        "{moved}  {}",
                        terminal_ui::dim(
                            &format!(
                                "({})",
                                terminal_ui::plural(count as usize, "commit", "commits")
                            ),
                            color
                        )
                    )),
                    None => check_moves.push(moved),
                }
                for line in log {
                    check_moves.push(format!("  {}", terminal_ui::dim(&line, color)));
                }
            } else {
                if let Some(row) = &reporter {
                    row.snapshotting();
                }
                let (item, files) = git_package(
                    state,
                    &entry.declaration,
                    &remote,
                    mirror,
                    &commit,
                    Some("atpull"),
                    progress.as_ref(),
                    reporter.as_ref(),
                )
                .map_err(&wrap)?;
                unchanged_id(&item)?;
                if let Some(row) = &reporter {
                    row.finish(
                        Some(short_new.to_owned()),
                        Some(format!("from {short_old}")),
                        true,
                    );
                }
                if !tty_rows {
                    report.push(moved);
                }
                changes.push((position, item, files));
            }
        }
        Ok(())
    })();
    if let Some(progress) = progress {
        progress.finish();
    }
    loop_result?;
    let notes = held.notes(check, terminal_ui::stdout_color());
    if check {
        for line in check_moves.into_iter().chain(notes) {
            println!("{line}");
        }
        return Ok(());
    }
    if changes.is_empty() {
        for line in report.into_iter().chain(notes) {
            println!("{line}");
        }
        return Ok(());
    }
    for (position, item, files) in changes {
        plan.replace(position, item, files);
    }
    let generation = finish_update(state, plan, mode)?;
    for line in report.into_iter().chain(notes) {
        println!("{line}");
    }
    if let Some(generation) = generation {
        println!(
            "{}",
            terminal_ui::summary_line("updated", &generation, tty_rows)
        );
    }
    Ok(())
}

/// Counts of plugin lines an update leaves in place, by reason.
#[derive(Default)]
struct Held {
    local: usize,
    commit: usize,
    digest: usize,
    kept: usize,
}

impl Held {
    /// One line per reason, each naming the action that would move them.
    fn notes(&self, check: bool, color: bool) -> Vec<String> {
        let plugins = |count| terminal_ui::plural(count, "plugin", "plugins");
        let mut notes = Vec::new();
        if check && self.local > 0 {
            notes.push(if self.local == 1 {
                "1 local plugin refreshes when binit update runs".to_owned()
            } else {
                format!(
                    "{} local plugins refresh when binit update runs",
                    self.local
                )
            });
        }
        if self.commit > 0 {
            notes.push(format!(
                "{} pinned to commit: set ver=BRANCH and run binit sync to track a branch",
                plugins(self.commit)
            ));
        }
        if self.digest > 0 {
            notes.push(format!(
                "{} pinned by digest: edit the source line and run binit sync to move",
                plugins(self.digest)
            ));
        }
        if self.kept > 0 {
            notes.push(if self.kept == 1 {
                "1 plugin keeps its prepared snapshot (atclone without atpull)".to_owned()
            } else {
                format!(
                    "{} plugins keep their prepared snapshots (atclone without atpull)",
                    self.kept
                )
            });
        }
        notes
            .into_iter()
            .map(|note| terminal_ui::dim(&format!("  {note}"), color))
            .collect()
    }
}

fn finish_update(state: &Path, plan: Plan, mode: UpdateMode) -> Result<Option<String>> {
    if mode == UpdateMode::Apply {
        return Ok(Some(publish(plan.catalog, plan.packages, state)?));
    }
    let base = pointer(state, "current")?;
    stage_plan(state, plan, Some(base))?;
    Ok(None)
}

fn stage_plan(state: &Path, plan: Plan, base: Option<String>) -> Result<()> {
    let generation = install_generation(plan.catalog, plan.packages, state)?;
    if base.as_deref() == Some(generation.as_str()) {
        println!(
            "{}",
            terminal_ui::dim("no changes to stage", terminal_ui::stdout_color())
        );
    } else {
        candidate::save_prepared(state, generation, base, None)?;
    }
    Ok(())
}

pub(super) fn stage_restore(state: &Path, id: &str, from: Option<&str>) -> Result<()> {
    let _guard = MutationGuard::acquire(state)?;
    let mut plan = current(state)?;
    let position = plan
        .catalog
        .iter()
        .position(|entry| entry.plugin.id == id)
        .ok_or_else(|| format!("plugin not installed: {id}"))?;
    let base = pointer(state, "current")?;
    let source = match from {
        Some(generation) => generation.to_owned(),
        None => pointer(state, "previous").map_err(|error| {
            format!("cannot read previous generation ({error}); pass --from GENERATION")
        })?,
    };
    let lock = verify_generation(state, &source)?;
    let mut item = catalog(&lock)
        .into_iter()
        .find(|entry| entry.plugin.id == id)
        .ok_or_else(|| format!("plugin {id} is absent from generation {source}"))?;
    let current = &plan.catalog[position];
    if item.declaration != current.declaration {
        return Err(format!(
            "plugin {id} has a different saved declaration in generation {source}"
        )
        .into());
    }
    item.enabled = current.enabled;
    let prefix = format!("plugins/{id}/");
    let root = state.join("generations").join(&source);
    let mut files = BTreeMap::new();
    for (name, sha256) in lock
        .files
        .range(prefix.clone()..)
        .take_while(|(name, _)| name.starts_with(&prefix))
    {
        let bytes = snapshot_file(&root, name, &lock)?;
        if hash(&bytes) != *sha256 {
            return Err(format!("content changed: {name}").into());
        }
        files.insert(name.clone(), bytes);
    }
    if item == *current
        && plan
            .packages
            .range(prefix.clone()..)
            .take_while(|(name, _)| name.starts_with(&prefix))
            .eq(&files)
    {
        println!("no plugin changes to stage");
        return Ok(());
    }
    plan.replace(position, item, files);
    stage_plan(state, plan, Some(base))?;
    let color = terminal_ui::stdout_color();
    println!(
        "{}",
        terminal_ui::kv(
            "restored",
            &format!("{id} from {}", terminal_ui::short_id(&source)),
            8,
            color
        )
    );
    Ok(())
}

fn update_catalog(
    state: &Path,
    mut plan: Plan,
    id: &str,
    path: Option<&Path>,
    mode: UpdateMode,
) -> Result<()> {
    let position = plan
        .catalog
        .iter()
        .position(|entry| entry.plugin.id == id)
        .ok_or_else(|| format!("plugin not installed: {id}"))?;
    let old = &plan.catalog[position];
    require_catalog(old)?;
    let source = path
        .or(old.source.as_deref())
        .ok_or("legacy plugin has no source path; use binit update ID PATH")?;
    let (item, files) = package(source, old.enabled)?;
    if item.plugin.id != id {
        return Err(format!("update changes plugin ID from {id} to {}", item.plugin.id).into());
    }
    plan.replace(position, item, files);
    if let Some(generation) = finish_update(state, plan, mode)? {
        announce(&format!("updated {id}"), &generation);
    }
    Ok(())
}

/// `binit plugins`. From a shell, its live state per plugin; otherwise the selected snapshot,
/// labelled as such.
pub(super) fn list(state: &Path, live: bool) -> Result<()> {
    let style = terminal_ui::Style::stdout();
    let lines = if live {
        let live = Live::read()?;
        let selected = candidate::selected_id(state)?;
        live_plugins(&live, selected.as_deref(), &style)
    } else {
        let selected = candidate::selected_id(state)?;
        let installed = match &selected {
            Some(id) => catalog(&verify_generation(state, id)?),
            None => Vec::new(),
        };
        static_plugins(&installed, selected.as_deref(), &style)
    };
    for line in lines {
        println!("{line}");
    }
    Ok(())
}

fn live_plugins(live: &Live, selected: Option<&str>, style: &terminal_ui::Style) -> Vec<String> {
    use terminal_ui::{Cell, Paint};

    if live.plugins.is_empty() {
        return vec![style.paint("no plugins", Paint::Dim)];
    }
    let mut meta = format!(
        "{} {} snapshot {}",
        terminal_ui::plural(live.plugins.len(), "plugin", "plugins"),
        style.dot(),
        terminal_ui::short_id(&live.generation)
    );
    if let Some(next) = selected.filter(|next| *next != live.generation) {
        meta.push_str(&format!(
            " {} next {}",
            style.dot(),
            terminal_ui::short_id(next)
        ));
    }
    let reasons = live
        .plugins
        .iter()
        .any(|plugin| shown_reason(plugin).is_some());
    let headers: &[&str] = if reasons {
        &["plugin", "state", "load", "time", "reason"]
    } else {
        &["plugin", "state", "load", "time"]
    };
    let mut table = terminal_ui::Table::new(headers).align_right(3).optional(4);
    for plugin in &live.plugins {
        let label = state_label(&plugin.state);
        let mut cells = vec![
            Cell::plain(&plugin.id),
            Cell::new(label, terminal_ui::state_paint(label)),
            Cell::new(
                terminal_ui::load_label(&crate::releases::plain_text(&plugin.kind)),
                Paint::Dim,
            ),
            Cell::new(terminal_ui::format_micros(plugin.load_us), Paint::Accent),
        ];
        if reasons {
            cells.push(Cell::new(
                shown_reason(plugin).unwrap_or_default(),
                Paint::Err,
            ));
        }
        table.row(Some(terminal_ui::state_mark(label, style.utf8)), cells);
    }
    let mut lines = terminal_ui::title_lines("plugins", &meta, style);
    lines.extend(table.render(style));
    lines
}

/// A recorded reason worth a column. Unloaded and undeclared plugins carry the same note on
/// every row; the state already says it.
fn shown_reason(plugin: &LivePlugin) -> Option<String> {
    if plugin.reason.is_empty() || matches!(plugin.state.as_str(), "unloaded" | "undeclared") {
        None
    } else {
        Some(crate::releases::plain_text(&plugin.reason))
    }
}

fn static_plugins(
    installed: &[Installed],
    selected: Option<&str>,
    style: &terminal_ui::Style,
) -> Vec<String> {
    use terminal_ui::{Cell, Paint};

    if installed.is_empty() {
        return vec![style.paint("no plugins", Paint::Dim)];
    }
    let meta = format!(
        "{} {} snapshot {} {} outside shell",
        terminal_ui::plural(installed.len(), "plugin", "plugins"),
        style.dot(),
        terminal_ui::short_id(selected.unwrap_or_default()),
        style.dot(),
    );
    let mut table = terminal_ui::Table::new(&["plugin", "state", "load"]);
    for entry in installed {
        let label = if entry.enabled { "enabled" } else { "disabled" };
        table.row(
            Some(terminal_ui::state_mark(label, style.utf8)),
            vec![
                Cell::plain(&entry.plugin.id),
                Cell::new(label, terminal_ui::state_paint(label)),
                Cell::new(terminal_ui::load_label(&entry.plugin.load), Paint::Dim),
            ],
        );
    }
    let mut lines = terminal_ui::title_lines("plugins", &meta, style);
    lines.extend(table.render(style));
    lines
}

pub(super) fn plugin_session(state: &Path, json: bool) -> Result<()> {
    use std::io::IsTerminal;

    let mut input = Vec::new();
    std::io::stdin()
        .take(DECLARED_MAX + 1)
        .read_to_end(&mut input)?;
    if input.len() as u64 > DECLARED_MAX {
        return Err("plugin session exceeds 256 KiB".into());
    }
    let session = plugin_session::Session::parse(&input)?;
    let selected = candidate::selected_id(state)?;
    let installed = match selected.as_deref() {
        Some(id) => catalog(&verify_generation(state, id)?),
        None => Vec::new(),
    };
    let stdout = std::io::stdout();
    let rows = installed.iter().map(|entry| {
        (
            entry.plugin.id.as_str(),
            entry.enabled,
            entry.plugin.load.as_str(),
        )
    });
    if json {
        return session.write_json(&mut stdout.lock(), selected.as_deref(), rows);
    }
    let terminal = stdout.is_terminal();
    let color = crate::terminal_ui::color(terminal);
    session.write(
        &mut stdout.lock(),
        selected.as_deref(),
        rows,
        crate::terminal_ui::width(terminal, libc::STDOUT_FILENO),
        color,
    )
}

/// `binit inspect ID`: where the plugin comes from, then how it loads, what it needs and, from a
/// shell, the names it owns there.
pub(super) fn inspect(state: &Path, id: &str, live: bool) -> Result<()> {
    let live = if live { Some(Live::read()?) } else { None };
    let generation = pointer(state, "current")?;
    let lock = verify_generation(state, &generation)?;
    let catalog = catalog(&lock);
    let entry = catalog
        .iter()
        .find(|entry| entry.plugin.id == id)
        .ok_or_else(|| format!("plugin not installed: {id}"))?;
    let style = terminal_ui::Style::stdout();
    for line in inspect_lines(entry, &lock, live.as_ref(), &style)? {
        println!("{line}");
    }
    Ok(())
}

fn inspect_lines(
    entry: &Installed,
    lock: &Lock,
    live: Option<&Live>,
    style: &terminal_ui::Style,
) -> Result<Vec<String>> {
    use terminal_ui::{Node, Paint};

    let id = entry.plugin.id.as_str();
    let file = format!("plugins/{id}/{}", entry.plugin.entry);
    let digest = lock
        .files
        .get(&file)
        .ok_or("plugin entry is missing from the lock")?;
    let color = style.color;
    let shell_state = live.map(|live| live.plugin(id).map_or("", |plugin| plugin.state.as_str()));
    let state_word = match shell_state {
        Some(state) => terminal_ui::badge(state_label(state), color),
        None if entry.enabled => terminal_ui::ok("enabled", color),
        None => terminal_ui::dim("disabled", color),
    };
    let mut lines = vec![format!(
        "{}  {} {} {}",
        terminal_ui::bold(id, color),
        state_word,
        terminal_ui::dim(style.dot(), color),
        terminal_ui::dim(terminal_ui::load_label(&entry.plugin.load), color)
    )];
    let mut rows: Vec<(&str, String)> = Vec::new();
    let source = match (&entry.origin, entry.source.as_deref()) {
        (Some(origin), _) => origin.url.clone(),
        (None, Some(path)) => crate::releases::plain_text(&path.to_string_lossy()),
        (None, None) => "local snapshot".to_owned(),
    };
    rows.push(("source", source));
    rows.push((
        "entry",
        format!(
            "{}  {}",
            entry.plugin.entry,
            terminal_ui::dim(terminal_ui::short_id(digest), color)
        ),
    ));
    if !entry.plugin.commands.is_empty() {
        rows.push(("commands", entry.plugin.commands.join(", ")));
    }
    if !entry.plugin.requires.is_empty() {
        rows.push((
            "requires",
            terminal_ui::accent(&entry.plugin.requires.join(", "), color),
        ));
    }
    if !entry.plugin.depends.is_empty() {
        rows.push(("depends", entry.plugin.depends.join(", ")));
    }
    if !entry.plugin.bin.is_empty() {
        let programs = entry
            .plugin
            .bin
            .iter()
            .filter_map(|item| item.rsplit_once(':'))
            .map(|(path, name)| {
                crate::releases::plain_text(&format!(
                    "{name} ({})",
                    path.strip_prefix("files/").unwrap_or(path)
                ))
            })
            .collect::<Vec<_>>();
        rows.push((
            "programs",
            format!(
                "{}{}",
                programs.join(", "),
                if entry.enabled { "" } else { " (disabled)" }
            ),
        ));
    }
    if let Some(origin) = &entry.origin {
        rows.push((
            "branch",
            crate::releases::plain_text(origin.ver.as_deref().unwrap_or("default")),
        ));
        rows.push((
            "pin",
            terminal_ui::accent(terminal_ui::short_id(&origin.commit), color),
        ));
    }
    if let Some(asset) = &entry.asset {
        rows.push(("remote", asset.url.clone()));
        rows.push((
            "digest",
            terminal_ui::accent(terminal_ui::short_id(&asset.sha256), color),
        ));
        rows.push(("format", asset.format.clone()));
    }
    lines.extend(terminal_ui::kv_block_at(&rows, 8, style));

    let outside = style.paint("outside shell", Paint::Dim);
    let mut load = vec![Node::leaf(
        "mode",
        terminal_ui::load_label(&entry.plugin.load),
        Paint::Plain,
    )];
    if let Some(trigger) = trigger(&entry.plugin) {
        load.push(Node::leaf("trigger", trigger, Paint::Plain));
    }
    match (live, live.and_then(|live| live.plugin(id))) {
        (Some(live), Some(plugin)) => {
            let label = state_label(&plugin.state);
            load.push(Node::leaf("state", label, terminal_ui::state_paint(label)));
            if let Some(reason) = shown_reason(plugin) {
                load.push(Node::leaf("reason", reason, Paint::Err));
            }
            load.push(Node::leaf(
                "time",
                terminal_ui::format_micros(plugin.load_us),
                Paint::Accent,
            ));
            let calls: u64 = live.detail("calls").parse().unwrap_or(0);
            if calls > 0 {
                let hook_us = live.detail("hook_us").parse().unwrap_or(0);
                load.push(Node::leaf(
                    "hooks",
                    format!(
                        "{} in {}",
                        terminal_ui::format_micros(hook_us),
                        terminal_ui::plural(calls as usize, "call", "calls")
                    ),
                    Paint::Accent,
                ));
            }
            if let Some(schedule) = schedule(live).filter(|_| plugin.state == "pending") {
                load.push(Node::leaf("schedule", schedule, Paint::Warn));
            }
        }
        (Some(_), None) => load.push(Node::leaf("state", "not in this shell", Paint::Dim)),
        (None, _) => load.push(Node::leaf("state", outside.clone(), Paint::Plain)),
    }
    push_tree(&mut lines, "load", &load, style);

    let mut needs = Vec::new();
    let requires: Vec<Node> = entry
        .plugin
        .requires
        .iter()
        .map(|name| {
            let found = resolve(name, live);
            let (shown, paint) = if found.is_empty() {
                ("missing".to_owned(), Paint::Err)
            } else {
                (found, Paint::Plain)
            };
            Node::leaf(crate::releases::plain_text(name), shown, paint)
        })
        .collect();
    if !requires.is_empty() {
        needs.push(Node {
            label: "requires".into(),
            children: requires,
            ..Node::default()
        });
    }
    let depends: Vec<Node> = entry
        .plugin
        .depends
        .iter()
        .map(|name| {
            let state = dependency_state(name, live, lock);
            Node::leaf(name.clone(), state, terminal_ui::state_paint(state))
        })
        .collect();
    if !depends.is_empty() {
        needs.push(Node {
            label: "depends".into(),
            children: depends,
            ..Node::default()
        });
    }
    if !needs.is_empty() {
        push_tree(&mut lines, "needs", &needs, style);
    }

    let mut owns = Vec::new();
    let mut owned = |label: &str, names: Vec<String>| {
        if !names.is_empty() {
            owns.push(Node::leaf(
                format!("{label} {}", names.len()),
                names.join(", "),
                Paint::Plain,
            ));
        }
    };
    match live {
        Some(live) if live.plugin(id).is_some() => {
            owned("functions", live.all("function"));
            owned("aliases", live.all("alias"));
            owned("completions", live.all("completion"));
            owned("providers", live.all("provider"));
            owned("segments", live.all("segment"));
            owned("hooks", live.all("hook"));
            let mut callbacks = live.all("before");
            callbacks.extend(live.all("after"));
            owned(
                "callbacks",
                callbacks
                    .iter()
                    .flat_map(|list| list.split(','))
                    .filter(|name| !name.is_empty())
                    .map(str::to_owned)
                    .collect(),
            );
        }
        _ => {
            owned("completions", entry.plugin.completions.clone());
            owns.push(Node::leaf("names", outside, Paint::Plain));
        }
    }
    if owns.is_empty() {
        owns.push(Node::leaf("names", "none", Paint::Dim));
    }
    push_tree(&mut lines, "owns", &owns, style);
    Ok(lines)
}

/// `binit why ID`: short facts on why a plugin is in its state, and the command that acts on it.
pub(super) fn why(state: &Path, id: &str, live: bool) -> Result<()> {
    let live = if live { Some(Live::read()?) } else { None };
    let generation = pointer(state, "current")?;
    let lock = verify_generation(state, &generation)?;
    let catalog = catalog(&lock);
    let entry = catalog
        .iter()
        .find(|entry| entry.plugin.id == id)
        .ok_or_else(|| format!("plugin not installed: {id}"))?;
    for line in why_lines(entry, &lock, live.as_ref(), &terminal_ui::Style::stdout()) {
        println!("{line}");
    }
    Ok(())
}

fn why_lines(
    entry: &Installed,
    lock: &Lock,
    live: Option<&Live>,
    style: &terminal_ui::Style,
) -> Vec<String> {
    use terminal_ui::Paint;

    let id = entry.plugin.id.as_str();
    let plugin = live.and_then(|live| live.plugin(id));
    let state = match (live, plugin) {
        (Some(_), Some(plugin)) => state_label(&plugin.state),
        _ if !entry.enabled => "disabled",
        (Some(_), None) => "absent",
        (None, _) => "enabled",
    };
    let mut rows: Vec<(&str, String)> = Vec::new();
    if live.is_none() {
        rows.push(("shell", style.paint("outside shell", Paint::Dim)));
    }
    rows.push(("state", terminal_ui::badge(state, style.color)));
    if let Some(reason) = plugin.and_then(shown_reason) {
        rows.push(("reason", reason));
    }
    let mode = terminal_ui::load_label(&entry.plugin.load);
    rows.push((
        "trigger",
        match trigger(&entry.plugin) {
            Some(detail) => format!("{mode}, {detail}"),
            None => mode.to_owned(),
        },
    ));
    if !entry.plugin.when.is_empty() {
        let defined = match live {
            Some(live) if plugin.is_some() => {
                if live.detail("when_defined").is_empty() {
                    "  not defined"
                } else {
                    "  defined"
                }
            }
            _ => "",
        };
        rows.push((
            "when",
            format!(
                "{}{defined}",
                crate::releases::plain_text(&entry.plugin.when)
            ),
        ));
    }
    let aligned =
        |rows: &mut Vec<(&str, String)>, label: &'static str, items: Vec<(String, String)>| {
            let width = items
                .iter()
                .map(|(name, _)| name.chars().count())
                .max()
                .unwrap_or(0);
            for (number, (name, value)) in items.into_iter().enumerate() {
                let padding = " ".repeat(width - name.chars().count());
                rows.push((
                    if number == 0 { label } else { "" },
                    format!("{name}{padding}  {value}"),
                ));
            }
        };
    let requires = entry
        .plugin
        .requires
        .iter()
        .map(|name| {
            let found = resolve(name, live);
            let value = if found.is_empty() {
                terminal_ui::badge("missing", style.color)
            } else {
                found
            };
            (crate::releases::plain_text(name), value)
        })
        .collect();
    aligned(&mut rows, "requires", requires);
    let depends = entry
        .plugin
        .depends
        .iter()
        .map(|name| {
            let state = dependency_state(name, live, lock);
            (name.clone(), terminal_ui::badge(state, style.color))
        })
        .collect();
    aligned(&mut rows, "depends", depends);
    if let Some(next) = next_step(entry, plugin, live.is_some()) {
        rows.push(("next", style.paint(&next, Paint::Bold)));
    }
    let mut lines = vec![style.paint(id, Paint::Bold)];
    lines.extend(terminal_ui::kv_block_at(&rows, 8, style));
    lines
}

/// The one command that moves a plugin on from its state.
fn next_step(entry: &Installed, plugin: Option<&LivePlugin>, live: bool) -> Option<String> {
    let id = &entry.plugin.id;
    if !entry.enabled {
        return Some(format!("binit enable {id}"));
    }
    if !live {
        return Some(format!("binit inspect {id}"));
    }
    let Some(plugin) = plugin else {
        // Plugins selected after this shell started load in a new one.
        return Some("exec bash".to_owned());
    };
    match plugin.state.as_str() {
        "loaded" => Some(format!("binit report {id}")),
        "pending" | "unloaded" => Some(format!("binit load {id}")),
        "undeclared" => Some("binit sync".to_owned()),
        "unavailable" => match plugin.reason.strip_prefix("dependency unavailable: ") {
            Some(dependency) if valid_name(dependency) => Some(format!("binit why {dependency}")),
            // A missing command is found by a shell started after it is installed.
            _ => Some("exec bash".to_owned()),
        },
        "failed" | "blocked" => Some(format!("binit report {id}")),
        _ => None,
    }
}

fn push_tree(
    lines: &mut Vec<String>,
    title: &str,
    nodes: &[terminal_ui::Node],
    style: &terminal_ui::Style,
) {
    lines.push(terminal_ui::section(title, style.color));
    lines.extend(terminal_ui::tree(nodes, style));
}

/// What starts a plugin's load beyond its mode: an event, a delay, a condition, watched files.
fn trigger(plugin: &Plugin) -> Option<String> {
    let mut parts = Vec::new();
    if !plugin.event.is_empty() {
        parts.push(format!("event {}", plugin.event));
    }
    if plugin.load == "timed" || plugin.delay_ms > 0 {
        parts.push(format!("after {} ms", plugin.delay_ms));
    }
    if !plugin.when.is_empty() {
        parts.push(format!("when {}", plugin.when));
    }
    if !plugin.watch.is_empty() {
        parts.push(format!("watch {}", plugin.watch.join(", ")));
    }
    if !plugin.commands.is_empty() && plugin.load == "command" {
        parts.push(format!("command {}", plugin.commands.join(", ")));
    }
    if !plugin.completions.is_empty() && plugin.load == "completion" {
        parts.push(format!("completion {}", plugin.completions.join(", ")));
    }
    (!parts.is_empty()).then(|| crate::releases::plain_text(&parts.join(", ")))
}

/// Where a waiting plugin stands in the shell's scheduler.
fn schedule(live: &Live) -> Option<String> {
    if !live.detail("queued").is_empty() {
        Some("queued for the next idle prompt".to_owned())
    } else if let Ok(due) = live.detail("due_ms").parse::<i64>() {
        Some(if due > 0 {
            format!("due in {due} ms")
        } else {
            "due at the next prompt".to_owned()
        })
    } else if !live.detail("watch_changed").is_empty() {
        Some("watched file changed".to_owned())
    } else {
        None
    }
}

/// A required command as the shell resolves it, or as `PATH` resolves it outside a shell.
pub(super) fn resolve(name: &str, live: Option<&Live>) -> String {
    if let Some((_, found)) =
        live.and_then(|live| live.resolved.iter().find(|(word, _)| word == name))
    {
        return crate::releases::plain_text(found);
    }
    std::env::var_os("PATH")
        .map(|path| {
            std::env::split_paths(&path)
                .filter(|dir| dir.is_absolute())
                .map(|dir| dir.join(name))
                .find(|candidate| crate::process::accessible_executable(candidate))
                .map(|found| crate::releases::plain_text(&found.to_string_lossy()))
                .unwrap_or_default()
        })
        .unwrap_or_default()
}

/// A dependency's state in the shell, or whether the snapshot has it enabled.
fn dependency_state(name: &str, live: Option<&Live>, lock: &Lock) -> &'static str {
    match live {
        Some(live) => live
            .plugin(name)
            .map_or("absent", |plugin| state_label(&plugin.state)),
        None => match catalog(lock).iter().find(|entry| entry.plugin.id == name) {
            Some(entry) if entry.enabled => "enabled",
            Some(_) => "disabled",
            None => "not installed",
        },
    }
}

pub(super) fn shell(state: &Path) -> Result<()> {
    use std::os::unix::process::CommandExt;
    let bash = match std::env::var_os("BINIT_BASH") {
        Some(value) if Path::new(&value).is_absolute() => value,
        Some(_) => return Err("BINIT_BASH must be an absolute executable path".into()),
        None => "bash".into(),
    };
    if std::env::var_os("BINIT_SAFE").is_some_and(|value| value == "1") {
        return Err(std::process::Command::new(&bash)
            .args(["--noprofile", "--norc", "-i"])
            .exec()
            .into());
    }
    let id = pointer(state, "current")?;
    let lock = verify_generation(state, &id)?;
    let init = fs::canonicalize(state.join("generations").join(id).join("init.bash"))?;
    let declarations: Vec<_> = lock
        .catalog
        .iter()
        .filter(|entry| entry.enabled && !entry.declaration.is_empty())
        .map(|entry| entry.declaration.as_slice())
        .collect();
    let mut command = std::process::Command::new(&bash);
    command.args(["--noprofile", "--rcfile"]);
    if declarations.is_empty() {
        return Err(command.arg(init).arg("-i").exec().into());
    }
    let startup = isolated_shell_startup(&init, &declarations)?;
    Err(command
        .arg(format!("/proc/self/fd/{}", startup.as_raw_fd()))
        .arg("-i")
        .exec()
        .into())
}

fn isolated_shell_startup(init: &Path, declarations: &[&[String]]) -> Result<fs::File> {
    use std::io::{Seek, SeekFrom};
    use std::os::fd::FromRawFd;

    let descriptor = unsafe {
        libc::memfd_create(
            c"binit-shell".as_ptr(),
            libc::MFD_CLOEXEC | libc::MFD_ALLOW_SEALING,
        )
    };
    if descriptor < 0 {
        return Err(std::io::Error::last_os_error().into());
    }
    let mut file = unsafe { fs::File::from_raw_fd(descriptor) };
    let init = quote(init.to_str().ok_or("initialization path must be UTF-8")?);
    // Bash opens the rc path before sourcing it. Close the inherited descriptor
    // before any plugin or user command can keep it open in a child.
    writeln!(file, "exec {descriptor}<&-\nsource {init} || return")?;
    for line in declarations {
        write!(file, "__binit_plugin_line")?;
        for arg in *line {
            write!(file, " {}", quote(arg))?;
        }
        writeln!(file)?;
    }
    file.seek(SeekFrom::Start(0))?;
    let seals = libc::F_SEAL_SEAL | libc::F_SEAL_SHRINK | libc::F_SEAL_GROW | libc::F_SEAL_WRITE;
    if unsafe { libc::fcntl(descriptor, libc::F_ADD_SEALS, seals) } < 0
        || unsafe { libc::fcntl(descriptor, libc::F_SETFD, 0) } < 0
    {
        return Err(std::io::Error::last_os_error().into());
    }
    Ok(file)
}

pub(super) fn apply(state: &Path) -> Result<()> {
    let _guard = MutationGuard::acquire(state)?;
    let plan = current(state)?;
    let generation = publish(plan.catalog, plan.packages, state)?;
    println!(
        "{}",
        terminal_ui::ready_line("applied", &generation, terminal_ui::stdout_color())
    );
    Ok(())
}

const DECLARED_MAX: u64 = 256 * 1024;
const DECLARED_LINES: usize = 64;
const DECLARED_ARGUMENTS: usize = 16;

/// Parses records of an argument count followed by that many arguments, each
/// terminated by NUL.
fn parse_declared(bytes: &[u8]) -> Result<Vec<Vec<String>>> {
    let text = std::str::from_utf8(bytes).map_err(|_| "declared plugin lines must be UTF-8")?;
    if text.is_empty() {
        return Ok(Vec::new());
    }
    let body = text
        .strip_suffix('\0')
        .ok_or("declared plugin lines are truncated")?;
    let mut fields = body.split('\0');
    let mut lines = Vec::new();
    while let Some(count) = fields.next() {
        if count.is_empty() || count.len() > 2 || !count.bytes().all(|b| b.is_ascii_digit()) {
            return Err("declared plugin lines are malformed".into());
        }
        let count: usize = count.parse()?;
        if count == 0 || count > DECLARED_ARGUMENTS || lines.len() == DECLARED_LINES {
            return Err("declared plugin lines exceed 64 lines or 16 arguments".into());
        }
        let mut line = Vec::with_capacity(count);
        for _ in 0..count {
            line.push(
                fields
                    .next()
                    .ok_or("declared plugin lines are truncated")?
                    .to_owned(),
            );
        }
        lines.push(line);
    }
    Ok(lines)
}

fn read_declared(state: &Path) -> Result<Vec<Vec<String>>> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(state.join("declared"))
        .map_err(|error| -> Box<dyn std::error::Error> {
            if error.kind() == std::io::ErrorKind::NotFound {
                "no declared plugin lines; run binit sync inside a shell that sourced binit init"
                    .into()
            } else {
                error.into()
            }
        })?;
    let metadata = file.metadata()?;
    if !metadata.is_file()
        || metadata.uid() != unsafe { libc::geteuid() }
        || metadata.permissions().mode() & 0o077 != 0
    {
        return Err("declared list must be a private regular file owned by you".into());
    }
    if metadata.len() > DECLARED_MAX {
        return Err("declared list exceeds 256 KiB".into());
    }
    let mut bytes = Vec::new();
    file.take(DECLARED_MAX + 1).read_to_end(&mut bytes)?;
    if bytes.len() as u64 > DECLARED_MAX {
        return Err("declared list exceeds 256 KiB".into());
    }
    parse_declared(&bytes)
}

/// Reads the list a shell sends on standard input and checks it, so neither
/// `declare` nor `sync` stores a record this binary would refuse.
fn declared_input() -> Result<Vec<u8>> {
    let mut bytes = Vec::new();
    std::io::stdin()
        .take(DECLARED_MAX + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() as u64 > DECLARED_MAX {
        return Err("declared list exceeds 256 KiB".into());
    }
    parse_declared(&bytes)?;
    Ok(bytes)
}

pub(super) fn declare(state: &Path) -> Result<()> {
    atomic_write(&state.join("declared"), &declared_input()?)
}

fn kept_git_pin(
    old: &[Installed],
    argv: &[String],
    remote: &git::Remote,
    ver: &Option<String>,
) -> Option<String> {
    let wanted = argv[1..]
        .iter()
        .find_map(|arg| arg.strip_prefix("id="))
        .unwrap_or(&remote.name);
    old.iter().find_map(|entry| {
        let origin = entry.origin.as_ref()?;
        (entry.plugin.id == wanted
            && git::normalize(&origin.url) == git::normalize(&remote.url)
            && &origin.ver == ver)
            .then(|| origin.commit.clone())
    })
}

/// With `from_shell`, the invoking shell sends its lines on standard input and
/// they are recorded under the mutation lock, so another shell writing its own
/// list meanwhile cannot change what this sync publishes.
pub(super) fn sync_with_jobs(
    state: &Path,
    jobs: usize,
    from_shell: bool,
    stage: bool,
) -> Result<()> {
    let input = if from_shell {
        Some(declared_input()?)
    } else {
        None
    };
    let _guard = MutationGuard::acquire(state)?;
    let base = if stage {
        candidate::selected_id(state)?
    } else {
        None
    };
    git::clean_leftovers(state);
    let lines = match input {
        Some(bytes) => {
            if !stage {
                atomic_write(&state.join("declared"), &bytes)?;
            }
            parse_declared(&bytes)?
        }
        None => read_declared(state)?,
    };
    let mut plan = current(state)?;
    let previous = plan.packages.clone();
    let old: Vec<Installed> = plan
        .catalog
        .iter()
        .filter(|e| !e.declaration.is_empty())
        .cloned()
        .collect();
    let mut requests = Vec::new();
    for (row_index, argv) in lines.iter().enumerate() {
        package::check_keys(argv)?;
        if remote::is_source(&argv[0])
            || old
                .iter()
                .any(|entry| entry.origin.is_some() && entry.declaration == *argv)
        {
            continue;
        }
        let Some(remote) =
            git::parse_source(&argv[0]).map_err(|error| git::line_error(&argv[0], error))?
        else {
            continue;
        };
        let ver = git::line_ver(argv).map_err(|error| git::line_error(&argv[0], error))?;
        let kept = kept_git_pin(&old, argv, &remote, &ver);
        let refresh = kept.is_none() && !ver.as_deref().is_some_and(git::valid_commit);
        requests.push(PrefetchRequest {
            source: argv[0].clone(),
            refresh,
            ver,
            kept_pin: kept,
            row_index,
        });
    }
    let row_names = lines.iter().map(|argv| line_display_name(argv)).collect();
    let (progress, mirrors) = start_prefetch_session(
        state,
        progress::FetchAction::Sync,
        row_names,
        requests,
        jobs,
    )?;
    let drew_rows = progress.is_some();
    for entry in &old {
        let prefix = format!("plugins/{}/", entry.plugin.id);
        plan.packages.retain(|name, _| !name.starts_with(&prefix));
    }
    plan.catalog.retain(|entry| entry.declaration.is_empty());
    let loop_result = (|| -> Result<()> {
        for (row_index, argv) in lines.iter().enumerate() {
            let reporter = progress.as_ref().map(|ui| ui.reporter(row_index));
            let record_fail = |error| fail_row(reporter.as_ref(), error);
            package::check_keys(argv).map_err(&record_fail)?;
            let keys = package::line_keys(argv).map_err(&record_fail)?;
            let same_source = old.iter().any(|entry| {
                entry.declaration.first() == argv.first()
                    && package::line_keys(&entry.declaration).is_ok_and(|previous| {
                        ["id", "ver", "sha256", "asset", "format"]
                            .iter()
                            .all(|key| previous.get(key) == keys.get(key))
                    })
            });
            let event = if same_source { None } else { Some("atclone") };
            if remote::is_source(&argv[0])
                || (argv.iter().any(|arg| arg.starts_with("atclone="))
                    && old.iter().any(|entry| entry.declaration == *argv))
            {
                if let Some(entry) = old.iter().find(|entry| entry.declaration == *argv) {
                    if plan
                        .catalog
                        .iter()
                        .any(|item| item.plugin.id == entry.plugin.id)
                    {
                        return Err(record_fail(
                            format!("plugin id is already in use: {}", entry.plugin.id).into(),
                        ));
                    }
                    let prefix = format!("plugins/{}/", entry.plugin.id);
                    plan.packages.extend(
                        previous
                            .iter()
                            .filter(|(name, _)| name.starts_with(&prefix))
                            .map(|(name, bytes)| (name.clone(), bytes.clone())),
                    );
                    if let Some(row) = &reporter {
                        let pin = entry
                            .asset
                            .as_ref()
                            .map(|asset| terminal_ui::short_id(&asset.sha256).to_owned())
                            .or_else(|| {
                                entry
                                    .origin
                                    .as_ref()
                                    .map(|origin| terminal_ui::short_id(&origin.commit).to_owned())
                            })
                            .or_else(|| Some("local".to_owned()));
                        row.finish(pin, Some("unchanged".to_owned()), false);
                    }
                    plan.catalog.push(entry.clone());
                } else {
                    if let Some(row) = &reporter {
                        row.snapshotting();
                    }
                    let (entry, files) = if remote::is_source(&argv[0]) {
                        remote_package(state, argv, event, progress.as_ref(), reporter.as_ref())
                            .map_err(&record_fail)?
                    } else {
                        line_package(state, argv, event, progress.as_ref(), reporter.as_ref())
                            .map_err(&record_fail)?
                    };
                    if plan
                        .catalog
                        .iter()
                        .any(|item| item.plugin.id == entry.plugin.id)
                    {
                        return Err(record_fail(
                            format!("plugin id is already in use: {}", entry.plugin.id).into(),
                        ));
                    }
                    if let Some(row) = &reporter {
                        let pin = entry
                            .asset
                            .as_ref()
                            .map(|asset| terminal_ui::short_id(&asset.sha256).to_owned())
                            .or_else(|| Some("local".to_owned()));
                        row.finish(pin, Some("synced".to_owned()), true);
                    }
                    plan.catalog.push(entry);
                    plan.packages.extend(files);
                }
                continue;
            }
            let wrap = |error: Box<dyn std::error::Error>| -> Box<dyn std::error::Error> {
                record_fail(git::line_error(&argv[0], error))
            };
            let (item, files, row_pin, row_status, row_changed) =
                match git::parse_source(&argv[0]).map_err(&wrap)? {
                    None => {
                        if let Some(row) = &reporter {
                            row.snapshotting();
                        }
                        let (item, files) =
                            line_package(state, argv, event, progress.as_ref(), reporter.as_ref())
                                .map_err(&wrap)?;
                        let prefix = format!("plugins/{}/", item.plugin.id);
                        let unchanged = old.iter().any(|entry| {
                            *entry == item
                                && previous
                                    .range(prefix.clone()..)
                                    .take_while(|(name, _)| name.starts_with(&prefix))
                                    .eq(&files)
                        });
                        let status = if unchanged { "unchanged" } else { "synced" };
                        (
                            item,
                            files,
                            Some("local".to_owned()),
                            Some(status.to_owned()),
                            !unchanged,
                        )
                    }
                    // A line that is already synced keeps its pin and its snapshot.
                    Some(remote) => match old
                        .iter()
                        .find(|entry| entry.origin.is_some() && entry.declaration == *argv)
                    {
                        Some(entry) => {
                            let prefix = format!("plugins/{}/", entry.plugin.id);
                            let files = previous
                                .iter()
                                .filter(|(name, _)| name.starts_with(&prefix))
                                .map(|(name, bytes)| (name.clone(), bytes.clone()))
                                .collect();
                            let pin = entry
                                .origin
                                .as_ref()
                                .map(|origin| terminal_ui::short_id(&origin.commit).to_owned());
                            (
                                entry.clone(),
                                files,
                                pin,
                                Some("unchanged".to_owned()),
                                false,
                            )
                        }
                        None => {
                            package::check_keys(argv).map_err(&wrap)?;
                            let ver = git::line_ver(argv).map_err(&wrap)?;
                            // A line keeps its commit while its id, source and ver stay
                            // the same. Any other change is a new choice and resolves
                            // the current commit.
                            let kept = kept_git_pin(&old, argv, &remote, &ver);
                            let (mirror, fresh) = mirrors
                                .get(&git::normalize(&remote.url))
                                .ok_or("missing prepared mirror")?;
                            let commit = match kept {
                                Some(commit) => commit,
                                None => git::pin(mirror, &remote.url, ver.as_deref(), *fresh)
                                    .map_err(&wrap)?,
                            };
                            if let Some(row) = &reporter {
                                row.snapshotting();
                            }
                            let (item, files) = git_package(
                                state,
                                argv,
                                &remote,
                                mirror,
                                &commit,
                                event,
                                progress.as_ref(),
                                reporter.as_ref(),
                            )
                            .map_err(&wrap)?;
                            (
                                item,
                                files,
                                Some(terminal_ui::short_id(&commit).to_owned()),
                                None,
                                false,
                            )
                        }
                    },
                };
            let id = &item.plugin.id;
            if plan.catalog.iter().any(|entry| entry.plugin.id == *id) {
                return Err(record_fail(
                    format!(
                        "plugin line {}: id {id} is already in use; add id=NAME",
                        git::redact(&argv[0])
                    )
                    .into(),
                ));
            }
            if let Some(row) = &reporter {
                row.finish(row_pin, row_status, row_changed);
            }
            plan.catalog.push(item);
            plan.packages.extend(files);
        }
        Ok(())
    })();
    if let Some(progress) = progress {
        progress.finish();
    }
    loop_result?;
    if stage {
        return stage_plan(state, plan, base);
    }
    let previous = pointer(state, "current").ok();
    let generation = publish(plan.catalog, plan.packages, state)?;
    // Silent when new shells get the generation they already had.
    if previous.as_deref() == Some(generation.as_str()) {
        return Ok(());
    }
    println!(
        "{}",
        terminal_ui::summary_line(
            &format!(
                "synced {}",
                terminal_ui::plural(lines.len(), "plugin", "plugins")
            ),
            &generation,
            drew_rows
        )
    );
    Ok(())
}

/// The bytes a shell may send about itself; a plugin's owned names fit many times over.
const LIVE_MAX: u64 = 1024 * 1024;

/// One plugin as the running shell sees it.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub(super) struct LivePlugin {
    pub(super) id: String,
    pub(super) state: String,
    pub(super) kind: String,
    pub(super) reason: String,
    pub(super) load_us: u64,
}

/// What `__binit_live_stream` in runtime/core.bash reports: the shell, every plugin's state, and
/// for one asked-about plugin its triggers, requirements and owned names. Records are a tag and
/// a fixed number of fields, each ended by NUL.
#[derive(Debug, Default)]
pub(super) struct Live {
    pub(super) bash: String,
    pub(super) generation: String,
    pub(super) editor: String,
    pub(super) plugins: Vec<LivePlugin>,
    pub(super) details: Vec<(String, String)>,
    /// Each requirement of the asked-about plugin and what the shell resolves it to: a path, a
    /// kind such as `function`, or nothing when it is missing.
    pub(super) resolved: Vec<(String, String)>,
}

impl Live {
    pub(super) fn read() -> Result<Self> {
        let mut input = Vec::new();
        std::io::stdin()
            .take(LIVE_MAX + 1)
            .read_to_end(&mut input)?;
        if input.len() as u64 > LIVE_MAX {
            return Err("shell state exceeds 1 MiB".into());
        }
        Self::parse(&input)
    }

    pub(super) fn parse(bytes: &[u8]) -> Result<Self> {
        let text = std::str::from_utf8(bytes).map_err(|_| "shell state must be UTF-8")?;
        let mut fields = text
            .strip_suffix('\0')
            .ok_or("incomplete shell state")?
            .split('\0');
        let mut live = Live::default();
        while let Some(tag) = fields.next() {
            let mut next = |limit: usize| -> Result<String> {
                let field = fields.next().ok_or("incomplete shell state record")?;
                if field.len() > limit {
                    return Err("shell state field too long".into());
                }
                Ok(field.to_owned())
            };
            match tag {
                "shell" => {
                    live.bash = next(64)?;
                    live.generation = next(64)?;
                    live.editor = next(16)?;
                    if !valid_digest(&live.generation) {
                        return Err("invalid shell generation".into());
                    }
                }
                "plugin" => {
                    let plugin = LivePlugin {
                        id: next(64)?,
                        state: next(32)?,
                        kind: next(32)?,
                        reason: next(1024)?,
                        load_us: next(20)?.parse().unwrap_or(0),
                    };
                    if !valid_name(&plugin.id) {
                        return Err("invalid plugin in shell state".into());
                    }
                    if live.plugin(&plugin.id).is_some() {
                        return Err("duplicate plugin in shell state".into());
                    }
                    live.plugins.push(plugin);
                }
                "detail" => {
                    let key = next(32)?;
                    let value = next(64 * 1024)?;
                    live.details.push((key, value));
                }
                "resolve" => {
                    let name = next(256)?;
                    let path = next(4096)?;
                    live.resolved.push((name, path));
                }
                _ => return Err("invalid shell state record".into()),
            }
        }
        if live.generation.is_empty() {
            return Err("shell state has no generation".into());
        }
        Ok(live)
    }

    pub(super) fn plugin(&self, id: &str) -> Option<&LivePlugin> {
        self.plugins.iter().find(|plugin| plugin.id == id)
    }

    pub(super) fn detail(&self, key: &str) -> &str {
        self.details
            .iter()
            .find(|(name, _)| name == key)
            .map_or("", |(_, value)| value.as_str())
    }

    pub(super) fn all(&self, key: &str) -> Vec<String> {
        let mut values: Vec<String> = self
            .details
            .iter()
            .filter(|(name, _)| name == key)
            .map(|(_, value)| crate::releases::plain_text(value))
            .collect();
        values.sort();
        values
    }
}

/// The word a table shows for a shell state; `pending` reads as `waiting`, as in
/// `plugins --session`.
pub(super) fn state_label(state: &str) -> &'static str {
    match state {
        "" => "absent",
        "loaded" => "loaded",
        "loading" => "loading",
        "pending" => "waiting",
        "failed" => "failed",
        "unavailable" => "unavailable",
        "blocked" => "blocked",
        "disabled" => "disabled",
        "undeclared" => "undeclared",
        "unloaded" => "unloaded",
        "checking" => "checking",
        _ => "unknown",
    }
}

#[cfg(test)]
mod live_tests {
    use super::*;

    fn stream(fields: &[&str]) -> Vec<u8> {
        let mut bytes = Vec::new();
        for field in fields {
            bytes.extend_from_slice(field.as_bytes());
            bytes.push(0);
        }
        bytes
    }

    #[test]
    fn parses_shell_plugins_and_details() {
        let generation = "a".repeat(64);
        let live = Live::parse(&stream(&[
            "shell",
            "5.2.37(1)-release",
            &generation,
            "on",
            "plugin",
            "git-prompt",
            "loaded",
            "prompt",
            "",
            "2707",
            "plugin",
            "nvm",
            "unavailable",
            "wait",
            "missing command: node",
            "",
            "detail",
            "function",
            "__git_ps1",
            "resolve",
            "node",
            "",
        ]))
        .unwrap();
        assert_eq!(live.bash, "5.2.37(1)-release");
        assert_eq!(live.editor, "on");
        assert_eq!(live.plugin("git-prompt").unwrap().load_us, 2707);
        assert_eq!(live.plugin("nvm").unwrap().reason, "missing command: node");
        assert_eq!(live.all("function"), ["__git_ps1"]);
        assert_eq!(live.resolved, [("node".to_owned(), String::new())]);
    }

    #[test]
    fn next_step_names_one_command_per_state() {
        let plugin: Plugin =
            toml::from_str("schema = 1\nid = 'tool'\nentry = 'plugin.bash'\nload = 'startup'\n")
                .unwrap();
        let mut entry = Installed {
            plugin,
            enabled: true,
            source: None,
            declaration: Vec::new(),
            origin: None,
            asset: None,
        };
        let live = |state: &str, reason: &str| LivePlugin {
            id: "tool".into(),
            state: state.into(),
            reason: reason.into(),
            ..LivePlugin::default()
        };
        let step = |entry: &Installed, plugin: Option<LivePlugin>, shell: bool| {
            next_step(entry, plugin.as_ref(), shell).unwrap_or_default()
        };
        assert_eq!(
            step(&entry, Some(live("loaded", "")), true),
            "binit report tool"
        );
        assert_eq!(
            step(&entry, Some(live("pending", "")), true),
            "binit load tool"
        );
        assert_eq!(
            step(&entry, Some(live("unloaded", "")), true),
            "binit load tool"
        );
        assert_eq!(
            step(&entry, Some(live("undeclared", "")), true),
            "binit sync"
        );
        assert_eq!(
            step(
                &entry,
                Some(live("unavailable", "dependency unavailable: base")),
                true
            ),
            "binit why base"
        );
        assert_eq!(
            step(
                &entry,
                Some(live("unavailable", "missing command: node")),
                true
            ),
            "exec bash"
        );
        assert_eq!(
            step(&entry, Some(live("failed", "")), true),
            "binit report tool"
        );
        assert_eq!(step(&entry, None, true), "exec bash");
        assert_eq!(step(&entry, None, false), "binit inspect tool");
        entry.enabled = false;
        assert_eq!(step(&entry, None, true), "binit enable tool");
    }

    #[test]
    fn rejects_malformed_streams() {
        let generation = "a".repeat(64);
        for bad in [
            stream(&["shell", "5.2", "short", "on"]),
            stream(&["shell", "5.2", &generation]),
            stream(&[
                "shell",
                "5.2",
                &generation,
                "on",
                "plugin",
                "../x",
                "loaded",
                "",
                "",
                "0",
            ]),
            stream(&["shell", "5.2", &generation, "on", "other", "x"]),
            stream(&["plugin", "a", "loaded", "", "", "0"]),
            b"shell".to_vec(),
        ] {
            assert!(
                Live::parse(&bad).is_err(),
                "{:?}",
                String::from_utf8_lossy(&bad)
            );
        }
    }
}
