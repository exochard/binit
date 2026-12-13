use crate::Result;
use std::ffi::{CString, OsStr, OsString};
use std::io::{self, Read, Seek, Write};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::os::unix::net::UnixStream;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::{ChildStdout, Command, ExitStatus, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

pub(super) const OUTPUT_LIMIT: usize = 32 * 1024;
static SIGNAL_LOCK: Mutex<()> = Mutex::new(());
static INTERRUPTED: AtomicI32 = AtomicI32::new(0);
extern "C" fn capture_signal(signal: libc::c_int) {
    INTERRUPTED.store(signal, Ordering::Relaxed);
}

#[derive(Default)]
pub(super) struct Capture {
    pub bytes: Vec<u8>,
    pub truncated: bool,
    pub complete: bool,
}

pub(super) struct Output {
    pub pid: u32,
    pub status: ExitStatus,
    pub timed_out: bool,
    pub interrupted: i32,
    pub wall_ms: f64,
    pub stdout: Capture,
    pub stderr: Capture,
    pub trace: Option<crate::trace::Capture>,
}

struct TracePipe {
    input: UnixStream,
    output: OwnedFd,
    finished: Arc<AtomicBool>,
}

struct TraceFinished(Arc<AtomicBool>);

impl Drop for TraceFinished {
    fn drop(&mut self) {
        self.0.store(true, Ordering::Relaxed);
    }
}

struct TraceInput {
    stream: UnixStream,
    finished: Arc<AtomicBool>,
}

impl Read for TraceInput {
    fn read(&mut self, buffer: &mut [u8]) -> std::io::Result<usize> {
        loop {
            match self.stream.read(buffer) {
                Err(error)
                    if matches!(
                        error.kind(),
                        std::io::ErrorKind::TimedOut | std::io::ErrorKind::WouldBlock
                    ) =>
                {
                    if self.finished.load(Ordering::Relaxed) {
                        return Err(std::io::Error::other(
                            "trace writer outlived the owned process group",
                        ));
                    }
                }
                result => return result,
            }
        }
    }
}

pub(super) fn run_with_trace(mut command: Command, timeout: Duration) -> Result<Output> {
    let (input, output) = UnixStream::pair()?;
    input.set_read_timeout(Some(Duration::from_millis(20)))?;
    // Keep the writer above stdio without choosing a number that could collide
    // with Command's private exec-error descriptor.
    let duplicated = unsafe { libc::fcntl(output.as_raw_fd(), libc::F_DUPFD_CLOEXEC, 3) };
    if duplicated < 0 {
        return Err(std::io::Error::last_os_error().into());
    }
    let owned_output = unsafe { OwnedFd::from_raw_fd(duplicated) };
    drop(output);
    let output = owned_output;
    let writer = output.as_raw_fd();
    command.env("__binit_trace_fd", writer.to_string());
    unsafe {
        command.pre_exec(move || {
            let flags = libc::fcntl(writer, libc::F_GETFD);
            if flags < 0 || libc::fcntl(writer, libc::F_SETFD, flags & !libc::FD_CLOEXEC) < 0 {
                return Err(std::io::Error::last_os_error());
            }
            Ok(())
        });
    }
    run_inner(
        &mut command,
        timeout,
        Some(TracePipe {
            input,
            output,
            finished: Arc::new(AtomicBool::new(false)),
        }),
    )
}

pub(super) struct SignalGuard {
    int: libc::sigaction,
    term: libc::sigaction,
    hup: Option<libc::sigaction>,
}

impl SignalGuard {
    pub(super) fn install(catch_hangup: bool) -> Result<Self> {
        // sigaction and the lock-free integer store are signal-safe on the
        // supported Linux targets. The manager serializes hook executions.
        unsafe {
            let mut action: libc::sigaction = std::mem::zeroed();
            let mut int: libc::sigaction = std::mem::zeroed();
            let mut term: libc::sigaction = std::mem::zeroed();
            action.sa_sigaction = capture_signal as *const () as usize;
            libc::sigemptyset(&mut action.sa_mask);
            INTERRUPTED.store(0, Ordering::Relaxed);
            if libc::sigaction(libc::SIGINT, &action, &mut int) != 0 {
                return Err(std::io::Error::last_os_error().into());
            }
            if libc::sigaction(libc::SIGTERM, &action, &mut term) != 0 {
                libc::sigaction(libc::SIGINT, &int, std::ptr::null_mut());
                return Err(std::io::Error::last_os_error().into());
            }
            let mut guard = Self {
                int,
                term,
                hup: None,
            };
            if catch_hangup {
                let mut hup = std::mem::zeroed();
                if libc::sigaction(libc::SIGHUP, &action, &mut hup) != 0 {
                    return Err(io::Error::last_os_error().into());
                }
                guard.hup = Some(hup);
            }
            Ok(guard)
        }
    }

    pub(super) fn check() -> Result<()> {
        let signal = INTERRUPTED.load(Ordering::Relaxed);
        if signal != 0 {
            return Err(format!("interrupted by signal {signal}").into());
        }
        Ok(())
    }
}

impl Drop for SignalGuard {
    fn drop(&mut self) {
        unsafe {
            libc::sigaction(libc::SIGINT, &self.int, std::ptr::null_mut());
            libc::sigaction(libc::SIGTERM, &self.term, std::ptr::null_mut());
            if let Some(hup) = &self.hup {
                libc::sigaction(libc::SIGHUP, hup, std::ptr::null_mut());
            }
        }
    }
}

struct OwnedGroup(Option<libc::pid_t>);

impl OwnedGroup {
    fn stop(&mut self) {
        if let Some(group) = self.0.take() {
            unsafe {
                libc::kill(-group, libc::SIGKILL);
            }
        }
    }
}

impl Drop for OwnedGroup {
    fn drop(&mut self) {
        self.stop();
    }
}

pub(super) const PROMPT_OUTPUT_LIMIT: usize = 512;
const PROMPT_TIMEOUT: Duration = Duration::from_secs(1);
/// Manual page lookups; the shell gives up on them after 1.5 s.
pub(super) const MANUAL_TIMEOUT: Duration = Duration::from_millis(1400);
const HIGHLIGHT_CONTEXT_LIMIT: usize = 16_384;
pub(super) const HIGHLIGHT_TOKEN_LIMIT: usize = 64;
pub(super) const OPTION_LIST_LIMIT: usize = 64 * 1024;

#[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
pub(super) fn apply_network_sandbox() -> io::Result<()> {
    #[cfg(target_arch = "x86_64")]
    let architecture = 0xc000_003e;
    #[cfg(target_arch = "aarch64")]
    let architecture = 0xc000_00b7;
    let load = libc::BPF_LD | libc::BPF_W | libc::BPF_ABS;
    let eq = libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K;
    let ret = libc::BPF_RET | libc::BPF_K;
    let denied = libc::SECCOMP_RET_ERRNO | libc::EPERM as u32;
    let instruction = |code: u32, k, jt, jf| libc::sock_filter {
        code: code as u16,
        jt,
        jf,
        k,
    };
    let mut filter = vec![
        instruction(
            load,
            std::mem::offset_of!(libc::seccomp_data, arch) as u32,
            0,
            0,
        ),
        instruction(eq, architecture, 1, 0),
        instruction(ret, libc::SECCOMP_RET_KILL_PROCESS, 0, 0),
        instruction(
            load,
            std::mem::offset_of!(libc::seccomp_data, nr) as u32,
            0,
            0,
        ),
    ];
    #[cfg(target_arch = "x86_64")]
    filter.extend([
        instruction(
            libc::BPF_JMP | libc::BPF_JSET | libc::BPF_K,
            0x4000_0000,
            0,
            1,
        ),
        instruction(ret, denied, 0, 0),
    ]);
    for syscall in [
        libc::SYS_socket,
        libc::SYS_connect,
        libc::SYS_io_uring_setup,
    ] {
        filter.extend([
            instruction(eq, syscall as u32, 0, 1),
            instruction(ret, denied, 0, 0),
        ]);
    }
    filter.push(instruction(ret, libc::SECCOMP_RET_ALLOW, 0, 0));
    let program = libc::sock_fprog {
        len: filter.len() as u16,
        filter: filter.as_ptr().cast_mut(),
    };
    let rc = unsafe {
        if libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1 as libc::c_ulong, 0, 0, 0) == -1 {
            -1
        } else {
            libc::prctl(
                libc::PR_SET_SECCOMP,
                libc::SECCOMP_MODE_FILTER as libc::c_ulong,
                &program,
                0,
                0,
            )
        }
    };
    if rc == -1 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
pub(super) fn apply_network_sandbox() -> io::Result<()> {
    Err(io::Error::from(io::ErrorKind::Unsupported))
}

#[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
pub(super) fn prompt_permissions(command: &mut Command) {
    #[cfg(target_arch = "x86_64")]
    let architecture = 0xc000_003e;
    #[cfg(target_arch = "aarch64")]
    let architecture = 0xc000_00b7;
    let load = libc::BPF_LD | libc::BPF_W | libc::BPF_ABS;
    let eq = libc::BPF_JMP | libc::BPF_JEQ | libc::BPF_K;
    let ret = libc::BPF_RET | libc::BPF_K;
    let denied = libc::SECCOMP_RET_ERRNO | libc::EPERM as u32;
    let instruction = |code: u32, k, jt, jf| libc::sock_filter {
        code: code as u16,
        jt,
        jf,
        k,
    };
    let mut filter = vec![
        instruction(
            load,
            std::mem::offset_of!(libc::seccomp_data, arch) as u32,
            0,
            0,
        ),
        instruction(eq, architecture, 1, 0),
        instruction(ret, libc::SECCOMP_RET_KILL_PROCESS, 0, 0),
        instruction(
            load,
            std::mem::offset_of!(libc::seccomp_data, nr) as u32,
            0,
            0,
        ),
    ];
    #[cfg(target_arch = "x86_64")]
    filter.extend([
        instruction(
            libc::BPF_JMP | libc::BPF_JSET | libc::BPF_K,
            0x4000_0000,
            0,
            1,
        ),
        instruction(ret, denied, 0, 0),
    ]);
    for syscall in [
        libc::SYS_socket,
        libc::SYS_connect,
        libc::SYS_io_uring_setup,
        libc::SYS_setsid,
        libc::SYS_setpgid,
    ] {
        filter.extend([
            instruction(eq, syscall as u32, 0, 1),
            instruction(ret, denied, 0, 0),
        ]);
    }
    filter.push(instruction(ret, libc::SECCOMP_RET_ALLOW, 0, 0));
    // Apply after Command assigns the group and before exec. The kernel copies the filter.
    unsafe {
        command.pre_exec(move || {
            let program = libc::sock_fprog {
                len: filter.len() as u16,
                filter: filter.as_ptr().cast_mut(),
            };
            if libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1 as libc::c_ulong, 0, 0, 0) == -1
                || libc::prctl(
                    libc::PR_SET_SECCOMP,
                    libc::SECCOMP_MODE_FILTER as libc::c_ulong,
                    &program,
                    0,
                    0,
                ) == -1
            {
                return Err(io::Error::last_os_error());
            }
            Ok(())
        });
    }
}

#[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
pub(super) fn prompt_permissions(command: &mut Command) {
    unsafe {
        command.pre_exec(|| Err(io::Error::from(io::ErrorKind::Unsupported)));
    }
}

fn prompt_output(
    mut output: ChildStdout,
    pid: u32,
    deadline: Instant,
    cancel_fd: RawFd,
    limit: usize,
) -> io::Result<Option<Vec<u8>>> {
    let fd = output.as_raw_fd();
    if unsafe { libc::fcntl(fd, libc::F_SETFL, libc::O_NONBLOCK) } == -1 {
        return Err(io::Error::last_os_error());
    }
    let mut bytes = Vec::new();
    let mut buffer = [0; PROMPT_OUTPUT_LIMIT + 1];
    // When stdout closes before the child exits, a pidfd lets poll wait for both events
    // instead of checking the exit every 10 ms.
    let exit_fd = {
        let descriptor = unsafe { libc::syscall(libc::SYS_pidfd_open, pid, 0) };
        if descriptor >= 0 {
            Some(unsafe { OwnedFd::from_raw_fd(descriptor as RawFd) })
        } else {
            None
        }
    };
    let mut eof = false;
    let mut exited = false;
    while Instant::now() < deadline && (cancel_fd >= 0 || INTERRUPTED.load(Ordering::Relaxed) == 0)
    {
        let mut poll = [
            libc::pollfd {
                fd: cancel_fd,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: if eof { -1 } else { fd },
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: if eof && !exited {
                    exit_fd.as_ref().map_or(-1, AsRawFd::as_raw_fd)
                } else {
                    -1
                },
                events: libc::POLLIN,
                revents: 0,
            },
        ];
        let wait_ms = if eof && cancel_fd < 0 && exit_fd.is_none() {
            1
        } else {
            10
        };
        if unsafe { libc::poll(poll.as_mut_ptr(), poll.len() as libc::nfds_t, wait_ms) } < 0 {
            let error = io::Error::last_os_error();
            if error.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(error);
        }
        if poll[0].revents != 0 {
            return Ok(None);
        }
        if poll[1].revents != 0 {
            match output.read(&mut buffer) {
                Ok(0) => eof = true,
                Ok(count) if bytes.len() + count <= limit => {
                    bytes.extend_from_slice(&buffer[..count]);
                }
                Ok(_) if cancel_fd < 0 => return Err(io::ErrorKind::InvalidData.into()),
                Ok(_) => return Ok(None),
                Err(error)
                    if matches!(
                        error.kind(),
                        io::ErrorKind::Interrupted | io::ErrorKind::WouldBlock
                    ) => {}
                Err(error) => return Err(error),
            }
        }
        if !exited {
            // Keep the leader's PID reserved until all group members are stopped.
            let mut info: libc::siginfo_t = unsafe { std::mem::zeroed() };
            if unsafe {
                libc::waitid(
                    libc::P_PID,
                    pid,
                    &mut info,
                    libc::WEXITED | libc::WNOHANG | libc::WNOWAIT,
                )
            } < 0
            {
                let error = io::Error::last_os_error();
                if error.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(error);
            }
            exited = unsafe { info.si_pid() } != 0;
        }
        if eof && exited {
            return Ok(Some(bytes));
        }
    }
    Ok(None)
}

pub(super) fn run_prompt_worker(arguments: &[OsString]) -> Result<()> {
    let Some((program, arguments)) = arguments.split_first() else {
        return Ok(());
    };
    if !Path::new(program).is_absolute() {
        return Ok(());
    }
    let started = Instant::now();
    let mut command = Command::new(program);
    command
        .args(arguments)
        .env_remove("BASH_ENV")
        .env_remove("ENV")
        .env_remove("SHELLOPTS")
        .env_remove("BASHOPTS")
        .stdin(Stdio::null());
    run_local_worker(command, started + PROMPT_TIMEOUT, PROMPT_OUTPUT_LIMIT)
}

fn run_local_worker(command: Command, deadline: Instant, limit: usize) -> Result<()> {
    if let Some(bytes) = capture_prompt(command, deadline, libc::STDIN_FILENO, limit)? {
        io::stdout().write_all(&bytes)?;
    }
    Ok(())
}

pub(super) fn capture_prompt(
    mut command: Command,
    deadline: Instant,
    cancel_fd: RawFd,
    limit: usize,
) -> Result<Option<Vec<u8>>> {
    command
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .process_group(0);
    prompt_permissions(&mut command);
    let mut child = command.spawn()?;
    let mut group = OwnedGroup(Some(child.id() as libc::pid_t));
    let result = prompt_output(
        child.stdout.take().expect("piped stdout"),
        child.id(),
        deadline,
        cancel_fd,
        limit,
    );
    group.stop();
    let status = child.wait()?;
    let bytes = result?;
    if cancel_fd < 0 && bytes.as_ref().is_some_and(|bytes| bytes.contains(&0)) {
        return Err(io::Error::from(io::ErrorKind::InvalidData).into());
    }
    Ok(bytes.filter(|bytes| status.success() && !bytes.contains(&0)))
}

/// Runs one Git query of the daemon's status scan: as `capture_prompt`, but the output may hold
/// NUL bytes and comes back with the exit code. `None` means cancelled, timed out or too long.
pub(super) fn capture_status(
    mut command: Command,
    deadline: Instant,
    cancel_fd: RawFd,
    limit: usize,
) -> Result<Option<(i32, Vec<u8>)>> {
    command
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .process_group(0);
    prompt_permissions(&mut command);
    let mut child = command.spawn()?;
    let mut group = OwnedGroup(Some(child.id() as libc::pid_t));
    let result = prompt_output(
        child.stdout.take().expect("piped stdout"),
        child.id(),
        deadline,
        cancel_fd,
        limit,
    );
    group.stop();
    let status = child.wait()?;
    Ok(result?.map(|bytes| (status.code().unwrap_or(-1), bytes)))
}

pub(super) fn capture_prompt_output(
    mut command: Command,
    deadline: Instant,
    limit: usize,
    require_success: bool,
) -> Result<Option<Vec<u8>>> {
    command
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .process_group(0);
    prompt_permissions(&mut command);
    let mut child = command.spawn()?;
    let mut group = OwnedGroup(Some(child.id() as libc::pid_t));
    let result = prompt_output(
        child.stdout.take().expect("piped stdout"),
        child.id(),
        deadline,
        -1,
        limit,
    );
    group.stop();
    let status = child.wait()?;
    let bytes = result?;
    Ok(bytes.filter(|b| (!require_success || status.success()) && !b.contains(&0)))
}

pub(super) fn run_git_branch(directory: &OsStr) -> Result<()> {
    let _signals = SignalGuard::install(true)?;
    let lookup = |arguments: &[&str]| -> Result<Option<Vec<u8>>> {
        let started = Instant::now();
        let mut git = Command::new("git");
        git.args(["--no-optional-locks", "-C"])
            .arg(directory)
            .args(arguments)
            .stdin(Stdio::null());
        let bytes = capture_prompt(git, started + PROMPT_TIMEOUT, -1, OUTPUT_LIMIT)?;
        if INTERRUPTED.load(Ordering::Relaxed) != 0 {
            return Err(io::Error::from(io::ErrorKind::Interrupted).into());
        }
        Ok(bytes.filter(|bytes| bytes.iter().any(|byte| *byte != b'\n')))
    };
    let mut branch = match lookup(&["symbolic-ref", "--quiet", "--short", "HEAD"])? {
        Some(bytes) => bytes,
        None => lookup(&["rev-parse", "--short", "HEAD"])?.unwrap_or_default(),
    };
    if let Some(end) = branch.iter().position(|byte| *byte == b'\n') {
        branch.truncate(end);
    }
    branch.push(b'\n');
    io::stdout().lock().write_all(&branch)?;
    Ok(())
}

fn receive_worker_frame(
    input: &mut UnixStream,
    started: Instant,
    mut bytes: &mut [u8],
) -> io::Result<()> {
    while !bytes.is_empty() {
        let remaining = PROMPT_TIMEOUT.saturating_sub(started.elapsed());
        if remaining.is_zero() {
            return Err(io::ErrorKind::TimedOut.into());
        }
        input.set_read_timeout(Some(remaining))?;
        match input.read(bytes) {
            Ok(0) => return Err(io::ErrorKind::UnexpectedEof.into()),
            Ok(count) => bytes = &mut bytes[count..],
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {}
            Err(error) => return Err(error),
        }
    }
    Ok(())
}

pub(super) fn run_highlight_worker() -> Result<()> {
    let started = Instant::now();
    let socket = unsafe { libc::fcntl(libc::STDIN_FILENO, libc::F_DUPFD_CLOEXEC, 3) };
    if socket < 0 {
        return Err(io::Error::last_os_error().into());
    }
    let mut input = UnixStream::from(unsafe { OwnedFd::from_raw_fd(socket) });
    let mut header = [0; 2];
    receive_worker_frame(&mut input, started, &mut header)?;
    let size = usize::from(u16::from_le_bytes(header));
    if size == 0 || size > HIGHLIGHT_CONTEXT_LIMIT {
        return Ok(());
    }
    let mut bytes = vec![0; size];
    receive_worker_frame(&mut input, started, &mut bytes)?;
    let descriptor = unsafe { libc::memfd_create(c"binit-highlight".as_ptr(), libc::MFD_CLOEXEC) };
    if descriptor < 0 {
        return Err(io::Error::last_os_error().into());
    }
    let mut context = unsafe { std::fs::File::from_raw_fd(descriptor) };
    context.write_all(&bytes)?;
    context.rewind()?;
    let mut command = Command::new(std::env::current_exe()?);
    command
        .arg("__highlight-paths")
        .env_clear()
        .stdin(Stdio::from(context));
    // An option list is far longer than one byte per looked-up word, and a large manual page can
    // take most of a second to render. The shell waits 1.5 s for these, so they get 0.4 s more.
    if bytes.starts_with(b"O\0") || bytes.starts_with(b"W\0") {
        return run_local_worker(command, started + MANUAL_TIMEOUT, OPTION_LIST_LIMIT);
    }
    run_local_worker(command, started + PROMPT_TIMEOUT, PROMPT_OUTPUT_LIMIT)
}

pub(super) fn accessible_executable(path: &Path) -> bool {
    if !path.is_file() {
        return false;
    }
    CString::new(path.as_os_str().as_bytes()).is_ok_and(|name| unsafe {
        libc::faccessat(libc::AT_FDCWD, name.as_ptr(), libc::X_OK, libc::AT_EACCESS) == 0
    })
}

pub(super) fn existence(target: &Path) -> u8 {
    match target.try_exists() {
        Ok(true) => b'p',
        Ok(false) => b'n',
        Err(_) => b'?',
    }
}

/// Whether a partly typed path is the start of an entry in its directory. Reading stops after a
/// bounded number of entries so a huge directory cannot hold the answer.
pub(super) fn begins_a_name(target: &Path) -> bool {
    const ENTRY_LIMIT: usize = 8192;
    let bytes = target.as_os_str().as_bytes();
    let (directory, prefix) = match bytes.iter().rposition(|&byte| byte == b'/') {
        Some(0) => (Path::new("/"), &bytes[1..]),
        Some(at) => (Path::new(OsStr::from_bytes(&bytes[..at])), &bytes[at + 1..]),
        None => (Path::new("."), bytes),
    };
    if prefix.is_empty() {
        return false;
    }
    let Ok(entries) = std::fs::read_dir(directory) else {
        return false;
    };
    entries
        .take(ENTRY_LIMIT)
        .flatten()
        .any(|entry| entry.file_name().as_bytes().starts_with(prefix))
}

/// The absolute directories of a `PATH` value. `man` runs groff and its preprocessors from `PATH`,
/// so an empty or relative entry would run a program planted in the current directory on Tab.
pub(super) fn absolute_path(path: &[u8]) -> OsString {
    let entries: Vec<&[u8]> = path
        .split(|&byte| byte == b':')
        .filter(|entry| entry.first() == Some(&b'/'))
        .collect();
    OsString::from_vec(entries.join(&b':'))
}

/// Whether a name can be passed to `man` or `whatis` as a page name and nothing else.
pub(super) fn manual_name(name: &[u8]) -> bool {
    !name.is_empty()
        && name.len() <= 128
        && name[0] != b'-'
        && name
            .iter()
            .all(|byte| byte.is_ascii_alphanumeric() || b"._+-".contains(byte))
}

/// The one-line summaries of the named manual pages, one `name<TAB>summary` line each, as `whatis`
/// gives them. A name without a page is left out.
fn manual_summaries<'a>(
    names: impl Iterator<Item = &'a [u8]>,
    path: &[u8],
    home: &Path,
) -> Vec<u8> {
    let names: Vec<&OsStr> = names
        .filter(|name| manual_name(name))
        .take(1024)
        .map(OsStr::from_bytes)
        .collect();
    if names.is_empty() {
        return Vec::new();
    }
    // whatis exits with a failure status when any name has no page, so its output decides.
    let Ok(output) = Command::new("whatis")
        .args(["-l", "--"])
        .args(&names)
        .env("PATH", absolute_path(path))
        .env("HOME", home)
        .env("LC_ALL", "C.UTF-8")
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    else {
        return Vec::new();
    };
    let mut listed = Vec::new();
    let mut seen = std::collections::HashSet::new();
    for (name, summary) in parse_summaries(&String::from_utf8_lossy(&output.stdout)) {
        if listed.len() + name.len() + summary.len() + 2 > OPTION_LIST_LIMIT {
            break;
        }
        if seen.insert(name) {
            listed.extend_from_slice(name.as_bytes());
            listed.push(b'\t');
            listed.extend_from_slice(summary.as_bytes());
            listed.push(b'\n');
        }
    }
    listed
}

/// Reads `name (section) - summary` lines; the first section listed for a name comes first.
pub(super) fn parse_summaries(listing: &str) -> Vec<(&str, String)> {
    listing
        .lines()
        .filter_map(|line| {
            let (head, summary) = line.split_once(" - ")?;
            let name = head.split_whitespace().next()?;
            let mut summary = summary.split_whitespace().collect::<Vec<_>>().join(" ");
            summary.retain(|c| c != '\t' && !c.is_control());
            if let Some(cut) = summary.char_indices().nth(120).map(|(at, _)| at) {
                summary.truncate(cut);
            }
            (!summary.is_empty()).then_some((name, summary))
        })
        .collect()
}

/// The options a command's manual page lists, one `option<TAB>description` line each, read from the
/// page as `man` renders it. The command is never run.
fn manual_options(name: &[u8], path: &[u8], home: &Path) -> Vec<u8> {
    const PAGE_LIMIT: usize = 2 * 1024 * 1024;
    if !manual_name(name) {
        return Vec::new();
    }
    let Ok(output) = Command::new("man")
        .args(["-P", "cat", "--"])
        .arg(OsStr::from_bytes(name))
        .env("PATH", absolute_path(path))
        .env("HOME", home)
        .env("MANWIDTH", "200")
        .env("LC_ALL", "C.UTF-8")
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    else {
        return Vec::new();
    };
    if !output.status.success() || output.stdout.len() > PAGE_LIMIT {
        return Vec::new();
    }
    let mut listed = Vec::new();
    for (option, description) in parse_manual_options(&String::from_utf8_lossy(&output.stdout)) {
        if listed.len() + option.len() + description.len() + 2 > OPTION_LIST_LIMIT {
            break;
        }
        listed.extend_from_slice(option.as_bytes());
        listed.push(b'\t');
        listed.extend_from_slice(description.as_bytes());
        listed.push(b'\n');
    }
    listed
}

/// Reads option entries from a rendered manual page: a line that starts with options, such as
/// `-a, --all` or `--block-size=SIZE`, with its description after two spaces or on the next, more
/// indented line. Each option keeps the first description found.
pub(super) fn parse_manual_options(page: &str) -> Vec<(String, String)> {
    let lines: Vec<&str> = page.lines().collect();
    let mut found: Vec<(String, String)> = Vec::new();
    let mut seen = std::collections::HashSet::new();
    let indent = |line: &str| line.len() - line.trim_start().len();
    for (index, line) in lines.iter().enumerate() {
        let trimmed = line.trim_start();
        if !trimmed.starts_with('-') || indent(line) == 0 {
            continue;
        }
        let (spec, rest) = match trimmed.find("  ") {
            Some(at) => (&trimmed[..at], trimmed[at..].trim()),
            None => (trimmed, ""),
        };
        let mut names = Vec::new();
        for part in spec.split([',', ' ', '|']) {
            let part = part.trim();
            let end = part.find(['=', '[', '<']).unwrap_or(part.len());
            let option = &part[..end];
            let body = option.trim_start_matches('-');
            let dashes = option.len() - body.len();
            if (1..=2).contains(&dashes)
                && !body.is_empty()
                && body
                    .chars()
                    .next()
                    .is_some_and(|c| c.is_ascii_alphanumeric())
                && body
                    .chars()
                    .all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_')
            {
                names.push(option.to_owned());
            } else if part.starts_with('-') {
                continue;
            } else if names.is_empty() {
                break;
            }
        }
        if names.is_empty() {
            continue;
        }
        let mut description = rest.to_owned();
        if description.is_empty()
            && let Some(next) = lines[index + 1..]
                .iter()
                .find(|next| !next.trim().is_empty())
            && indent(next) > indent(line)
            && !next.trim_start().starts_with('-')
        {
            description = next.trim().to_owned();
        }
        let mut description = description.split_whitespace().collect::<Vec<_>>().join(" ");
        if let Some(cut) = description.char_indices().nth(120).map(|(at, _)| at) {
            description.truncate(cut);
        }
        description.retain(|c| c != '\t' && !c.is_control());
        for name in names {
            if seen.insert(name.clone()) {
                found.push((name, description.clone()));
            }
        }
        if found.len() >= 2000 {
            break;
        }
    }
    found
}

/// Characters a suggested name escapes with a backslash so the line reads it as one literal word.
pub(super) const SHELL_SPECIAL: &[u8] = b" \t'\"\\$`!*?[](){}<>|&;#~=";

/// The typed word without its backslash escapes.
pub(super) fn unescape_word(word: &[u8]) -> Option<Vec<u8>> {
    let mut plain = Vec::with_capacity(word.len());
    let mut bytes = word.iter();
    while let Some(&byte) = bytes.next() {
        if byte == b'\\' {
            plain.push(*bytes.next()?);
        } else {
            plain.push(byte);
        }
    }
    Some(plain)
}

/// The rest of a file or command name that a typed word begins, escaped for the line: a single match,
/// or else the shortest name, alphabetically first among equals. A directory ends in `/`; a word that
/// already names a file or command gets nothing. Hidden names are offered only after a typed dot.
fn suggest_name(command: bool, word: &[u8], path: &[u8], home: &Path) -> Option<Vec<u8>> {
    const ENTRY_LIMIT: usize = 8192;
    let typed = unescape_word(word)?;
    let mut best: Option<(Vec<u8>, bool)> = None;
    let mut consider = |name: &[u8], directory: bool| {
        let better = match &best {
            None => true,
            Some((current, _)) => (name.len(), name) < (current.len(), current.as_slice()),
        };
        if better {
            best = Some((name.to_vec(), directory));
        }
    };
    let prefix: &[u8];
    if command && !typed.contains(&b'/') {
        prefix = &typed;
        for directory in path.split(|&byte| byte == b':') {
            // An empty entry means the current directory; it is never searched while typing.
            if directory.is_empty() || !directory.starts_with(b"/") {
                continue;
            }
            let directory = Path::new(OsStr::from_bytes(directory));
            let Ok(entries) = std::fs::read_dir(directory) else {
                continue;
            };
            for entry in entries.take(ENTRY_LIMIT).flatten() {
                let name = entry.file_name();
                let name = name.as_bytes();
                if name.starts_with(prefix)
                    && accessible_executable(&directory.join(entry.file_name()))
                {
                    if name.len() == prefix.len() {
                        return None;
                    }
                    consider(name, false);
                }
            }
        }
    } else {
        let split = typed.iter().rposition(|&byte| byte == b'/');
        let (folder, base) = match split {
            Some(at) => (&typed[..=at], &typed[at + 1..]),
            None => (&b""[..], &typed[..]),
        };
        prefix = base;
        let directory = if folder.is_empty() {
            Path::new(".").to_path_buf()
        } else if let Some(rest) = folder.strip_prefix(b"~/") {
            if !home.is_absolute() {
                return None;
            }
            home.join(OsStr::from_bytes(rest))
        } else {
            Path::new(OsStr::from_bytes(folder)).to_path_buf()
        };
        let entries = std::fs::read_dir(&directory).ok()?;
        for entry in entries.take(ENTRY_LIMIT).flatten() {
            let name = entry.file_name();
            let name = name.as_bytes();
            if !name.starts_with(prefix) || (name.starts_with(b".") && !prefix.starts_with(b".")) {
                continue;
            }
            let folder = std::fs::metadata(entry.path()).is_ok_and(|metadata| metadata.is_dir());
            if name.len() == prefix.len() && !folder {
                return None;
            }
            consider(name, folder);
        }
    }
    let (name, directory) = best?;
    let mut suffix = Vec::new();
    for &byte in &name[prefix.len()..] {
        if byte < b' ' || byte == 0x7f {
            return None;
        }
        if SHELL_SPECIAL.contains(&byte) {
            suffix.push(b'\\');
        }
        suffix.push(byte);
    }
    if directory {
        suffix.push(b'/');
    }
    (!suffix.is_empty() && suffix.len() <= 1024).then_some(suffix)
}

pub(super) fn resolve_highlight_paths() -> Result<()> {
    let mut frame = Vec::new();
    io::stdin()
        .lock()
        .take(HIGHLIGHT_CONTEXT_LIMIT as u64 + 1)
        .read_to_end(&mut frame)?;
    if frame.len() > HIGHLIGHT_CONTEXT_LIMIT || frame.last() != Some(&0) {
        return Ok(());
    }
    let mut fields = frame[..frame.len() - 1].split(|&byte| byte == 0);
    let (Some(search), Some(path), Some(home)) = (fields.next(), fields.next(), fields.next())
    else {
        return Ok(());
    };
    let home = Path::new(OsStr::from_bytes(home));
    // A reply to O or W starts with its letter, so the shell can tell an answer without entries from
    // a lookup that timed out and printed nothing.
    if search == b"W" {
        io::stdout().write_all(b"W\n")?;
        io::stdout().write_all(&manual_summaries(fields, path, home))?;
        return Ok(());
    }
    if search == b"O" {
        // Each name is a manual page to try in order, such as git-commit before git.
        io::stdout().write_all(b"O\n")?;
        for name in fields {
            let options = manual_options(name, path, home);
            if !options.is_empty() {
                io::stdout().write_all(&options)?;
                break;
            }
        }
        return Ok(());
    }
    if search == b"S" {
        let suffix = fields
            .next()
            .and_then(|item| item.split_first())
            .and_then(|(&kind, word)| suggest_name(kind == b'x', word, path, home));
        io::stdout().write_all(&suffix.unwrap_or_default())?;
        return Ok(());
    }
    let mut results = Vec::new();
    for item in fields {
        let Some((&kind, name)) = item.split_first() else {
            return Ok(());
        };
        if results.len() == HIGHLIGHT_TOKEN_LIMIT || name.is_empty() {
            return Ok(());
        }
        let literal = Path::new(OsStr::from_bytes(name));
        let expanded;
        let target = if let Some(rest) = name.strip_prefix(b"~/") {
            if !home.is_absolute() {
                results.push(b'?');
                continue;
            }
            expanded = home.join(OsStr::from_bytes(rest));
            expanded.as_path()
        } else {
            literal
        };
        let in_path = |check: &dyn Fn(&Path) -> bool| {
            if name.contains(&b'/') {
                check(target)
            } else {
                search == b"1"
                    && path
                        .split(|&byte| byte == b':')
                        .any(|part| check(&Path::new(OsStr::from_bytes(part)).join(literal)))
            }
        };
        let result = match kind {
            b'c' => {
                if in_path(&accessible_executable) {
                    b'e'
                } else {
                    b'm'
                }
            }
            // The command word being typed: 'r' while a command in PATH begins with it.
            b'b' => {
                if in_path(&accessible_executable) {
                    b'e'
                } else if in_path(&begins_a_name) {
                    b'r'
                } else {
                    b'm'
                }
            }
            b'p' | b'a' => existence(target),
            b'o' => match existence(target) {
                b'n' if target
                    .parent()
                    .is_none_or(|parent| parent.as_os_str().is_empty() || parent.is_dir()) =>
                {
                    b'w'
                }
                result => result,
            },
            b'q' => match existence(target) {
                b'n' if begins_a_name(target) => b'r',
                result => result,
            },
            _ => return Ok(()),
        };
        results.push(result);
    }
    io::stdout().write_all(&results)?;
    Ok(())
}

fn drain(
    mut input: impl Read + Send + 'static,
    limit: usize,
) -> std::sync::mpsc::Receiver<Capture> {
    let (sender, receiver) = std::sync::mpsc::sync_channel(1);
    std::thread::spawn(move || {
        let mut output = Vec::new();
        let mut truncated = false;
        let mut buf = [0; 4096];
        let complete = loop {
            let n = match input.read(&mut buf) {
                Ok(n) => n,
                Err(error) if error.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(_) => break false,
            };
            if n == 0 {
                break true;
            }
            let remaining = limit.saturating_sub(output.len());
            truncated |= n > remaining;
            output.extend_from_slice(&buf[..n.min(remaining)]);
        };
        let _ = sender.send(Capture {
            bytes: output,
            truncated,
            complete,
        });
    });
    receiver
}

pub(super) fn run(command: &mut Command, timeout: Duration) -> Result<Output> {
    run_inner(command, timeout, None)
}

fn run_inner(command: &mut Command, timeout: Duration, trace: Option<TracePipe>) -> Result<Output> {
    let _lock = SIGNAL_LOCK
        .lock()
        .map_err(|_| "process signal lock is poisoned")?;
    let signals = SignalGuard::install(false)?;
    let parent = unsafe { libc::getpid() };
    command
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    // Private interactive fixtures must not acquire the caller's terminal.
    // A new session also supplies the process group owned by this manager.
    unsafe {
        command.pre_exec(move || {
            if libc::setsid() < 0 {
                return Err(std::io::Error::last_os_error());
            }
            if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL) != 0 {
                return Err(std::io::Error::last_os_error());
            }
            if libc::getppid() != parent {
                return Err(std::io::Error::from_raw_os_error(libc::ESRCH));
            }
            Ok(())
        });
    }
    let wall_started = Instant::now();
    let mut child = command.spawn()?;
    let pgid = child.id() as libc::pid_t;
    let mut group = OwnedGroup(Some(pgid));
    // A fixture can redirect xtrace onto either stream. Diagnostic runs drain
    // them without retaining previews, even when the trace channel is lost.
    let output_limit = if trace.is_some() { 0 } else { OUTPUT_LIMIT };
    let out = drain(
        child.stdout.take().ok_or("hook stdout unavailable")?,
        output_limit,
    );
    let err = drain(
        child.stderr.take().ok_or("hook stderr unavailable")?,
        output_limit,
    );
    let trace = trace.map(|pipe| {
        let guard = TraceFinished(pipe.finished.clone());
        let input = TraceInput {
            stream: pipe.input,
            finished: pipe.finished,
        };
        drop(pipe.output);
        (crate::trace::drain(input), guard)
    });
    let started = Instant::now();
    let (status, timed_out, interrupted) = loop {
        let signal = INTERRUPTED.load(Ordering::Relaxed);
        if signal != 0 {
            group.stop();
            break (child.wait()?, false, signal);
        }
        if let Some(status) = child.try_wait()? {
            break (status, false, 0);
        }
        if started.elapsed() >= timeout {
            group.stop();
            break (child.wait()?, true, 0);
        }
        std::thread::sleep(Duration::from_millis(10));
    };
    // Stop ordinary background children in this owned process group.
    group.stop();
    if let Some((_, guard)) = &trace {
        guard.0.store(true, Ordering::Relaxed);
    }
    // A process that deliberately leaves the group can retain a pipe. It must
    // not prevent the manager from returning after the owned group is stopped.
    let stdout = out
        .recv_timeout(Duration::from_millis(200))
        .unwrap_or_default();
    let stderr = err
        .recv_timeout(Duration::from_millis(200))
        .unwrap_or_default();
    let trace = trace.map(|(receiver, _guard)| {
        receiver
            .recv_timeout(Duration::from_millis(200))
            .unwrap_or_default()
    });
    // Restore the manager's handlers before the final check: a later signal
    // then has its ordinary effect instead of being swallowed after success.
    drop(signals);
    let signal = interrupted.max(INTERRUPTED.load(Ordering::Relaxed));
    Ok(Output {
        pid: pgid as u32,
        status,
        timed_out,
        interrupted: signal,
        wall_ms: wall_started.elapsed().as_secs_f64() * 1000.0,
        stdout,
        stderr,
        trace,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn failed_capture_is_never_reported_complete() {
        struct BrokenPipe;
        impl Read for BrokenPipe {
            fn read(&mut self, _: &mut [u8]) -> std::io::Result<usize> {
                Err(std::io::Error::other("capture failed"))
            }
        }
        let capture = drain(BrokenPipe, OUTPUT_LIMIT)
            .recv_timeout(Duration::from_secs(1))
            .unwrap();
        assert!(!capture.complete);
    }
}

#[cfg(test)]
mod manual_summaries {
    use super::{absolute_path, parse_summaries};

    #[test]
    fn keeps_only_absolute_path_entries() {
        assert_eq!(
            absolute_path(b"/usr/bin::.:bin:/opt/bin:"),
            std::ffi::OsString::from("/usr/bin:/opt/bin")
        );
    }

    #[test]
    fn reads_the_first_summary_of_each_name() {
        let listing = "ls (1)               - list directory contents\nls (1p)              - list directory contents, POSIX\ngit-add (1)          - Add file\tcontents  to the index\nbroken line\n";
        let summaries = parse_summaries(listing);
        assert_eq!(summaries[0], ("ls", "list directory contents".to_owned()));
        assert_eq!(summaries[1].0, "ls");
        assert_eq!(
            summaries[2],
            ("git-add", "Add file contents to the index".to_owned())
        );
        assert_eq!(summaries.len(), 3);
    }
}

#[cfg(test)]
mod manual_options {
    use super::parse_manual_options;

    #[test]
    fn reads_options_with_their_first_description() {
        let page = "NAME\n     ls - list\n\nDESCRIPTION\n     List files.\n\n     -a, --all\n            do not ignore entries starting with .\n\n     --block-size=SIZE\n            scale sizes by SIZE\n\n     --color[=WHEN]\n            color the output WHEN\n\n     -v, --verbose             increase verbosity\n     -a     again, later\n\n     - a dash in prose is no option\n";
        let options = parse_manual_options(page);
        let find = |name: &str| {
            options
                .iter()
                .find(|(option, _)| option == name)
                .map(|(_, text)| text.as_str())
        };
        assert_eq!(find("-a"), Some("do not ignore entries starting with ."));
        assert_eq!(find("--all"), Some("do not ignore entries starting with ."));
        assert_eq!(find("--block-size"), Some("scale sizes by SIZE"));
        assert_eq!(find("--color"), Some("color the output WHEN"));
        assert_eq!(find("--verbose"), Some("increase verbosity"));
        assert_eq!(
            options.iter().filter(|(option, _)| option == "-a").count(),
            1
        );
        assert!(options.iter().all(|(option, _)| option != "-"));
    }
}
