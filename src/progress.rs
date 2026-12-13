use crate::terminal_ui::{self, Glyph};
use std::fmt::Write as _;
use std::io::{self, IsTerminal, Write};
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicUsize, Ordering};
use std::sync::mpsc::{self, RecvTimeoutError};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

const SPINNER_UTF8: [&str; 10] = ["⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"];
const SPINNER_ASCII: [&str; 4] = ["|", "/", "-", "\\"];
const BAR_WIDTH: usize = 24;
const MAX_NAME_WIDTH: usize = 27;
const NARROW_THRESHOLD: usize = 60;
const INITIAL_DELAY: Duration = Duration::from_millis(150);
const FRAME_INTERVAL: Duration = Duration::from_millis(100);

static CURSOR_HIDDEN: AtomicBool = AtomicBool::new(false);
static SIGNALED: AtomicBool = AtomicBool::new(false);
/// Lines of the live frame above the cursor, for the signal handler to erase.
static DRAWN: AtomicUsize = AtomicUsize::new(0);
/// The running `FetchAction`, so the signal handler can name what stopped.
static ACTION: AtomicU8 = AtomicU8::new(0);

fn progress_enabled() -> bool {
    progress_enabled_from(
        io::stdout().is_terminal() && io::stderr().is_terminal(),
        |name| std::env::var_os(name),
    )
}

/// Live output needs a terminal on stdout and stderr that understands cursor movement.
fn progress_enabled_from(
    terminals: bool,
    read: impl Fn(&str) -> Option<std::ffi::OsString>,
) -> bool {
    !read("BINIT_PROGRESS").is_some_and(|value| value == "0")
        && terminal_ui::ansi_from(terminals, read)
}

/// What live output may use: color, non-ASCII marks and motion.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Look {
    color: bool,
    utf8: bool,
    /// `BINIT_REDUCED_MOTION`: fixed marks, no animated bar, and a redraw only on a change.
    still: bool,
}

impl Look {
    fn detect() -> Self {
        Self {
            color: terminal_ui::color(true),
            utf8: terminal_ui::utf8_locale(),
            still: terminal_ui::reduced_motion(),
        }
    }

    fn glyph(self, glyph: Glyph) -> &'static str {
        terminal_ui::glyph(glyph, self.utf8)
    }

    /// The mark of work in progress: a spinner frame, or a fixed mark when motion is reduced.
    fn working(self, frame: usize) -> &'static str {
        match (self.still, self.utf8) {
            (false, true) => SPINNER_UTF8[frame % SPINNER_UTF8.len()],
            (false, false) => SPINNER_ASCII[frame % SPINNER_ASCII.len()],
            (true, true) => "▸",
            (true, false) => ">",
        }
    }
}

#[derive(Clone, Copy)]
enum Activity {
    Sample { current: usize, total: usize },
    Phase(&'static str),
}

/// One frame of the single-line spinner, clipped to `limit` characters of text.
fn spinner_line(
    label: &str,
    activity: Option<Activity>,
    frame: usize,
    look: Look,
    limit: usize,
) -> String {
    let text = match activity {
        Some(Activity::Sample { current, total }) => format!("{label}  sample {current}/{total}"),
        Some(Activity::Phase(phase)) => format!("{label}  {phase}"),
        None => label.to_owned(),
    };
    let end = text
        .char_indices()
        .nth(limit)
        .map_or(text.len(), |(index, _)| index);
    format!(
        "{} {}",
        terminal_ui::accent(look.working(frame), look.color),
        &text[..end]
    )
}

pub(super) struct Progress {
    stop: mpsc::Sender<()>,
    thread: Option<thread::JoinHandle<()>>,
    activity: Arc<Mutex<Option<Activity>>>,
}

impl Progress {
    pub(super) fn start(label: &'static str) -> Option<Self> {
        if !progress_enabled() {
            return None;
        }
        let (stop, receive) = mpsc::channel();
        let activity = Arc::new(Mutex::new(None::<Activity>));
        let displayed = Arc::clone(&activity);
        let look = Look::detect();
        let thread = thread::Builder::new()
            .spawn(move || {
                if receive.recv_timeout(INITIAL_DELAY) != Err(RecvTimeoutError::Timeout) {
                    return;
                }
                let mut shown = String::new();
                for frame in 0usize.. {
                    let detail = displayed.lock().ok().and_then(|activity| *activity);
                    let limit = terminal_ui::width(true, libc::STDERR_FILENO).saturating_sub(3);
                    let line = spinner_line(label, detail, frame, look, limit);
                    // With reduced motion the line is drawn again only when its text changes.
                    if !(look.still && line == shown) {
                        let mut stderr = io::stderr().lock();
                        if write!(stderr, "\r\x1b[2K{line}")
                            .and_then(|()| stderr.flush())
                            .is_err()
                        {
                            break;
                        }
                        shown = line;
                    }
                    if receive.recv_timeout(FRAME_INTERVAL) != Err(RecvTimeoutError::Timeout) {
                        break;
                    }
                }
                let mut stderr = io::stderr().lock();
                let _ = stderr.write_all(b"\r\x1b[2K").and_then(|()| stderr.flush());
            })
            .ok()?;
        Some(Self {
            stop,
            thread: Some(thread),
            activity,
        })
    }

    pub(super) fn sample(&self, current: usize, total: usize) {
        if let Ok(mut activity) = self.activity.lock() {
            *activity = Some(Activity::Sample { current, total });
        }
    }

    pub(super) fn phase(&self, phase: &'static str) {
        if let Ok(mut activity) = self.activity.lock() {
            *activity = Some(Activity::Phase(phase));
        }
    }

    pub(super) fn finish(self) {
        drop(self);
    }
}

impl Drop for Progress {
    fn drop(&mut self) {
        let _ = self.stop.send(());
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

/// What a signal leaves in place of the live frame: the frame erased, one plain line naming
/// what stopped, and the cursor shown. It fills `out` without allocating, so the signal
/// handler can call it, and returns the length used.
fn signal_frame(drawn: usize, action: u8, out: &mut [u8; 64]) -> usize {
    let mut len = 0;
    let mut put = |bytes: &[u8]| {
        let take = bytes.len().min(out.len() - len);
        out[len..len + take].copy_from_slice(&bytes[..take]);
        len += take;
    };
    if drawn > 0 {
        let mut digits = [0u8; 20];
        let mut start = digits.len();
        let mut rest = drawn;
        while rest > 0 {
            start -= 1;
            digits[start] = b'0' + (rest % 10) as u8;
            rest /= 10;
        }
        put(b"\x1b[");
        put(&digits[start..]);
        put(b"F\x1b[J");
    }
    if let Some(action) = FetchAction::from_code(action) {
        put(action.stopped_title().as_bytes());
    }
    put(b"\n\x1b[?25h");
    len
}

extern "C" fn restore_cursor_on_signal(signal: libc::c_int) {
    SIGNALED.store(true, Ordering::SeqCst);
    if CURSOR_HIDDEN.swap(false, Ordering::SeqCst) {
        let mut sequence = [0u8; 64];
        let len = signal_frame(
            DRAWN.load(Ordering::SeqCst),
            ACTION.load(Ordering::SeqCst),
            &mut sequence,
        );
        // write(2), sigaction(2), pthread_sigmask(3) and raise(3) are async-signal-safe.
        unsafe {
            let _ = libc::write(libc::STDERR_FILENO, sequence.as_ptr().cast(), len);
        }
    }
    unsafe {
        let mut default: libc::sigaction = std::mem::zeroed();
        default.sa_sigaction = libc::SIG_DFL;
        libc::sigemptyset(&mut default.sa_mask);
        libc::sigaction(signal, &default, std::ptr::null_mut());
        let mut set: libc::sigset_t = std::mem::zeroed();
        libc::sigemptyset(&mut set);
        libc::sigaddset(&mut set, signal);
        libc::pthread_sigmask(libc::SIG_UNBLOCK, &set, std::ptr::null_mut());
        libc::raise(signal);
    }
}

struct CursorSignalGuard {
    saved: [(libc::c_int, Option<libc::sigaction>); 3],
}

impl CursorSignalGuard {
    fn install() -> Option<Self> {
        SIGNALED.store(false, Ordering::SeqCst);
        let signals = [libc::SIGINT, libc::SIGTERM, libc::SIGHUP];
        let mut saved: [(libc::c_int, Option<libc::sigaction>); 3] = [
            (libc::SIGINT, None),
            (libc::SIGTERM, None),
            (libc::SIGHUP, None),
        ];
        unsafe {
            let mut action: libc::sigaction = std::mem::zeroed();
            action.sa_sigaction = restore_cursor_on_signal as *const () as usize;
            libc::sigemptyset(&mut action.sa_mask);
            for (slot, &sig) in saved.iter_mut().zip(&signals) {
                let mut previous: libc::sigaction = std::mem::zeroed();
                if libc::sigaction(sig, std::ptr::null(), &mut previous) != 0 {
                    Self { saved }.restore();
                    return None;
                }
                if previous.sa_sigaction == libc::SIG_IGN {
                    continue;
                }
                if libc::sigaction(sig, &action, &mut previous) != 0 {
                    Self { saved }.restore();
                    return None;
                }
                slot.1 = Some(previous);
            }
        }
        Some(Self { saved })
    }

    fn restore(&mut self) {
        unsafe {
            for (sig, previous) in &mut self.saved {
                if let Some(old) = previous.take() {
                    libc::sigaction(*sig, &old, std::ptr::null_mut());
                }
            }
        }
    }
}

impl Drop for CursorSignalGuard {
    fn drop(&mut self) {
        self.restore();
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum FetchAction {
    Sync,
    Update,
    Check,
}

impl FetchAction {
    fn code(self) -> u8 {
        match self {
            Self::Sync => 1,
            Self::Update => 2,
            Self::Check => 3,
        }
    }

    fn from_code(code: u8) -> Option<Self> {
        match code {
            1 => Some(Self::Sync),
            2 => Some(Self::Update),
            3 => Some(Self::Check),
            _ => None,
        }
    }

    fn active_verb(self) -> &'static str {
        match self {
            Self::Sync => "syncing",
            Self::Update => "updating",
            Self::Check => "checking",
        }
    }

    fn done_verb(self) -> &'static str {
        match self {
            Self::Sync => "synced",
            Self::Update => "updated",
            Self::Check => "checked",
        }
    }

    fn stopped_title(self) -> &'static str {
        match self {
            Self::Sync => "sync stopped",
            Self::Update => "update stopped",
            Self::Check => "check stopped",
        }
    }

    /// The final state of a row that finished without one. Sync builds such a row from a
    /// fresh Git checkout; the other actions name every final state themselves.
    fn plain_status(self) -> Option<&'static str> {
        match self {
            Self::Sync => Some("synced"),
            Self::Update | Self::Check => None,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
enum RowState {
    Queued,
    Connecting {
        started: Instant,
    },
    Receiving {
        started: Instant,
        percent: u8,
        bytes: Option<u64>,
    },
    Resolving {
        started: Instant,
        percent: u8,
        bytes: Option<u64>,
    },
    Snapshotting {
        started: Instant,
        bytes: Option<u64>,
    },
    RunningHook {
        started: Instant,
        event: &'static str,
        bytes: Option<u64>,
    },
    /// The source is fetched and the row waits for its package; not a final state.
    Fetched {
        started: Instant,
        pin: Option<String>,
        bytes: Option<u64>,
        elapsed: Duration,
    },
    Done {
        started: Option<Instant>,
        pin: Option<String>,
        status: Option<String>,
        changed: bool,
        bytes: Option<u64>,
        elapsed: Option<Duration>,
    },
    Failed {
        reason: String,
    },
}

#[derive(Clone, Debug)]
struct Row {
    name: String,
    state: RowState,
}

enum Command {
    Pause(mpsc::Sender<()>),
    Resume,
    Finish,
    Abort,
}

/// Multi-row live progress renderer for sync, update and update --check.
pub(super) struct FetchProgress {
    rows: Arc<Mutex<Vec<Row>>>,
    commands: mpsc::Sender<Command>,
    thread: Option<thread::JoinHandle<()>>,
    _signals: CursorSignalGuard,
}

pub(super) struct PauseGuard {
    commands: mpsc::Sender<Command>,
}

impl Drop for PauseGuard {
    fn drop(&mut self) {
        let _ = self.commands.send(Command::Resume);
    }
}

#[derive(Clone)]
pub(super) struct RowReporter {
    rows: Arc<Mutex<Vec<Row>>>,
    index: usize,
}

impl RowReporter {
    fn active_meta(state: &RowState) -> (Instant, Option<u64>) {
        match state {
            RowState::Connecting { started } => (*started, None),
            RowState::Receiving { started, bytes, .. }
            | RowState::Resolving { started, bytes, .. }
            | RowState::Snapshotting { started, bytes }
            | RowState::RunningHook { started, bytes, .. }
            | RowState::Fetched { started, bytes, .. } => (*started, *bytes),
            RowState::Done { started, bytes, .. } => (started.unwrap_or_else(Instant::now), *bytes),
            _ => (Instant::now(), None),
        }
    }

    pub(super) fn start(&self) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            row.state = RowState::Connecting {
                started: Instant::now(),
            };
        }
    }

    pub(super) fn receiving(&self, percent: u8, bytes: Option<u64>) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            let (started, prev_bytes) = Self::active_meta(&row.state);
            row.state = RowState::Receiving {
                started,
                percent: percent.min(100),
                bytes: bytes.or(prev_bytes),
            };
        }
    }

    pub(super) fn resolving(&self, percent: u8) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            let (started, prev_bytes) = Self::active_meta(&row.state);
            row.state = RowState::Resolving {
                started,
                percent: percent.min(100),
                bytes: prev_bytes,
            };
        }
    }

    pub(super) fn snapshotting(&self) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            let (started, prev_bytes) = Self::active_meta(&row.state);
            row.state = RowState::Snapshotting {
                started,
                bytes: prev_bytes,
            };
        }
    }

    pub(super) fn running_hook(&self, event: &'static str) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            let (started, prev_bytes) = Self::active_meta(&row.state);
            row.state = RowState::RunningHook {
                started,
                event,
                bytes: prev_bytes,
            };
        }
    }

    /// Ends the current phase. A finish without a status straight after a fetch ends only the
    /// fetch: the row reads `fetched` until the next finish gives its final state.
    pub(super) fn finish(&self, pin: Option<String>, status: Option<String>, changed: bool) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            let fetching = matches!(
                row.state,
                RowState::Connecting { .. }
                    | RowState::Receiving { .. }
                    | RowState::Resolving { .. }
            );
            let (started, elapsed, bytes) = match row.state {
                RowState::Connecting { started } => (Some(started), Some(started.elapsed()), None),
                RowState::Receiving { started, bytes, .. }
                | RowState::Resolving { started, bytes, .. }
                | RowState::Snapshotting { started, bytes }
                | RowState::RunningHook { started, bytes, .. }
                | RowState::Fetched { started, bytes, .. } => {
                    (Some(started), Some(started.elapsed()), bytes)
                }
                RowState::Done {
                    started,
                    bytes,
                    elapsed,
                    ..
                } => (started, started.map(|t| t.elapsed()).or(elapsed), bytes),
                _ => (None, None, None),
            };
            row.state = match (fetching, started, elapsed) {
                (true, Some(started), Some(elapsed)) if status.is_none() => RowState::Fetched {
                    started,
                    pin,
                    bytes,
                    elapsed,
                },
                _ => RowState::Done {
                    started,
                    pin,
                    status,
                    changed,
                    bytes,
                    elapsed,
                },
            };
        }
    }

    pub(super) fn fail(&self, reason: String) {
        if let Ok(mut rows) = self.rows.lock()
            && let Some(row) = rows.get_mut(self.index)
        {
            row.state = RowState::Failed { reason };
        }
    }
}

impl FetchProgress {
    pub(super) fn start(action: FetchAction, names: Vec<String>) -> Option<Self> {
        if names.is_empty() || !progress_enabled() {
            return None;
        }
        let signals = CursorSignalGuard::install()?;
        let rows = Arc::new(Mutex::new(
            names
                .into_iter()
                .map(|name| Row {
                    name,
                    state: RowState::Queued,
                })
                .collect::<Vec<_>>(),
        ));
        let shared = Arc::clone(&rows);
        let (commands, receive) = mpsc::channel();
        let look = Look::detect();
        let started = Instant::now();
        ACTION.store(action.code(), Ordering::SeqCst);
        DRAWN.store(0, Ordering::SeqCst);
        let thread = thread::Builder::new()
            .spawn(move || render_loop(action, shared, receive, look, started))
            .ok()?;
        Some(Self {
            rows,
            commands,
            thread: Some(thread),
            _signals: signals,
        })
    }

    pub(super) fn reporter(&self, index: usize) -> RowReporter {
        RowReporter {
            rows: Arc::clone(&self.rows),
            index,
        }
    }

    pub(super) fn pause(&self) -> PauseGuard {
        let (ack_tx, ack_rx) = mpsc::channel();
        if self.commands.send(Command::Pause(ack_tx)).is_ok() {
            let _ = ack_rx.recv();
        }
        PauseGuard {
            commands: self.commands.clone(),
        }
    }

    pub(super) fn finish(mut self) {
        let _ = self.commands.send(Command::Finish);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
        ensure_cursor_visible();
    }
}

impl Drop for FetchProgress {
    fn drop(&mut self) {
        if self.thread.is_some() {
            let _ = self.commands.send(Command::Abort);
            if let Some(thread) = self.thread.take() {
                let _ = thread.join();
            }
        }
        ensure_cursor_visible();
    }
}

fn ensure_cursor_visible() {
    if CURSOR_HIDDEN.swap(false, Ordering::SeqCst) {
        let mut stderr = io::stderr().lock();
        let _ = stderr.write_all(b"\x1b[?25h").and_then(|()| stderr.flush());
    }
}

fn clear_drawn(drawn: &mut usize) {
    let mut buf = String::new();
    if *drawn > 0 {
        let _ = write!(buf, "\x1b[{}F\x1b[J", *drawn);
        *drawn = 0;
        DRAWN.store(0, Ordering::SeqCst);
    }
    if CURSOR_HIDDEN.swap(false, Ordering::SeqCst) {
        buf.push_str("\x1b[?25h");
    }
    if !buf.is_empty() {
        let mut stderr = io::stderr().lock();
        let _ = stderr
            .write_all(buf.as_bytes())
            .and_then(|()| stderr.flush());
    }
}

fn write_frame(
    lines: &[String],
    drawn: &mut usize,
    hide_cursor: bool,
    show_cursor: bool,
) -> io::Result<()> {
    // The signal handler has already replaced the frame; drawing again would bring it back.
    if SIGNALED.load(Ordering::SeqCst) {
        return Ok(());
    }
    let mut buf = String::new();
    let mut hid_now = false;
    if hide_cursor && !CURSOR_HIDDEN.swap(true, Ordering::SeqCst) {
        buf.push_str("\x1b[?25l");
        hid_now = true;
    }
    if *drawn > 0 {
        let _ = write!(buf, "\x1b[{}F", *drawn);
    }
    for line in lines {
        buf.push_str("\x1b[2K");
        buf.push_str(line);
        buf.push('\n');
    }
    if lines.len() < *drawn {
        buf.push_str("\x1b[J");
    }
    if show_cursor && CURSOR_HIDDEN.swap(false, Ordering::SeqCst) {
        buf.push_str("\x1b[?25h");
    }
    let mut stderr = io::stderr().lock();
    let result = stderr
        .write_all(buf.as_bytes())
        .and_then(|()| stderr.flush());
    if hid_now && SIGNALED.load(Ordering::SeqCst) && CURSOR_HIDDEN.swap(false, Ordering::SeqCst) {
        let _ = stderr.write_all(b"\x1b[?25h").and_then(|()| stderr.flush());
    }
    if result.is_ok() {
        *drawn = lines.len();
        DRAWN.store(*drawn, Ordering::SeqCst);
    }
    result
}

fn render_loop(
    action: FetchAction,
    rows: Arc<Mutex<Vec<Row>>>,
    receive: mpsc::Receiver<Command>,
    look: Look,
    started: Instant,
) {
    let mut paused = false;
    let mut drawn = 0usize;
    let mut frame = 0usize;
    let mut shown: Vec<String> = Vec::new();
    let render = |finished: bool, frame: usize| {
        let snapshot = rows.lock().map(|guard| guard.clone()).unwrap_or_default();
        render_frame(
            action,
            &snapshot,
            finished,
            started.elapsed(),
            frame,
            terminal_ui::width(true, libc::STDERR_FILENO),
            terminal_ui::height(true, libc::STDERR_FILENO),
            look,
        )
    };
    // The closing frame replaces the live one, so no spinner or meter stays on screen.
    let close = |drawn: &mut usize, frame: usize| {
        let _ = write_frame(&render(true, frame), drawn, false, true);
        ensure_cursor_visible();
    };

    // Drain any immediate command (e.g., an already-finished fast local run or an initial SSH/hook pause).
    loop {
        match receive.try_recv() {
            Ok(Command::Pause(ack)) => {
                paused = true;
                let _ = ack.send(());
            }
            Ok(Command::Resume) => {
                paused = false;
            }
            Ok(Command::Finish) => {
                close(&mut drawn, frame);
                return;
            }
            Ok(Command::Abort) | Err(mpsc::TryRecvError::Disconnected) => {
                ensure_cursor_visible();
                return;
            }
            Err(mpsc::TryRecvError::Empty) => break,
        }
    }

    loop {
        if !paused {
            let lines = render(false, frame);
            // With reduced motion a frame is drawn again only when a phase or percentage
            // changed, since nothing else in it moves.
            if !(look.still && drawn > 0 && lines == shown) {
                if write_frame(&lines, &mut drawn, true, false).is_err() {
                    ensure_cursor_visible();
                    return;
                }
                shown = lines;
            }
            frame = frame.wrapping_add(1);
        }

        let next = if paused {
            receive.recv().map_err(|_| RecvTimeoutError::Disconnected)
        } else {
            receive.recv_timeout(FRAME_INTERVAL)
        };
        match next {
            Ok(Command::Pause(ack)) => {
                paused = true;
                clear_drawn(&mut drawn);
                let _ = ack.send(());
            }
            Ok(Command::Resume) => {
                paused = false;
            }
            Ok(Command::Finish) => {
                close(&mut drawn, frame);
                return;
            }
            Ok(Command::Abort) | Err(RecvTimeoutError::Disconnected) => {
                // Dropped without a finish: a frame on screen still reads as a stopped run.
                if drawn > 0 {
                    close(&mut drawn, frame);
                } else {
                    ensure_cursor_visible();
                }
                return;
            }
            Err(RecvTimeoutError::Timeout) => {}
        }
    }
}

fn format_name(name: &str, col_width: usize, utf8: bool) -> String {
    let count = name.chars().count();
    if count > col_width {
        let ellipsis = terminal_ui::glyph(Glyph::Ellipsis, utf8);
        let room = ellipsis.chars().count();
        if col_width > room {
            let mut truncated: String = name.chars().take(col_width - room).collect();
            truncated.push_str(ellipsis);
            truncated
        } else {
            name.chars().take(col_width).collect()
        }
    } else {
        let mut padded = String::with_capacity(name.len() + (col_width - count));
        padded.push_str(name);
        for _ in count..col_width {
            padded.push(' ');
        }
        padded
    }
}

fn render_bar(percent: u8, frame: usize, look: Look) -> String {
    let (full, empty) = if look.utf8 {
        ("█", "░")
    } else {
        ("#", ".")
    };
    let filled = (usize::from(percent.min(100)) * BAR_WIDTH) / 100;
    // Only the UTF-8 bar has a moving tip; the ASCII and still bars change with the percentage.
    let tip = if filled >= BAR_WIDTH || look.still || !look.utf8 {
        ""
    } else if frame.is_multiple_of(2) {
        "▚"
    } else {
        "▞"
    };
    let rest = BAR_WIDTH.saturating_sub(filled + usize::from(!tip.is_empty()));
    let mut left = full.repeat(filled);
    left.push_str(tip);
    let right = empty.repeat(rest);
    format!(
        "{}{}",
        terminal_ui::accent(&left, look.color),
        terminal_ui::dim(&right, look.color)
    )
}

/// Width of the pin column; phase words and final states start after it.
const PIN_WIDTH: usize = 7;
/// Width of the phase word before a meter: the longest is `resolving`.
const PHASE_WIDTH: usize = 9;

/// A row at rest: its mark, then pin, state word and the size and time it took.
fn settled_row(
    mark: &str,
    name: &str,
    pin: Option<&str>,
    status: Option<(&str, terminal_ui::Paint)>,
    bytes: Option<u64>,
    elapsed: Option<Duration>,
    color: bool,
) -> String {
    let mut line = format!("{mark} {name}");
    // Times under a tenth of a second are noise on every local row.
    let elapsed = elapsed.filter(|duration| *duration >= Duration::from_millis(100));
    let bytes = bytes.filter(|&count| count > 0);
    let has_detail = bytes.is_some() || elapsed.is_some();
    if let Some(pin_value) = pin {
        let padded = if status.is_some() || has_detail {
            format!("{pin_value:<PIN_WIDTH$}")
        } else {
            pin_value.to_owned()
        };
        // Cyan marks a commit; a local source has none.
        let pin_text = if pin_value == "local" {
            terminal_ui::dim(&padded, color)
        } else {
            terminal_ui::accent(&padded, color)
        };
        let _ = write!(line, "  {pin_text}");
    }
    if let Some((status_text, paint)) = status {
        let padded = if has_detail {
            format!("{status_text:<10}")
        } else {
            status_text.to_owned()
        };
        let _ = write!(line, "  {}", terminal_ui::paint(&padded, paint, color));
    }
    let detail = match (bytes, elapsed) {
        (Some(count), Some(duration)) => format!(
            "  {:>8}  {}",
            terminal_ui::format_size(count),
            terminal_ui::format_elapsed(duration)
        ),
        (Some(count), None) => format!("  {:>8}", terminal_ui::format_size(count)),
        (None, Some(duration)) => format!("  {}", terminal_ui::format_elapsed(duration)),
        (None, None) => String::new(),
    };
    line.push_str(&terminal_ui::dim(&detail, color));
    line
}

/// One row. Work in progress names its phase after a spinner (`fetching`, `resolving`,
/// `snapshotting`, `running atpull`); a row at rest ends in one state word.
fn format_row(
    action: FetchAction,
    row: &Row,
    name_col: usize,
    frame: usize,
    width: usize,
    look: Look,
) -> String {
    use terminal_ui::Paint;
    let color = look.color;
    let name = format_name(&row.name, name_col, look.utf8);
    let working = || terminal_ui::accent(look.working(frame), color);
    let phase = |word: &str| format!("{} {name}  {}", working(), terminal_ui::dim(word, color));
    let meter = |word: &str, percent: u8, bytes: Option<u64>| {
        let limit = width.saturating_sub(1);
        let base = 2 + name_col + 2 + PHASE_WIDTH + 2 + 4;
        let bar_cost = BAR_WIDTH + 1;
        let show_bar = width >= NARROW_THRESHOLD && base + bar_cost <= limit;
        let used = base + if show_bar { bar_cost } else { 0 };
        // A still row leaves out the received size, which moves between percentages.
        let size = bytes
            .filter(|&count| count > 0 && !look.still)
            .map(terminal_ui::format_size)
            .filter(|size| used + 2 + size.chars().count() <= limit)
            .map(|size| format!("  {}", terminal_ui::dim(&size, color)))
            .unwrap_or_default();
        let word = terminal_ui::dim(&format!("{word:<PHASE_WIDTH$}"), color);
        let bar = if show_bar {
            format!("{} ", render_bar(percent, frame, look))
        } else {
            String::new()
        };
        format!("{} {name}  {word}  {bar}{percent:3}%{size}", working())
    };
    match &row.state {
        RowState::Queued => {
            terminal_ui::dim(&format!("{} {name}  queued", look.glyph(Glyph::Dot)), color)
        }
        RowState::Connecting { .. } => phase("fetching"),
        RowState::Receiving { percent, bytes, .. } => meter("fetching", *percent, *bytes),
        RowState::Resolving { .. } => meter("resolving", 100, None),
        RowState::Snapshotting { .. } => phase("snapshotting"),
        RowState::RunningHook { event, .. } => phase(&format!("running {event}")),
        RowState::Fetched {
            pin,
            bytes,
            elapsed,
            ..
        } => settled_row(
            &terminal_ui::dim(look.glyph(Glyph::Dot), color),
            &name,
            pin.as_deref(),
            Some(("fetched", Paint::Dim)),
            *bytes,
            Some(*elapsed),
            color,
        ),
        RowState::Done {
            started: _,
            pin,
            status,
            changed,
            bytes,
            elapsed,
        } => {
            let status = match status.as_deref() {
                Some(text) => Some((text, if *changed { Paint::Warn } else { Paint::Dim })),
                // Sync names a freshly built row `synced`, as it does a local one.
                None => action.plain_status().map(|text| (text, Paint::Warn)),
            };
            settled_row(
                &terminal_ui::ok(look.glyph(Glyph::Ok), color),
                &name,
                pin.as_deref(),
                status,
                *bytes,
                *elapsed,
                color,
            )
        }
        RowState::Failed { reason } => format!(
            "{} {name}  {}  {reason}",
            terminal_ui::err(look.glyph(Glyph::Fail), color),
            terminal_ui::err(&format!("{:<PIN_WIDTH$}", "failed"), color)
        ),
    }
}

#[allow(clippy::too_many_arguments)]
fn render_frame(
    action: FetchAction,
    rows: &[Row],
    finished: bool,
    elapsed: Duration,
    frame: usize,
    width: usize,
    height: usize,
    look: Look,
) -> Vec<String> {
    let color = look.color;
    let dot = look.glyph(Glyph::Dot);
    let total = rows.len();
    let noun = terminal_ui::plural(total, "plugin", "plugins");
    let done = rows
        .iter()
        .filter(|row| matches!(row.state, RowState::Done { .. } | RowState::Failed { .. }))
        .count();
    let complete = rows
        .iter()
        .filter(|row| matches!(row.state, RowState::Done { .. }))
        .count();
    let header = if finished && complete == total {
        terminal_ui::heading(
            &format!("{} {noun}", action.done_verb()),
            &terminal_ui::format_elapsed(elapsed),
            color,
        )
    } else if finished {
        // The command is about to fail: the header must not read as success.
        let failed = done - complete;
        let mut meta = format!("{complete} of {total} done");
        if failed > 0 {
            let _ = write!(meta, " {dot} {failed} failed");
        }
        format!(
            "{}{}",
            terminal_ui::err_bold(action.stopped_title(), color),
            terminal_ui::dim(
                &format!("  {meta}  {}", terminal_ui::format_elapsed(elapsed)),
                color
            )
        )
    } else {
        terminal_ui::heading(
            &format!("{} {noun}", action.active_verb()),
            &format!("{done} done"),
            color,
        )
    };

    let col_limit = width.saturating_sub(1).max(1);
    let max_name = rows
        .iter()
        .map(|row| row.name.chars().count())
        .max()
        .unwrap_or(0)
        .min(MAX_NAME_WIDTH)
        .min(width.saturating_sub(10).max(4));

    let max_rows = height.saturating_sub(2);
    let mut lines = vec![terminal_ui::clip(&header, col_limit)];

    if finished || total <= max_rows {
        for row in rows {
            let text = if finished
                && !matches!(
                    row.state,
                    RowState::Done { .. } | RowState::Failed { .. } | RowState::Fetched { .. }
                ) {
                // A stopped run leaves no frozen spinner behind.
                let name = format_name(&row.name, max_name, look.utf8);
                terminal_ui::dim(&format!("{dot} {name}  not run"), color)
            } else {
                format_row(action, row, max_name, frame, width, look)
            };
            lines.push(terminal_ui::clip(&text, col_limit));
        }
        return lines;
    }

    if max_rows == 0 {
        return lines;
    }

    let active: Vec<&Row> = rows
        .iter()
        .filter(|row| {
            matches!(
                row.state,
                RowState::Connecting { .. }
                    | RowState::Receiving { .. }
                    | RowState::Resolving { .. }
                    | RowState::Snapshotting { .. }
                    | RowState::RunningHook { .. }
            )
        })
        .collect();
    // A fetched row waits for its package like a queued one.
    let queued = rows
        .iter()
        .filter(|row| matches!(row.state, RowState::Queued | RowState::Fetched { .. }))
        .count();
    let has_footer = queued > 0 || active.len() > max_rows;
    let running_slots = if has_footer {
        max_rows.saturating_sub(1)
    } else {
        max_rows
    };

    for row in active.iter().take(running_slots) {
        lines.push(terminal_ui::clip(
            &format_row(action, row, max_name, frame, width, look),
            col_limit,
        ));
    }

    if has_footer {
        let extra_running = active.len().saturating_sub(running_slots);
        let summary = match (extra_running, queued) {
            (0, q) => format!("{dot} +{q} queued"),
            (r, 0) => format!("{dot} +{r} more"),
            (r, q) => format!("{dot} +{r} running, +{q} queued"),
        };
        lines.push(terminal_ui::clip(
            &terminal_ui::dim(&summary, color),
            col_limit,
        ));
    }

    lines
}

pub(super) fn short_reason(error: &str) -> String {
    let clean = crate::releases::plain_text(error);
    let body = clean
        .split_once("fatal: ")
        .map(|(_, rest)| rest)
        .or_else(|| clean.split_once("error: ").map(|(_, rest)| rest))
        .or_else(|| {
            clean
                .split_once("failed (")
                .and_then(|(_, rest)| rest.split_once("): "))
                .map(|(_, rest)| rest)
        })
        .unwrap_or(&clean);
    let first = body.split([';', '\n']).next().unwrap_or(body).trim();
    if first.is_empty() {
        "fetch failed".to_owned()
    } else {
        first.to_owned()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn strip_ansi(text: &str) -> String {
        let mut out = String::new();
        let mut chars = text.chars().peekable();
        while let Some(ch) = chars.next() {
            if ch == '\x1b' && chars.peek() == Some(&'[') {
                let _ = chars.next();
                for next in chars.by_ref() {
                    if ('@'..='~').contains(&next) {
                        break;
                    }
                }
                continue;
            }
            out.push(ch);
        }
        out
    }

    const PLAIN: Look = Look {
        color: false,
        utf8: true,
        still: false,
    };

    #[test]
    fn bar_uses_24_cells_and_alternates_leading_cell() {
        let even = strip_ansi(&render_bar(
            50,
            0,
            Look {
                color: true,
                ..PLAIN
            },
        ));
        let odd = strip_ansi(&render_bar(
            50,
            1,
            Look {
                color: true,
                ..PLAIN
            },
        ));
        let full = strip_ansi(&render_bar(
            100,
            0,
            Look {
                color: true,
                ..PLAIN
            },
        ));
        assert_eq!(even.chars().count(), 24);
        assert_eq!(odd.chars().count(), 24);
        assert_eq!(full.chars().count(), 24);
        assert!(even.contains('▚'));
        assert!(odd.contains('▞'));
        assert_eq!(full, "█".repeat(24));
    }

    #[test]
    fn narrow_terminal_drops_bar_and_keeps_percentage() {
        let now = Instant::now();
        let rows = vec![Row {
            name: "akinomyoga/ble.sh".into(),
            state: RowState::Receiving {
                started: now,
                percent: 49,
                bytes: Some(3_250_585),
            },
        }];
        let wide = render_frame(
            FetchAction::Sync,
            &rows,
            false,
            Duration::from_secs(1),
            0,
            80,
            24,
            PLAIN,
        );
        let narrow = render_frame(
            FetchAction::Sync,
            &rows,
            false,
            Duration::from_secs(1),
            0,
            50,
            24,
            PLAIN,
        );
        assert!(wide[1].contains('█'));
        assert!(!narrow[1].contains('█'));
        assert!(narrow[1].contains("49%"));
        assert!(narrow[1].chars().count() < 50);
    }

    #[test]
    fn short_terminal_clamps_to_running_rows_and_queued_count() {
        let now = Instant::now();
        let rows = vec![
            Row {
                name: "a".into(),
                state: RowState::Done {
                    started: None,
                    pin: Some("1234567".into()),
                    status: None,
                    changed: false,
                    bytes: Some(1024),
                    elapsed: Some(Duration::from_millis(500)),
                },
            },
            Row {
                name: "b".into(),
                state: RowState::Receiving {
                    started: now,
                    percent: 50,
                    bytes: None,
                },
            },
            Row {
                name: "c".into(),
                state: RowState::Snapshotting {
                    started: now,
                    bytes: None,
                },
            },
            Row {
                name: "d".into(),
                state: RowState::Queued,
            },
            Row {
                name: "e".into(),
                state: RowState::Queued,
            },
            Row {
                name: "f".into(),
                state: RowState::Queued,
            },
        ];
        let lines = render_frame(
            FetchAction::Update,
            &rows,
            false,
            Duration::from_secs(1),
            0,
            80,
            6,
            PLAIN,
        );
        assert!(lines.len() <= 5, "got {} lines: {lines:?}", lines.len());
        assert!(lines[0].contains("updating 6 plugins"));
        assert!(lines[0].contains("1 done"));
        assert!(lines.last().unwrap().contains("+3 queued"));
    }

    #[test]
    fn no_color_produces_zero_sgr_sequences() {
        let now = Instant::now();
        let rows = vec![
            Row {
                name: "alpha".into(),
                state: RowState::Receiving {
                    started: now,
                    percent: 42,
                    bytes: Some(2048),
                },
            },
            Row {
                name: "beta".into(),
                state: RowState::Done {
                    started: None,
                    pin: Some("abcdef1".into()),
                    status: Some("refreshed".into()),
                    changed: true,
                    bytes: Some(4096),
                    elapsed: Some(Duration::from_secs(1)),
                },
            },
            Row {
                name: "gamma".into(),
                state: RowState::Failed {
                    reason: "not found".into(),
                },
            },
        ];
        for look in looks().into_iter().filter(|look| !look.color) {
            for finished in [false, true] {
                for line in render_frame(
                    FetchAction::Check,
                    &rows,
                    finished,
                    Duration::from_secs(2),
                    1,
                    80,
                    24,
                    look,
                ) {
                    assert!(!line.contains('\x1b'), "{look:?}: escape in {line:?}");
                }
            }
        }
    }

    #[test]
    fn short_reason_extracts_fatal_clause() {
        let message = "git fetch failed (exit status: 128): fatal: '/missing' does not appear to be a git repository; fatal: Could not read from remote repository.";
        assert_eq!(
            short_reason(message),
            "'/missing' does not appear to be a git repository"
        );
    }

    #[test]
    fn stopped_run_never_reads_as_success() {
        let now = Instant::now();
        let rows = vec![
            Row {
                name: "git-prompt".into(),
                state: RowState::Done {
                    started: Some(now),
                    pin: Some("local".into()),
                    status: None,
                    changed: false,
                    bytes: None,
                    elapsed: None,
                },
            },
            Row {
                name: "alpha-helper".into(),
                state: RowState::Failed {
                    reason: "early EOF".into(),
                },
            },
            Row {
                name: "beta-helper".into(),
                state: RowState::Connecting { started: now },
            },
            Row {
                name: "zeta".into(),
                state: RowState::Queued,
            },
        ];
        let frame = render_frame(
            FetchAction::Update,
            &rows,
            true,
            Duration::from_millis(400),
            3,
            80,
            24,
            PLAIN,
        );
        assert_eq!(frame[0], "update stopped  1 of 4 done · 1 failed  0.4s");
        assert!(frame.iter().all(|line| !line.contains("updated")));
        assert!(
            frame[3].ends_with("beta-helper   not run"),
            "{:?}",
            frame[3]
        );
        assert!(
            frame[4].ends_with("zeta          not run"),
            "{:?}",
            frame[4]
        );
        assert!(
            frame
                .iter()
                .all(|line| !SPINNER_UTF8.iter().any(|spin| line.contains(*spin)))
        );
    }

    fn looks() -> Vec<Look> {
        let mut all = Vec::new();
        for color in [false, true] {
            for utf8 in [false, true] {
                for still in [false, true] {
                    all.push(Look { color, utf8, still });
                }
            }
        }
        all
    }

    fn reporter(name: &str) -> RowReporter {
        RowReporter {
            rows: Arc::new(Mutex::new(vec![Row {
                name: name.into(),
                state: RowState::Queued,
            }])),
            index: 0,
        }
    }

    fn shown(action: FetchAction, row: &RowReporter) -> String {
        let snapshot = row.rows.lock().unwrap()[0].clone();
        strip_ansi(&format_row(action, &snapshot, 8, 0, 80, PLAIN))
    }

    #[test]
    fn rows_name_each_phase_and_end_in_one_state() {
        let row = reporter("alpha");
        assert_eq!(shown(FetchAction::Sync, &row), "· alpha     queued");
        row.start();
        assert_eq!(shown(FetchAction::Sync, &row), "⠋ alpha     fetching");
        row.receiving(42, Some(2048));
        let receiving = shown(FetchAction::Sync, &row);
        assert!(
            receiving.starts_with("⠋ alpha     fetching   █"),
            "{receiving}"
        );
        assert!(receiving.ends_with(" 42%  2 KiB"), "{receiving}");
        row.resolving(30);
        let resolving = shown(FetchAction::Sync, &row);
        assert!(
            resolving.starts_with("⠋ alpha     resolving  █"),
            "{resolving}"
        );
        assert!(resolving.ends_with("100%"), "{resolving}");

        // The fetch ends; the row is not final until its package is built.
        row.finish(Some("abc1234".into()), None, false);
        let fetched = shown(FetchAction::Sync, &row);
        assert!(
            fetched.starts_with("· alpha     abc1234  fetched"),
            "{fetched}"
        );
        let rows = row.rows.lock().unwrap().clone();
        let live = render_frame(
            FetchAction::Sync,
            &rows,
            false,
            Duration::ZERO,
            0,
            80,
            24,
            PLAIN,
        );
        assert_eq!(live[0], "syncing 1 plugin  0 done");

        row.snapshotting();
        assert_eq!(shown(FetchAction::Sync, &row), "⠋ alpha     snapshotting");
        row.running_hook("atclone");
        assert_eq!(
            shown(FetchAction::Sync, &row),
            "⠋ alpha     running atclone"
        );
        row.finish(Some("abc1234".into()), None, false);
        let done = shown(FetchAction::Sync, &row);
        assert!(done.starts_with("✓ alpha     abc1234  synced "), "{done}");
        assert!(done.ends_with("2 KiB"), "{done}");
        let rows = row.rows.lock().unwrap().clone();
        let last = render_frame(
            FetchAction::Sync,
            &rows,
            true,
            Duration::from_millis(300),
            0,
            80,
            24,
            PLAIN,
        );
        assert_eq!(last[0], "synced 1 plugin  0.3s");
    }

    #[test]
    fn update_and_check_rows_keep_the_state_their_caller_names() {
        let row = reporter("beta");
        row.start();
        row.finish(Some("abc1234".into()), None, false);
        row.finish(Some("abc1234".into()), Some("up to date".into()), false);
        assert_eq!(
            shown(FetchAction::Update, &row),
            "✓ beta      abc1234  up to date"
        );

        // `update --check` leaves a local row without a state word.
        let local = reporter("gamma");
        local.finish(Some("local".into()), None, false);
        assert_eq!(shown(FetchAction::Check, &local), "✓ gamma     local");

        let failed = reporter("delta");
        failed.start();
        failed.receiving(10, None);
        failed.fail("early EOF".into());
        assert_eq!(
            shown(FetchAction::Update, &failed),
            "✗ delta     failed   early EOF"
        );
    }

    fn every_state(now: Instant) -> Vec<Row> {
        let row = |name: &str, state| Row {
            name: name.into(),
            state,
        };
        vec![
            row(
                "alpha",
                RowState::Done {
                    started: None,
                    pin: Some("abc1234".into()),
                    status: Some("up to date".into()),
                    changed: false,
                    bytes: Some(1024),
                    elapsed: Some(Duration::from_millis(300)),
                },
            ),
            row(
                "bravo",
                RowState::Failed {
                    reason: "early EOF".into(),
                },
            ),
            row(
                "charlie",
                RowState::Fetched {
                    started: now,
                    pin: Some("def5678".into()),
                    bytes: None,
                    elapsed: Duration::from_millis(200),
                },
            ),
            row("delta", RowState::Connecting { started: now }),
            row(
                "echo",
                RowState::Receiving {
                    started: now,
                    percent: 40,
                    bytes: Some(4096),
                },
            ),
            row(
                "foxtrot",
                RowState::Resolving {
                    started: now,
                    percent: 60,
                    bytes: None,
                },
            ),
            row(
                "golf",
                RowState::Snapshotting {
                    started: now,
                    bytes: None,
                },
            ),
            row(
                "hotel",
                RowState::RunningHook {
                    started: now,
                    event: "atpull",
                    bytes: None,
                },
            ),
            row("india", RowState::Queued),
        ]
    }

    #[test]
    fn a_stopped_frame_leaves_nothing_in_progress_in_any_mode() {
        let rows = every_state(Instant::now());
        for look in looks() {
            for frame in 0..4 {
                let lines = render_frame(
                    FetchAction::Sync,
                    &rows,
                    true,
                    Duration::from_secs(1),
                    frame,
                    80,
                    24,
                    look,
                );
                assert!(strip_ansi(&lines[0]).starts_with("sync stopped  1 of 9 done "));
                for line in lines.iter().skip(1).map(|line| strip_ansi(line)) {
                    let mark = line.split(' ').next().unwrap_or_default();
                    let settled: &[&str] = if look.utf8 {
                        &["✓", "✗", "·"]
                    } else {
                        &["+", "x", "-"]
                    };
                    assert!(settled.contains(&mark), "{look:?}: {line:?}");
                    for word in [
                        "fetching",
                        "resolving",
                        "snapshotting",
                        "running",
                        "queued",
                        "%",
                    ] {
                        assert!(!line.contains(word), "{look:?}: {line:?}");
                    }
                    assert!(
                        line.ends_with("not run")
                            || line.contains("  up to date")
                            || line.contains("  fetched")
                            || line.contains("  failed "),
                        "{look:?}: {line:?}"
                    );
                }
            }
        }
    }

    #[test]
    fn reduced_motion_redraws_only_on_a_phase_or_percentage_change() {
        let still = Look {
            still: true,
            ..PLAIN
        };
        let rows = every_state(Instant::now());
        let frames: Vec<Vec<String>> = (0..12)
            .map(|frame| {
                render_frame(
                    FetchAction::Update,
                    &rows,
                    false,
                    Duration::from_millis(frame as u64 * 100),
                    frame,
                    80,
                    24,
                    still,
                )
            })
            .collect();
        assert!(frames.iter().all(|frame| *frame == frames[0]));
        let text = frames[0].join("\n");
        assert!(text.contains("▸ echo"), "{text}");
        assert!(
            !SPINNER_UTF8.iter().any(|spin| text.contains(spin)),
            "{text}"
        );
        assert!(!text.contains('▚') && !text.contains('▞'), "{text}");
        // The received size moves between percentages, so a still row leaves it out.
        assert!(!text.contains("4 KiB"), "{text}");

        let mut moved = rows.clone();
        moved[4].state = RowState::Receiving {
            started: Instant::now(),
            percent: 41,
            bytes: Some(4096),
        };
        let next = render_frame(
            FetchAction::Update,
            &moved,
            false,
            Duration::ZERO,
            3,
            80,
            24,
            still,
        );
        assert_ne!(next, frames[0]);

        // Without reduced motion the spinner and the bar tip move every frame.
        let first = render_frame(
            FetchAction::Update,
            &rows,
            false,
            Duration::ZERO,
            0,
            80,
            24,
            PLAIN,
        );
        let second = render_frame(
            FetchAction::Update,
            &rows,
            false,
            Duration::ZERO,
            1,
            80,
            24,
            PLAIN,
        );
        assert_ne!(first, second);
    }

    #[test]
    fn spinner_line_stands_still_and_falls_back_to_ascii() {
        let activity = Some(Activity::Phase("checking files"));
        let still = Look {
            still: true,
            ..PLAIN
        };
        let lines: Vec<String> = (0..6)
            .map(|frame| spinner_line("installing", activity, frame, still, 80))
            .collect();
        assert!(
            lines
                .iter()
                .all(|line| line == "▸ installing  checking files")
        );
        let ascii = Look {
            utf8: false,
            ..PLAIN
        };
        let frames: Vec<String> = (0..4)
            .map(|frame| spinner_line("installing", None, frame, ascii, 80))
            .collect();
        assert_eq!(
            frames,
            [
                "| installing",
                "/ installing",
                "- installing",
                "\\ installing"
            ]
        );
        assert_eq!(
            spinner_line(
                "installing",
                None,
                0,
                Look {
                    still: true,
                    ..ascii
                },
                80
            ),
            "> installing"
        );
        assert_eq!(spinner_line("installing", None, 0, PLAIN, 4), "⠋ inst");
    }

    #[test]
    fn a_c_locale_gets_ascii_rows() {
        let ascii = Look {
            utf8: false,
            ..PLAIN
        };
        let mut rows = every_state(Instant::now());
        rows.push(Row {
            name: "a-plugin-name-longer-than-the-column".into(),
            state: RowState::Queued,
        });
        for still in [false, true] {
            for finished in [false, true] {
                for frame in 0..4 {
                    for line in render_frame(
                        FetchAction::Update,
                        &rows,
                        finished,
                        Duration::from_secs(1),
                        frame,
                        80,
                        24,
                        Look { still, ..ascii },
                    ) {
                        assert!(line.is_ascii(), "{line:?}");
                    }
                }
            }
        }
        let live = render_frame(
            FetchAction::Update,
            &rows,
            false,
            Duration::ZERO,
            1,
            80,
            24,
            ascii,
        );
        assert!(
            live.iter().any(|line| line.starts_with("/ echo ")),
            "{live:?}"
        );
        assert!(
            live.iter().any(|line| line.contains(" #########......")),
            "{live:?}"
        );
        assert!(
            live.iter().any(|line| line.starts_with("+ alpha ")),
            "{live:?}"
        );
        assert!(
            live.iter().any(|line| line.starts_with("x bravo ")),
            "{live:?}"
        );
        assert!(
            live.iter().any(|line| line.starts_with("- india ")),
            "{live:?}"
        );
        assert!(
            live.iter()
                .any(|line| line.contains("a-plugin-name-longer-tha...")),
            "{live:?}"
        );
        let stopped = render_frame(
            FetchAction::Update,
            &rows,
            true,
            Duration::ZERO,
            0,
            80,
            24,
            ascii,
        );
        assert!(
            stopped[0].starts_with("update stopped  1 of 10 done - 1 failed"),
            "{stopped:?}"
        );
    }

    #[test]
    fn a_long_name_drops_the_size_before_the_bar() {
        let rows = vec![Row {
            name: "a".repeat(40),
            state: RowState::Receiving {
                started: Instant::now(),
                percent: 50,
                bytes: Some(3_250_585),
            },
        }];
        let wide = render_frame(
            FetchAction::Sync,
            &rows,
            false,
            Duration::ZERO,
            0,
            80,
            24,
            PLAIN,
        );
        assert!(wide[1].contains('█'), "{:?}", wide[1]);
        assert!(wide[1].ends_with(" 50%"), "{:?}", wide[1]);
        let wider = render_frame(
            FetchAction::Sync,
            &rows,
            false,
            Duration::ZERO,
            0,
            100,
            24,
            PLAIN,
        );
        assert!(wider[1].ends_with(" 50%  3.1 MiB"), "{:?}", wider[1]);
    }

    #[test]
    fn live_rows_need_a_terminal_that_moves_the_cursor() {
        let env = |pairs: &'static [(&'static str, &'static str)]| {
            move |name: &str| {
                pairs
                    .iter()
                    .find(|(key, _)| *key == name)
                    .map(|(_, value)| std::ffi::OsString::from(value))
            }
        };
        assert!(progress_enabled_from(
            true,
            env(&[("TERM", "xterm-256color")])
        ));
        // NO_COLOR keeps the rows and drops only their color.
        assert!(progress_enabled_from(
            true,
            env(&[("TERM", "xterm"), ("NO_COLOR", "1")])
        ));
        assert!(!progress_enabled_from(true, env(&[("TERM", "dumb")])));
        assert!(!progress_enabled_from(true, env(&[])));
        assert!(!progress_enabled_from(false, env(&[("TERM", "xterm")])));
        assert!(!progress_enabled_from(
            true,
            env(&[("TERM", "xterm"), ("BINIT_PROGRESS", "0")])
        ));
    }

    #[test]
    fn a_signal_replaces_the_live_frame_with_one_plain_line() {
        let mut out = [0u8; 64];
        let len = signal_frame(3, FetchAction::Sync.code(), &mut out);
        assert_eq!(&out[..len], b"\x1b[3F\x1b[Jsync stopped\n\x1b[?25h");
        let len = signal_frame(12, FetchAction::Check.code(), &mut out);
        assert_eq!(&out[..len], b"\x1b[12F\x1b[Jcheck stopped\n\x1b[?25h");
        // Nothing drawn yet: no cursor movement.
        let len = signal_frame(0, FetchAction::Update.code(), &mut out);
        assert_eq!(&out[..len], b"update stopped\n\x1b[?25h");
        let len = signal_frame(usize::MAX, 0, &mut out);
        assert!(out[..len].ends_with(b"F\x1b[J\n\x1b[?25h"));
    }
}
