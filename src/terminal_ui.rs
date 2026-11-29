use std::io::{self, IsTerminal};
use std::time::Duration;

/// Signal identity glyphs.
pub(super) const OK: &str = "✓";
pub(super) const FAIL: &str = "✗";
pub(super) const DOT: &str = "·";
pub(super) const CHANGED: &str = "↗";
pub(super) const DASH: &str = "-";

pub(super) fn ansi(terminal: bool) -> bool {
    terminal && std::env::var_os("TERM").is_some_and(|term| !term.is_empty() && term != "dumb")
}

pub(super) fn color(terminal: bool) -> bool {
    ansi(terminal) && std::env::var_os("NO_COLOR").is_none_or(|value| value.is_empty())
}

pub(super) fn stdout_color() -> bool {
    color(io::stdout().is_terminal())
}

pub(super) fn stderr_color() -> bool {
    color(io::stderr().is_terminal())
}

pub(super) fn width(terminal: bool, fd: std::os::fd::RawFd) -> usize {
    if terminal {
        let mut size = std::mem::MaybeUninit::<libc::winsize>::uninit();
        // A successful ioctl initializes the window size.
        if unsafe { libc::ioctl(fd, libc::TIOCGWINSZ, size.as_mut_ptr()) } == 0 {
            let columns = unsafe { size.assume_init() }.ws_col;
            if columns != 0 {
                return columns.into();
            }
        }
    }
    std::env::var("COLUMNS")
        .ok()
        .and_then(|value| value.parse::<usize>().ok())
        .filter(|width| *width > 0)
        .unwrap_or(80)
}

pub(super) fn height(terminal: bool, fd: std::os::fd::RawFd) -> usize {
    if terminal {
        let mut size = std::mem::MaybeUninit::<libc::winsize>::uninit();
        // A successful ioctl initializes the window size.
        if unsafe { libc::ioctl(fd, libc::TIOCGWINSZ, size.as_mut_ptr()) } == 0 {
            let rows = unsafe { size.assume_init() }.ws_row;
            if rows != 0 {
                return rows.into();
            }
        }
    }
    std::env::var("LINES")
        .ok()
        .and_then(|value| value.parse::<usize>().ok())
        .filter(|height| *height > 0)
        .unwrap_or(24)
}

pub(super) fn styled(text: &str, code: &str, enabled: bool) -> String {
    if enabled && !text.is_empty() && !code.is_empty() {
        format!("\x1b[{code}m{text}\x1b[0m")
    } else {
        text.into()
    }
}

pub(super) fn bold(text: &str, enabled: bool) -> String {
    styled(text, "1", enabled)
}

pub(super) fn dim(text: &str, enabled: bool) -> String {
    styled(text, "2", enabled)
}

pub(super) fn accent(text: &str, enabled: bool) -> String {
    styled(text, "36", enabled)
}

pub(super) fn accent_bold(text: &str, enabled: bool) -> String {
    styled(text, "1;36", enabled)
}

pub(super) fn highlight(text: &str, enabled: bool) -> String {
    styled(text, "33", enabled)
}

pub(super) fn ok(text: &str, enabled: bool) -> String {
    styled(text, "32", enabled)
}

pub(super) fn err(text: &str, enabled: bool) -> String {
    styled(text, "31", enabled)
}

pub(super) fn err_bold(text: &str, enabled: bool) -> String {
    styled(text, "1;31", enabled)
}

/// Shortest display prefix for a generation digest or Git commit SHA.
pub(super) fn short_id(hex: &str) -> &str {
    hex.get(..7).unwrap_or(hex)
}

pub(super) fn plural(count: usize, singular: &str, plural: &str) -> String {
    format!("{count} {}", if count == 1 { singular } else { plural })
}

pub(super) fn format_size(bytes: u64) -> String {
    const KIB: f64 = 1024.0;
    const MIB: f64 = 1024.0 * 1024.0;
    const GIB: f64 = 1024.0 * 1024.0 * 1024.0;
    let value = bytes as f64;
    if value >= GIB {
        format!("{:.1} GiB", value / GIB)
    } else if value >= MIB {
        format!("{:.1} MiB", value / MIB)
    } else if value >= KIB {
        format!("{:.0} KiB", value / KIB)
    } else {
        format!("{bytes} B")
    }
}

pub(super) fn format_micros(us: u64) -> String {
    if us == 0 {
        return DASH.into();
    }
    // Same cut-offs as `__binit_fmt_us` in runtime/core.bash, so a value
    // prints the same from the CLI and from the shell.
    if us < 1_000 {
        format!("{us} us")
    } else if us < 9_950 {
        let tenths = (us + 50) / 100;
        format!("{}.{} ms", tenths / 10, tenths % 10)
    } else if us < 999_500 {
        format!("{} ms", (us + 500) / 1_000)
    } else {
        let tenths = (us + 50_000) / 100_000;
        format!("{}.{} s", tenths / 10, tenths % 10)
    }
}

pub(super) fn format_elapsed(duration: Duration) -> String {
    let secs = duration.as_secs_f64();
    if secs < 0.1 {
        format!("{:.2}s", secs)
    } else {
        format!("{secs:.1}s")
    }
}

pub(super) fn load_label(load: &str) -> &str {
    match load {
        "startup" => "startup",
        "prompt" => "first prompt",
        "wait" => "after prompt",
        "completion" => "first tab",
        "command" => "first use",
        "timed" => "timer",
        "event" => "event",
        "watch" => "file change",
        other => other,
    }
}

pub(super) fn heading(title: &str, meta: &str, enabled: bool) -> String {
    if meta.is_empty() {
        bold(title, enabled)
    } else {
        format!(
            "{}{}",
            bold(title, enabled),
            dim(&format!("  {meta}"), enabled)
        )
    }
}

pub(super) fn kv(label: &str, value: &str, label_width: usize, enabled: bool) -> String {
    let padded = format!("{label:<label_width$}");
    format!("  {}  {value}", dim(&padded, enabled))
}

pub(super) fn ready_line(action: &str, snapshot: &str, enabled: bool) -> String {
    format!(
        "{} {}  {}",
        ok(OK, enabled),
        bold(action, enabled),
        dim(&format!("snapshot {}", short_id(snapshot)), enabled)
    )
}

/// The closing line of `sync` and `update`. After progress rows, whose header
/// already says what happened, it only names the new snapshot.
pub(super) fn summary_line(action: &str, snapshot: &str, after_rows: bool) -> String {
    let color = stdout_color();
    if after_rows {
        dim(&format!("  snapshot {}", short_id(snapshot)), color)
    } else {
        ready_line(action, snapshot, color)
    }
}

/// Truncates `line` to at most `max_cols` visible characters, preserving ANSI
/// CSI sequences and closing any open SGR sequence if truncation occurs.
pub(super) fn clip(line: &str, max_cols: usize) -> String {
    let mut out = String::with_capacity(line.len());
    let mut seen = 0usize;
    let mut styled_open = false;
    let mut chars = line.chars().peekable();
    while let Some(ch) = chars.next() {
        if ch == '\x1b' && chars.peek() == Some(&'[') {
            out.push(ch);
            let bracket = chars.next().expect("peeked '['");
            out.push(bracket);
            let mut seq = String::new();
            for next in chars.by_ref() {
                out.push(next);
                seq.push(next);
                if ('@'..='~').contains(&next) {
                    if next == 'm' {
                        styled_open = seq != "0m" && seq != "m";
                    }
                    break;
                }
            }
            continue;
        }
        if seen >= max_cols {
            if styled_open {
                out.push_str("\x1b[0m");
            }
            break;
        }
        out.push(ch);
        seen += 1;
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clip_counts_visible_columns_and_closes_open_sgr() {
        let plain = clip("abcdef", 4);
        assert_eq!(plain, "abcd");
        let colored = clip("\x1b[36mabcdef\x1b[0m", 4);
        assert_eq!(colored, "\x1b[36mabcd\x1b[0m");
        let full = clip("\x1b[36mabcd\x1b[0m", 4);
        assert_eq!(full, "\x1b[36mabcd\x1b[0m");
        let no_color = clip("hello world", 5);
        assert!(!no_color.contains('\x1b'));
    }

    #[test]
    fn formatting_helpers_scale_units_and_trim_ids() {
        assert_eq!(
            short_id("634421367eb111f2be1d5504e8936fb7abdb3a44ee9717241ea69334b2a23de1"),
            "6344213"
        );
        assert_eq!(format_micros(0), "-");
        assert_eq!(format_micros(42), "42 us");
        assert_eq!(format_micros(2_707), "2.7 ms");
        assert_eq!(format_micros(145_865), "146 ms");
        assert_eq!(format_micros(1_450_000), "1.5 s");
        // The shell formatter's cut-offs: no "10.0 ms" and no "1000 ms".
        assert_eq!(format_micros(9_960), "10 ms");
        assert_eq!(format_micros(999_600), "1.0 s");
        assert_eq!(format_size(279), "279 B");
        assert_eq!(format_size(104_448), "102 KiB");
        assert_eq!(format_size(3_250_585), "3.1 MiB");
        assert_eq!(plural(1, "plugin", "plugins"), "1 plugin");
        assert_eq!(plural(3, "plugin", "plugins"), "3 plugins");
    }

    #[test]
    fn signal_helpers_drop_escape_codes_when_disabled() {
        let plain = ready_line("synced 3 plugins", "634421367eb111f2", false);
        assert_eq!(plain, "✓ synced 3 plugins  snapshot 6344213");
        assert!(!plain.contains('\x1b'));
        let colored = ready_line("synced 3 plugins", "634421367eb111f2", true);
        assert!(colored.contains("\x1b[32m✓\x1b[0m"));
    }
}
