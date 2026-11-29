pub(super) fn ansi(terminal: bool) -> bool {
    terminal && std::env::var_os("TERM").is_some_and(|term| !term.is_empty() && term != "dumb")
}

pub(super) fn color(terminal: bool) -> bool {
    ansi(terminal) && std::env::var_os("NO_COLOR").is_none_or(|value| value.is_empty())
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
    if enabled && !text.is_empty() {
        format!("\x1b[{code}m{text}\x1b[0m")
    } else {
        text.into()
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
}
