use super::*;

pub(super) const MAX_RUN_REPORT_BYTES: u64 = 128 * 1024 * 1024;
const MAX_REPORT_BYTES: u64 = 16 * 1024 * 1024;

#[cfg(test)]
mod tests {
    #[test]
    fn namespace_writer_respects_remaining_budget() {
        let root = tempfile::tempdir().unwrap();
        let namespace = root.path().join("namespace.bin");
        let wrapper = include_str!("../runtime/check.bash");
        let prefix = wrapper.split("builtin printf 'setup\\n'").next().unwrap();
        let script = format!(
            "exec 3>/dev/null\n__binit_trace_fd=3\n{prefix}\n\
            declare -a __binit_ids=()\n\
            declare -A __binit_state=() __binit_reason=() __binit_owned_functions=()\n\
            for ((i=0;i<20;i++)); do __binit_ids+=(p$i); __binit_state[p$i]=loaded; __binit_reason[p$i]=reason; done\n\
            __binit_diag_emit\n"
        );
        for budget in [0, 127, 128, 256, 4096] {
            let result = std::process::Command::new(
                std::env::var("BINIT_BASH").unwrap_or_else(|_| "bash".to_owned()),
            )
            .args([
                "--noprofile",
                "--norc",
                "-c",
                &script,
                "fixture",
                "",
                "",
                "",
                "",
                "",
                "",
                "",
            ])
            .arg(&namespace)
            .arg(budget.to_string())
            .env_remove("BASH_ENV")
            .output()
            .unwrap();
            assert!(
                result.status.success(),
                "{}",
                String::from_utf8_lossy(&result.stderr)
            );
            assert!(std::fs::metadata(&namespace).unwrap().len() <= budget);
            assert_eq!(super::namespace(root.path()).complete, budget == 4096);
        }
    }

    #[test]
    fn sidecar_budget_includes_namespace_bytes() {
        let root = crate::private_tempdir();
        let data = b"BINIT_DIAG_META\x001\x001\x00\x00end\x000\x000\x001\x00";
        std::fs::write(root.path().join("namespace.bin"), data).unwrap();
        let trace = crate::trace::analyze(Default::default(), 1, root.path(), root.path());
        let summary = super::save_report(root.path(), trace, 4096).unwrap();
        let report_bytes = std::fs::metadata(root.path().join("diagnostic.json"))
            .unwrap()
            .len();
        assert_eq!(summary.bytes, report_bytes);
        assert_eq!(summary.namespace_bytes, data.len() as u64);
        let second = crate::private_tempdir();
        std::fs::write(second.path().join("namespace.bin"), data).unwrap();
        let trace = crate::trace::analyze(Default::default(), 1, second.path(), second.path());
        assert!(super::save_report(second.path(), trace, data.len() as u64 + 16).is_err());
        assert!(!second.path().join("diagnostic.json").exists());
    }

    #[test]
    fn namespace_requires_terminal_delimiter() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("namespace.bin");
        let valid = b"BINIT_DIAG_META\x001\x001\x00\x00end\x000\x000\x001\x00";
        std::fs::write(&path, valid).unwrap();
        assert!(super::namespace(root.path()).complete);
        std::fs::write(&path, &valid[..valid.len() - 1]).unwrap();
        assert!(!super::namespace(root.path()).complete);
    }
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Summary {
    pub complete: bool,
    pub sha256: String,
    pub bytes: u64,
    pub namespace_bytes: u64,
}

#[derive(Default, Serialize)]
struct Namespace {
    complete: bool,
    states: Vec<PluginState>,
    functions: BTreeMap<String, String>,
    conflicts: Vec<Conflict>,
}

#[derive(Serialize)]
struct PluginState {
    plugin: String,
    state: String,
    reason: String,
}

#[derive(Serialize)]
struct Conflict {
    plugin: String,
    symbol: String,
    existing_owner: Option<String>,
    reason: String,
}

fn valid_callback(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 256
        && name.bytes().enumerate().all(|(index, byte)| {
            byte.is_ascii_alphabetic()
                || byte == b'_'
                || (index > 0 && (byte.is_ascii_digit() || byte == b'-'))
        })
}

fn namespace(path: &Path) -> Namespace {
    let mut result = Namespace::default();
    let Ok(bytes) = read_regular_limit(&path.join("namespace.bin"), MAX_REPORT_BYTES) else {
        return result;
    };
    if !bytes.ends_with(b"\0") {
        return result;
    }
    let Ok(text) = std::str::from_utf8(&bytes) else {
        return result;
    };
    let fields: Vec<_> = text.split_terminator('\0').collect();
    if fields.len() < 8 || fields.len() % 4 != 0 || fields[..4] != ["BINIT_DIAG_META", "1", "1", ""]
    {
        return result;
    }
    let mut count = 0;
    let mut ended = false;
    for row in fields[4..].as_chunks::<4>().0 {
        if ended {
            return Namespace::default();
        }
        match row[0] {
            "state" if valid_name(row[1]) && row[2].len() <= 32 && row[3].len() <= 1024 => {
                result.states.push(PluginState {
                    plugin: row[1].into(),
                    state: row[2].into(),
                    reason: row[3].into(),
                });
                count += 1;
            }
            "function" if valid_name(row[1]) && valid_callback(row[2]) && row[3].is_empty() => {
                // Multiple claims are ambiguous and must never select a winner.
                if result
                    .functions
                    .insert(row[2].into(), row[1].into())
                    .is_some()
                {
                    return Namespace::default();
                }
                count += 1;
            }
            "end"
                if row[1].parse::<usize>().ok() == Some(count)
                    && row[2] == "0"
                    && row[3] == "1" =>
            {
                ended = true
            }
            _ => return Namespace::default(),
        }
        if count > 4096 {
            return Namespace::default();
        }
    }
    result.complete = ended;
    for state in &result.states {
        if let Some(symbol) = state.reason.strip_prefix("command already defined: ")
            && valid_callback(symbol)
        {
            result.conflicts.push(Conflict {
                plugin: state.plugin.clone(),
                symbol: symbol.into(),
                existing_owner: result.functions.get(symbol).cloned(),
                reason: state.reason.clone(),
            });
        }
    }
    result
}

pub(super) fn save_report(
    root: &Path,
    mut trace: crate::trace::Report,
    budget: u64,
) -> Result<Summary> {
    let namespace_bytes = fs::metadata(root.join("namespace.bin"))
        .map(|metadata| metadata.len())
        .unwrap_or(0);
    if namespace_bytes > MAX_REPORT_BYTES || namespace_bytes > budget {
        return Err("diagnostic namespace exceeded its retained-byte budget".into());
    }
    let namespace = namespace(root);
    let mut complete = trace.complete && namespace.complete;
    let limit = budget.saturating_sub(namespace_bytes).min(MAX_REPORT_BYTES);
    let mut value = serde_json::json!({
        "schema": 1,
        "complete": complete,
        "scope": "Instrumented Bash wall time; child-shell observations are separate and are not added to root time.",
        "trace": trace,
        "namespace": namespace,
    });
    let mut bytes = serde_json::to_vec_pretty(&value)?;
    if bytes.len() as u64 > limit {
        complete = false;
        trace.causes.clear();
        value = serde_json::json!({"schema":1,"complete":false,"error":"diagnostic report exceeded its retained-byte budget","trace":trace});
        bytes = serde_json::to_vec_pretty(&value)?;
        if bytes.len() as u64 > limit {
            return Err("diagnostic report budget exhausted".into());
        }
    }
    atomic_write(&root.join("diagnostic.json"), &bytes)?;
    Ok(Summary {
        complete,
        sha256: hash(&bytes),
        bytes: bytes.len() as u64,
        namespace_bytes,
    })
}

fn reports(root: &Path) -> Result<Vec<serde_json::Value>> {
    let directory = root.join("samples");
    if !directory.exists() {
        return Ok(Vec::new());
    }
    let mut paths = fs::read_dir(directory)?
        .map(|entry| entry.map(|entry| entry.path()))
        .collect::<std::io::Result<Vec<_>>>()?;
    paths.sort();
    let mut result = Vec::new();
    for path in paths {
        let report = path.join("diagnostic.json");
        if report.exists() {
            let bytes = read_regular_limit(&report, MAX_REPORT_BYTES)?;
            result.push(serde_json::from_slice(&bytes)?);
        }
    }
    Ok(result)
}

fn print_report(report: &serde_json::Value) {
    let color = terminal_ui::stdout_color();
    println!(
        "{}",
        terminal_ui::kv("timing", "instrumented bash wall time", 10, color)
    );
    if let Some(phases) = report["trace"]["phases"].as_array() {
        for phase in phases.iter().filter(|phase| phase["process"] == 0) {
            let wall = phase["wall_us"].as_u64().unwrap_or(0);
            let attributed = phase["attributed_us"].as_u64().unwrap_or(0);
            let opaque = wall.saturating_sub(attributed);
            let summary = format!(
                "{}  wall {}  attributed {}  opaque {}",
                phase["name"].as_str().unwrap_or("unknown"),
                terminal_ui::format_micros(wall),
                terminal_ui::format_micros(attributed),
                terminal_ui::format_micros(opaque),
            );
            println!("{}", terminal_ui::kv("phase", &summary, 10, color));
        }
    }
    println!(
        "{}",
        terminal_ui::dim(
            &format!(
                "{:>10} {:>10}  {:<16} {:<24} source",
                "self", "total", "plugin", "function"
            ),
            color
        )
    );
    if let Some(causes) = report["trace"]["causes"].as_array() {
        let mut causes = causes
            .iter()
            .filter(|cause| cause["process"] == 0)
            .collect::<Vec<_>>();
        causes.sort_by_key(|cause| std::cmp::Reverse(cause["exclusive_us"].as_u64().unwrap_or(0)));
        for cause in causes.into_iter().take(20) {
            let self_us = cause["exclusive_us"].as_u64().unwrap_or(0);
            let total_us = cause["inclusive_us"].as_u64().unwrap_or(0);
            let self_str = format!("{:>10}", terminal_ui::format_micros(self_us));
            let total_str = format!("{:>10}", terminal_ui::format_micros(total_us));
            let self_styled = if self_us >= 50_000 {
                terminal_ui::highlight(&self_str, color)
            } else {
                terminal_ui::accent(&self_str, color)
            };
            println!(
                "{self_styled} {}  {:<16} {:<24} {}:{}",
                terminal_ui::dim(&total_str, color),
                cause["plugin"].as_str().unwrap_or(terminal_ui::DASH),
                cause["function"]
                    .as_str()
                    .unwrap_or("<shell>")
                    .escape_default(),
                cause["source"].as_str().unwrap_or("").escape_default(),
                cause["line"]
            );
        }
    }
    if let Some(conflicts) = report["namespace"]["conflicts"].as_array() {
        for conflict in conflicts {
            let text = format!(
                "{} blocked by {}; existing owner {}",
                conflict["plugin"].as_str().unwrap_or("unknown"),
                conflict["symbol"].as_str().unwrap_or("unknown"),
                conflict["existing_owner"]
                    .as_str()
                    .unwrap_or("caller or unknown")
            );
            println!(
                "{}",
                terminal_ui::kv("conflict", &terminal_ui::err(&text, color), 10, color)
            );
        }
    }
}

/// One diagnostic run: the checked generation, the run's ID, its receipt and its reports.
struct Run {
    generation: String,
    id: String,
    receipt: checks::Receipt,
    reports: Vec<serde_json::Value>,
}

fn run(state: &Path, plan: &Path, trace: bool) -> Result<Run> {
    if std::env::var_os("__binit_in_check").is_some() {
        return Err("diagnostic checks cannot be nested".into());
    }
    let _guard = manager::MutationGuard::acquire(state)?;
    let state = fs::canonicalize(state)?;
    let generation = pointer(&state, "current")?;
    verify_generation(&state, &generation)?;
    let subject = checks::Subject {
        generation: generation.clone(),
        base_generation: Some(generation.clone()),
        config: None,
        manager: checks::manager_identity()?,
    };
    let parent = state.join("diagnoses");
    private_dir(&parent)?;
    let id = hash(&unique().to_le_bytes());
    let root = parent.join(&id);
    fs::DirBuilder::new().mode(0o700).create(&root)?;
    let receipt = checks::run(&subject, &state, plan, &root, trace, None)?;
    let reports = reports(&root)?;
    Ok(Run {
        generation,
        id,
        receipt,
        reports,
    })
}

pub(super) fn command(state: &Path, args: &[String]) -> Result<()> {
    let (plan, json, trace) = match args {
        [plan] => (Path::new(plan), false, true),
        [plan, option] if option == "--json" => (Path::new(plan), true, true),
        [plan, option] if option == "--no-trace" => (Path::new(plan), false, false),
        [plan, first, second]
            if (first == "--json" && second == "--no-trace")
                || (first == "--no-trace" && second == "--json") =>
        {
            (Path::new(plan), true, false)
        }
        _ => return Err("usage: binit diagnose PLAN [--json] [--no-trace]".into()),
    };
    let Run {
        generation,
        id,
        receipt,
        reports,
    } = run(state, plan, trace)?;
    if json {
        println!(
            "{}",
            serde_json::to_string_pretty(
                &serde_json::json!({"schema":1,"run":id,"passed":receipt.passed(),"receipt":receipt,"diagnostics":reports})
            )?
        );
    } else {
        let color = terminal_ui::stdout_color();
        let (glyph, verdict) = if receipt.passed() {
            (
                terminal_ui::ok(terminal_ui::OK, color),
                terminal_ui::ok("checks passed", color),
            )
        } else {
            (
                terminal_ui::err(terminal_ui::FAIL, color),
                terminal_ui::err("checks failed or evidence incomplete", color),
            )
        };
        println!(
            "{glyph} {}  {}  {}",
            terminal_ui::bold("diagnosis", color),
            verdict,
            terminal_ui::dim(
                &format!(
                    "snapshot {} {} run {}",
                    terminal_ui::short_id(&generation),
                    terminal_ui::DOT,
                    terminal_ui::short_id(&id)
                ),
                color
            )
        );
        if !trace {
            println!("{}", terminal_ui::kv("tracing", "off", 10, color));
        }
        for report in &reports {
            print_report(report);
        }
    }
    if !receipt.passed() {
        return Err(receipt.failure_reason().into());
    }
    Ok(())
}

/// One row of `binit doctor`: whether it passed, what was checked and what was found.
struct Finding {
    passed: Option<bool>,
    subject: String,
    item: String,
    detail: String,
}

impl Finding {
    fn new(passed: Option<bool>, subject: impl Into<String>, detail: impl Into<String>) -> Self {
        Self::item(passed, subject, "", detail)
    }

    fn item(
        passed: Option<bool>,
        subject: impl Into<String>,
        item: impl Into<String>,
        detail: impl Into<String>,
    ) -> Self {
        Self {
            passed,
            subject: subject.into(),
            item: item.into(),
            detail: detail.into(),
        }
    }
}

/// State directory and snapshot checks that need no plan.
fn state_findings(state: &Path) -> (Vec<Finding>, Option<Lock>) {
    let mut findings = vec![match check_private_dir(state) {
        Ok(()) => Finding::new(Some(true), "directory", "private"),
        Err(error) => Finding::new(Some(false), "directory", error.to_string()),
    }];
    let mut lock = None;
    for name in ["current", "previous"] {
        let finding = match fs::symlink_metadata(state.join(name)) {
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                Finding::new(None, name, "none")
            }
            _ => match pointer(state, name)
                .and_then(|id| verify_generation_checks(state, &id).map(|checked| (id, checked)))
            {
                Ok((id, checked)) => {
                    let detail = format!("{} verified", terminal_ui::short_id(&id));
                    if name == "current" {
                        lock = Some(checked);
                    }
                    Finding::new(Some(true), name, detail)
                }
                Err(error) => Finding::new(Some(false), name, error.to_string()),
            },
        };
        findings.push(finding);
    }
    (findings, lock)
}

/// Each enabled plugin's required commands on PATH and its dependencies in the snapshot.
fn plugin_findings(lock: &Lock) -> Vec<Finding> {
    let catalog = manager::catalog(lock);
    let mut findings = Vec::new();
    for entry in catalog.iter().filter(|entry| entry.enabled) {
        let id = &entry.plugin.id;
        for name in &entry.plugin.requires {
            let found = manager::resolve(name, None);
            let shown = releases::plain_text(name);
            findings.push(if found.is_empty() {
                Finding::item(Some(false), id, shown, "missing")
            } else {
                Finding::item(Some(true), id, shown, found)
            });
        }
        for name in &entry.plugin.depends {
            let state = match catalog.iter().find(|other| other.plugin.id == *name) {
                Some(other) if other.enabled => "enabled",
                Some(_) => "disabled",
                None => "not installed",
            };
            findings.push(Finding::item(Some(state == "enabled"), id, name, state));
        }
    }
    if findings.is_empty() {
        let enabled = catalog.iter().filter(|entry| entry.enabled).count();
        findings.push(Finding::new(
            Some(true),
            terminal_ui::plural(enabled, "plugin", "plugins"),
            "no requirements",
        ));
    }
    findings
}

/// Why one sample did not pass, in the words `failure_reason` uses, or `None` when it passed.
fn sample_problem(sample: &serde_json::Value, max_elapsed_ms: Option<f64>) -> Option<&'static str> {
    let flag = |key: &str| sample[key].as_bool().unwrap_or(false);
    let number = |key: &str| sample[key].as_i64();
    if flag("timed_out") {
        Some("timed out")
    } else if number("interrupted").unwrap_or(0) != 0 {
        Some("was interrupted")
    } else if sample["phase"] != "complete" || sample["check_return"].is_null() {
        Some("stopped before its check script finished")
    } else if number("check_return") != Some(0)
        || number("code") != Some(0)
        || !sample["signal"].is_null()
    {
        Some("returned a failure")
    } else if !flag("output_complete") {
        Some("left incomplete output capture")
    } else if !flag("generation_unchanged") {
        Some("changed its generation copy")
    } else if sample["diagnostic"]["complete"] == false {
        Some("left incomplete diagnostic evidence")
    } else if max_elapsed_ms
        .is_some_and(|limit| sample["elapsed_ms"].as_f64().unwrap_or(f64::MAX) > limit)
    {
        Some("exceeded its elapsed-time limit")
    } else {
        None
    }
}

/// One row per check of the plan: its samples and slowest time, or the first problem found.
fn check_findings(run: &Run) -> Result<Vec<Finding>> {
    let receipt = serde_json::to_value(&run.receipt)?;
    let specs = receipt["context"]["binding"]["plan"]["checks"]
        .as_array()
        .cloned()
        .unwrap_or_default();
    let samples = receipt["samples"].as_array().cloned().unwrap_or_default();
    let mut findings = Vec::new();
    for spec in &specs {
        let id = spec["id"].as_str().unwrap_or("unknown");
        let limit = spec["max_elapsed_ms"].as_f64();
        let ran: Vec<_> = samples
            .iter()
            .filter(|sample| sample["check"] == id)
            .collect();
        let problem = ran.iter().find_map(|sample| sample_problem(sample, limit));
        let expected = spec["samples"].as_u64().unwrap_or(1) as usize;
        let slowest = ran
            .iter()
            .filter_map(|sample| sample["elapsed_ms"].as_f64())
            .fold(0.0, f64::max);
        findings.push(match problem {
            Some(problem) => Finding::new(Some(false), releases::plain_text(id), problem),
            None if ran.len() < expected => {
                Finding::new(Some(false), releases::plain_text(id), "not run")
            }
            None => Finding::item(
                Some(true),
                releases::plain_text(id),
                terminal_ui::plural(ran.len(), "sample", "samples"),
                terminal_ui::format_micros((slowest * 1000.0) as u64),
            ),
        });
    }
    if !run.receipt.passed() && findings.iter().all(|finding| finding.passed == Some(true)) {
        findings.push(Finding::new(
            Some(false),
            "receipt",
            run.receipt.failure_reason(),
        ));
    }
    let mut conflicts = Vec::new();
    for report in &run.reports {
        for conflict in report["namespace"]["conflicts"]
            .as_array()
            .into_iter()
            .flatten()
        {
            conflicts.push(Finding::item(
                Some(false),
                releases::plain_text(conflict["plugin"].as_str().unwrap_or("unknown")),
                releases::plain_text(conflict["symbol"].as_str().unwrap_or("unknown")),
                format!(
                    "blocked by {}",
                    releases::plain_text(
                        conflict["existing_owner"]
                            .as_str()
                            .unwrap_or("caller or unknown")
                    )
                ),
            ));
        }
    }
    findings.extend(conflicts);
    Ok(findings)
}

fn findings_table(findings: &[Finding], style: &terminal_ui::Style) -> Vec<String> {
    use terminal_ui::{Cell, Paint};

    let mut table = terminal_ui::Table::new(&[]);
    let items = findings.iter().any(|finding| !finding.item.is_empty());
    for finding in findings {
        let word = match finding.passed {
            Some(true) => "passed",
            Some(false) => "failed",
            None => "none",
        };
        let mut cells = vec![Cell::plain(&finding.subject)];
        if items {
            cells.push(Cell::plain(&finding.item));
        }
        cells.push(Cell::new(
            &finding.detail,
            if finding.passed == Some(false) {
                Paint::Err
            } else {
                Paint::Dim
            },
        ));
        table.row(Some(terminal_ui::state_mark(word, style.utf8)), cells);
    }
    table.render(style)
}

/// `binit doctor [PLAN [--no-trace]]`: the state directory, the snapshots and each plugin's
/// requirements, then with a plan the `diagnose` checks, grouped with a mark per row.
pub(super) fn doctor(state: &Path, args: &[String]) -> Result<()> {
    let (plan, trace) = match args {
        [] => (None, true),
        [plan] => (Some(Path::new(plan)), true),
        [plan, option] if option == "--no-trace" => (Some(Path::new(plan)), false),
        _ => return Err("usage: binit doctor [PLAN [--no-trace]]".into()),
    };
    let style = terminal_ui::Style::stdout();
    let (state_rows, lock) = state_findings(state);
    let mut groups = vec![("state", state_rows)];
    if let Some(lock) = &lock {
        groups.push(("plugins", plugin_findings(lock)));
    }
    if let Some(plan) = plan {
        let run = run(state, plan, trace)?;
        groups.push(("checks", check_findings(&run)?));
    }
    let failed = groups
        .iter()
        .flat_map(|(_, findings)| findings)
        .filter(|finding| finding.passed == Some(false))
        .count();
    for (title, findings) in &groups {
        println!("{}", terminal_ui::section(title, style.color));
        for line in findings_table(findings, &style) {
            println!("{line}");
        }
    }
    if failed > 0 {
        return Err(format!(
            "doctor: {} failed",
            terminal_ui::plural(failed, "check", "checks")
        )
        .into());
    }
    Ok(())
}
