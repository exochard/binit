use std::io::{self, IsTerminal};
use std::time::Duration;

/// Signal identity glyphs.
pub(super) const OK: &str = "✓";
pub(super) const FAIL: &str = "✗";
pub(super) const DOT: &str = "·";
pub(super) const CHANGED: &str = "↗";
pub(super) const DASH: &str = "-";

pub(super) fn ansi(terminal: bool) -> bool {
    ansi_from(terminal, |name| std::env::var_os(name))
}

/// `ansi` with the environment passed in: a terminal whose `TERM` is set and not `dumb`.
pub(super) fn ansi_from(terminal: bool, read: impl Fn(&str) -> Option<std::ffi::OsString>) -> bool {
    terminal && read("TERM").is_some_and(|term| !term.is_empty() && term != "dumb")
}

/// Whether `BINIT_REDUCED_MOTION` asks for output that changes only when its state does:
/// set to anything but empty or `0`.
pub(super) fn reduced_motion() -> bool {
    reduced_motion_from(|name| std::env::var_os(name))
}

fn reduced_motion_from(read: impl Fn(&str) -> Option<std::ffi::OsString>) -> bool {
    read("BINIT_REDUCED_MOTION").is_some_and(|value| !value.is_empty() && value != "0")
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

/// Whether the character locale is UTF-8. As in setlocale(3), the first non-empty one of `LC_ALL`,
/// `LC_CTYPE` and `LANG` decides; with none set the locale is C.
pub(super) fn utf8_locale() -> bool {
    utf8_locale_from(|name| std::env::var_os(name))
}

fn utf8_locale_from(read: impl Fn(&str) -> Option<std::ffi::OsString>) -> bool {
    ["LC_ALL", "LC_CTYPE", "LANG"]
        .into_iter()
        .find_map(|name| read(name).filter(|value| !value.is_empty()))
        .is_some_and(|value| {
            let value = value.to_string_lossy().to_ascii_lowercase();
            value.contains("utf-8") || value.contains("utf8")
        })
}

/// Non-ASCII marks used by the structured views, each with the ASCII form a C locale shows.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Glyph {
    Ok,
    Fail,
    Dot,
    Ellipsis,
    Branch,
    Last,
    Pipe,
}

pub(super) fn glyph(glyph: Glyph, utf8: bool) -> &'static str {
    let (unicode, ascii) = match glyph {
        Glyph::Ok => (OK, "+"),
        Glyph::Fail => (FAIL, "x"),
        Glyph::Dot => (DOT, "-"),
        Glyph::Ellipsis => ("\u{2026}", "..."),
        Glyph::Branch => ("\u{251c}\u{2500}", "|-"),
        Glyph::Last => ("\u{2514}\u{2500}", "`-"),
        Glyph::Pipe => ("\u{2502}", "|"),
    };
    if utf8 { unicode } else { ascii }
}

/// What a structured view may use on its output: color, non-ASCII marks and the column count.
#[derive(Clone, Copy, Debug)]
pub(super) struct Style {
    pub(super) color: bool,
    pub(super) utf8: bool,
    pub(super) width: usize,
}

impl Style {
    /// Output to a pipe or file keeps whole lines for grep and friends, unless `COLUMNS` asks
    /// for a width.
    pub(super) fn stdout() -> Self {
        const UNBOUNDED: usize = 1 << 20;
        let terminal = io::stdout().is_terminal();
        let sized = terminal || std::env::var_os("COLUMNS").is_some_and(|value| !value.is_empty());
        Self {
            color: color(terminal),
            utf8: utf8_locale(),
            width: if sized {
                width(terminal, libc::STDOUT_FILENO)
            } else {
                UNBOUNDED
            },
        }
    }

    pub(super) fn glyph(&self, glyph: Glyph) -> &'static str {
        self::glyph(glyph, self.utf8)
    }

    pub(super) fn paint(&self, text: &str, paint: Paint) -> String {
        self::paint(text, paint, self.color)
    }

    /// The separator between facts on a heading line.
    pub(super) fn dot(&self) -> &'static str {
        self.glyph(Glyph::Dot)
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(super) enum Paint {
    #[default]
    Plain,
    Bold,
    Dim,
    Accent,
    Heading,
    Ok,
    Warn,
    Err,
}

pub(super) fn paint(text: &str, paint: Paint, enabled: bool) -> String {
    let code = match paint {
        Paint::Plain => "",
        Paint::Bold => "1",
        Paint::Dim => "2",
        Paint::Accent => "36",
        Paint::Heading => "1;36",
        Paint::Ok => "32",
        Paint::Warn => "33",
        Paint::Err => "31",
    };
    styled(text, code, enabled)
}

/// How a plugin or check state reads: green when in effect, yellow while it waits, red when it
/// failed, dim when it is off. The word itself carries the meaning without color.
pub(super) fn state_paint(state: &str) -> Paint {
    match state {
        "loaded" | "active" | "ready" | "enabled" | "passed" => Paint::Ok,
        "waiting" | "pending" | "loading" | "checking" => Paint::Warn,
        "failed" | "unavailable" | "blocked" | "missing" => Paint::Err,
        _ => Paint::Dim,
    }
}

pub(super) fn badge(state: &str, enabled: bool) -> String {
    paint(state, state_paint(state), enabled)
}

/// The mark at the start of a table row for a state.
pub(super) fn state_mark(state: &str, utf8: bool) -> Cell {
    match state_paint(state) {
        Paint::Ok => Cell::new(glyph(Glyph::Ok, utf8), Paint::Ok),
        Paint::Err => Cell::new(glyph(Glyph::Fail, utf8), Paint::Err),
        _ => Cell::new(glyph(Glyph::Dot, utf8), Paint::Dim),
    }
}

/// A bold title with dim facts after it, as `heading` draws it; when the line would not fit,
/// the facts move below the title, wrapped.
pub(super) fn title_lines(title: &str, meta: &str, style: &Style) -> Vec<String> {
    if columns(title) + 2 + columns(meta) <= style.width || meta.is_empty() {
        return vec![heading(title, meta, style.color)];
    }
    // Facts break at their separators, so `outside shell` stays on one line.
    let room = style.width.saturating_sub(2);
    let separator = format!(" {} ", style.dot());
    let mut rows: Vec<String> = Vec::new();
    for fact in meta.split(separator.as_str()) {
        match rows.last_mut() {
            Some(row) if columns(row) + columns(&separator) + columns(fact) <= room => {
                row.push_str(&separator);
                row.push_str(fact);
            }
            _ => rows.extend(wrap(fact, room)),
        }
    }
    let mut lines = vec![bold(title, style.color)];
    lines.extend(rows.iter().map(|row| dim(&format!("  {row}"), style.color)));
    lines
}

/// A section title, as in `plugins` or `options`.
pub(super) fn section(title: &str, enabled: bool) -> String {
    paint(title, Paint::Heading, enabled)
}

fn columns(text: &str) -> usize {
    text.chars().count()
}

/// Shortens plain text to `max` columns, ending it with an ellipsis when it was cut.
pub(super) fn shorten(text: &str, max: usize, utf8: bool) -> String {
    if columns(text) <= max {
        return text.to_owned();
    }
    let mark = glyph(Glyph::Ellipsis, utf8);
    let keep = max.saturating_sub(columns(mark));
    if keep == 0 {
        return text.chars().take(max).collect();
    }
    let mut out: String = text.chars().take(keep).collect();
    out.push_str(mark);
    out
}

fn pad(text: &str, width: usize) -> String {
    let fill = width.saturating_sub(columns(text));
    format!("{text}{}", " ".repeat(fill))
}

/// Word wrap for plain text; a word longer than the width, such as a path, is split across lines.
pub(super) fn wrap(text: &str, width: usize) -> Vec<String> {
    let width = width.max(1);
    let mut lines = Vec::new();
    let mut line = String::new();
    let mut words = Vec::new();
    for word in text.split(' ').filter(|word| !word.is_empty()) {
        let chars: Vec<char> = word.chars().collect();
        words.extend(
            chars
                .chunks(width)
                .map(|chunk| chunk.iter().collect::<String>()),
        );
    }
    for word in &words {
        if !line.is_empty() && columns(&line) + 1 + columns(word) > width {
            lines.push(std::mem::take(&mut line));
        }
        if !line.is_empty() {
            line.push(' ');
        }
        line.push_str(word);
    }
    if !line.is_empty() || lines.is_empty() {
        lines.push(line);
    }
    lines
}

#[derive(Clone, Debug)]
pub(super) struct Cell {
    pub(super) text: String,
    pub(super) paint: Paint,
}

impl Cell {
    pub(super) fn new(text: impl Into<String>, paint: Paint) -> Self {
        Self {
            text: text.into(),
            paint,
        }
    }

    pub(super) fn plain(text: impl Into<String>) -> Self {
        Self::new(text, Paint::Plain)
    }
}

/// Rows of aligned columns under lowercase headers. When the rows are wider than the terminal,
/// the widest column gives up columns first, and its cells end in an ellipsis.
#[derive(Default)]
pub(super) struct Table {
    headers: Vec<String>,
    rows: Vec<(Option<Cell>, Vec<Cell>)>,
    right: Vec<usize>,
    optional: Vec<usize>,
}

impl Table {
    pub(super) fn new(headers: &[&str]) -> Self {
        Self {
            headers: headers.iter().map(|header| (*header).to_owned()).collect(),
            ..Self::default()
        }
    }

    /// Right-aligns a column, as for times and counts.
    pub(super) fn align_right(mut self, column: usize) -> Self {
        self.right.push(column);
        self
    }

    /// A row; `mark` is a one-column state mark drawn in the indent.
    pub(super) fn row(&mut self, mark: Option<Cell>, cells: Vec<Cell>) {
        self.rows.push((mark, cells));
    }

    /// Lets a column drop out, rightmost first, when the table is wider than the terminal.
    pub(super) fn optional(mut self, column: usize) -> Self {
        self.optional.push(column);
        self
    }

    /// The columns shown and the width of each, by column index.
    fn widths(&self, available: usize) -> (Vec<usize>, Vec<usize>) {
        let count = self
            .rows
            .iter()
            .map(|(_, cells)| cells.len())
            .chain([self.headers.len()])
            .max()
            .unwrap_or(0);
        let mut widths = vec![0; count];
        for (index, header) in self.headers.iter().enumerate() {
            widths[index] = columns(header);
        }
        for (_, cells) in &self.rows {
            for (index, cell) in cells.iter().enumerate() {
                widths[index] = widths[index].max(columns(&cell.text));
            }
        }
        let mut shown: Vec<usize> = (0..count).collect();
        let total = |shown: &[usize], widths: &[usize]| {
            shown.iter().map(|index| widths[*index]).sum::<usize>()
                + 2 * shown.len().saturating_sub(1)
        };
        let mut optional = self.optional.clone();
        optional.sort_unstable();
        while total(&shown, &widths) > available {
            let Some(column) = optional.pop() else {
                break;
            };
            shown.retain(|index| *index != column);
        }
        const NARROWEST: usize = 4;
        loop {
            let total = total(&shown, &widths);
            if total <= available {
                break;
            }
            let Some(&widest) = shown.iter().max_by_key(|index| widths[**index]) else {
                break;
            };
            let width = widths[widest];
            if width <= NARROWEST {
                break;
            }
            widths[widest] = width - (total - available).min(width - NARROWEST);
        }
        (shown, widths)
    }

    fn cell(
        &self,
        text: &str,
        paint: Paint,
        index: usize,
        width: usize,
        last: bool,
        style: &Style,
    ) -> String {
        let text = shorten(text, width, style.utf8);
        let fill = " ".repeat(width.saturating_sub(columns(&text)));
        let painted = style.paint(&text, paint);
        if self.right.contains(&index) {
            format!("{fill}{painted}")
        } else if last {
            painted
        } else {
            format!("{painted}{fill}")
        }
    }

    pub(super) fn render(&self, style: &Style) -> Vec<String> {
        let (shown, widths) = self.widths(style.width.saturating_sub(2));
        let last = shown.last().copied();
        let mut lines = Vec::new();
        if self.headers.iter().any(|header| !header.is_empty()) {
            let header = shown
                .iter()
                .map(|&index| {
                    let text = self.headers.get(index).map_or("", String::as_str);
                    self.cell(
                        text,
                        Paint::Plain,
                        index,
                        widths[index],
                        Some(index) == last,
                        style,
                    )
                })
                .collect::<Vec<_>>()
                .join("  ");
            lines.push(format!("  {}", style.paint(header.trim_end(), Paint::Dim)));
        }
        for (mark, cells) in &self.rows {
            let row = shown
                .iter()
                .map(|&index| {
                    let (text, paint) = cells
                        .get(index)
                        .map_or(("", Paint::Plain), |cell| (cell.text.as_str(), cell.paint));
                    self.cell(
                        text,
                        paint,
                        index,
                        widths[index],
                        Some(index) == last,
                        style,
                    )
                })
                .collect::<Vec<_>>()
                .join("  ");
            let lead = match mark {
                Some(mark) => format!("{} ", style.paint(&mark.text, mark.paint)),
                None => "  ".to_owned(),
            };
            lines.push(clip(format!("{lead}{row}").trim_end(), style.width));
        }
        lines
    }
}

/// Aligned `label  value` rows in the `kv` layout, with long plain values wrapped under their
/// column.
pub(super) fn kv_block(rows: &[(&str, String)], style: &Style) -> Vec<String> {
    kv_block_at(rows, 0, style)
}

/// [`kv_block`] with labels at least `label_width` wide.
pub(super) fn kv_block_at(
    rows: &[(&str, String)],
    label_width: usize,
    style: &Style,
) -> Vec<String> {
    let label_width = rows
        .iter()
        .map(|(label, _)| columns(label))
        .max()
        .unwrap_or(0)
        .max(label_width);
    let value_width = style.width.saturating_sub(label_width + 4).max(12);
    let mut lines = Vec::new();
    for (label, value) in rows {
        let parts = if value.contains('\x1b') || columns(value) <= value_width {
            vec![value.clone()]
        } else {
            wrap(value, value_width)
        };
        for (number, part) in parts.iter().enumerate() {
            if number == 0 {
                lines.push(kv(label, part, label_width, style.color));
            } else {
                lines.push(format!("  {}  {part}", " ".repeat(label_width)));
            }
        }
    }
    lines
}

/// A term and its description per row, as in the options list of a manual page. Descriptions
/// wrap under their column; when the terminal is too narrow for two columns, each description
/// goes below its term.
pub(super) fn definitions(rows: &[(String, String)], style: &Style) -> Vec<String> {
    definitions_at(rows, 0, style)
}

/// [`definitions`] with terms at least `term_width` wide, so that several lists line up.
pub(super) fn definitions_at(
    rows: &[(String, String)],
    term_width: usize,
    style: &Style,
) -> Vec<String> {
    const NARROWEST: usize = 16;
    let term_width = rows
        .iter()
        .map(|(term, _)| columns(term))
        .max()
        .unwrap_or(0)
        .max(term_width);
    let room = style.width.saturating_sub(term_width + 4);
    let mut lines = Vec::new();
    for (term, description) in rows {
        let term_text = style.paint(term, Paint::Bold);
        if room >= NARROWEST {
            for (number, part) in wrap(description, room).iter().enumerate() {
                let lead = if number == 0 {
                    format!("{term_text}{}", " ".repeat(term_width - columns(term)))
                } else {
                    " ".repeat(term_width)
                };
                let part = style.paint(part, Paint::Dim);
                lines.push(format!("  {lead}  {part}").trim_end().to_owned());
            }
        } else {
            lines.push(format!("  {term_text}"));
            for part in wrap(description, style.width.saturating_sub(4).max(1)) {
                lines.push(format!("    {}", style.paint(&part, Paint::Dim)));
            }
        }
    }
    lines
}

/// Wraps a line at spaces, indenting continuation lines by `hang` columns.
pub(super) fn hanging(text: &str, hang: usize, width: usize) -> Vec<String> {
    let mut lines = Vec::new();
    let mut rest = text;
    let mut limit = width;
    while columns(rest) > limit {
        let cut = rest
            .char_indices()
            .take_while(|(index, _)| columns(&rest[..*index]) <= limit)
            .filter(|(_, ch)| *ch == ' ')
            .map(|(index, _)| index)
            .last();
        let Some(cut) = cut.filter(|cut| *cut > 0) else {
            break;
        };
        lines.push(rest[..cut].to_owned());
        rest = rest[cut..].trim_start();
        limit = width.saturating_sub(hang).max(1);
    }
    lines.push(rest.to_owned());
    lines
        .into_iter()
        .enumerate()
        .map(|(number, line)| {
            if number == 0 {
                line
            } else {
                format!("{}{line}", " ".repeat(hang))
            }
        })
        .collect()
}

/// One node of an ownership tree: a label, an optional value aligned among its siblings, and
/// children drawn below it with `├─` and `└─`.
#[derive(Clone, Debug, Default)]
pub(super) struct Node {
    pub(super) label: String,
    pub(super) value: String,
    pub(super) paint: Paint,
    pub(super) children: Vec<Node>,
}

impl Node {
    pub(super) fn leaf(label: impl Into<String>, value: impl Into<String>, paint: Paint) -> Self {
        Self {
            label: label.into(),
            value: value.into(),
            paint,
            children: Vec::new(),
        }
    }
}

pub(super) fn tree(nodes: &[Node], style: &Style) -> Vec<String> {
    let mut lines = Vec::new();
    tree_into(nodes, "", style, &mut lines);
    lines
}

fn tree_into(nodes: &[Node], prefix: &str, style: &Style, lines: &mut Vec<String>) {
    let label_width = nodes
        .iter()
        .filter(|node| !node.value.is_empty())
        .map(|node| columns(&node.label))
        .max()
        .unwrap_or(0);
    for (index, node) in nodes.iter().enumerate() {
        let last = index + 1 == nodes.len();
        let head = format!(
            "{prefix}{} ",
            style.glyph(if last { Glyph::Last } else { Glyph::Branch })
        );
        let below = if last {
            format!("{prefix}   ")
        } else {
            format!("{prefix}{}  ", style.glyph(Glyph::Pipe))
        };
        if node.value.is_empty() {
            let line = format!("{}{}", style.paint(&head, Paint::Dim), node.label);
            lines.push(clip(&line, style.width));
        } else {
            let lead = columns(&head) + label_width + 2;
            let room = style.width.saturating_sub(lead).max(8);
            for (number, part) in wrap(&node.value, room).iter().enumerate() {
                let part = style.paint(&shorten(part, room, style.utf8), node.paint);
                let line = if number == 0 {
                    format!(
                        "{}{}  {part}",
                        style.paint(&head, Paint::Dim),
                        pad(&node.label, label_width)
                    )
                } else {
                    format!(
                        "{}{}{part}",
                        style.paint(&below, Paint::Dim),
                        " ".repeat(lead - columns(&below))
                    )
                };
                lines.push(clip(&line, style.width));
            }
        }
        tree_into(&node.children, &below, style, lines);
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

    fn style(width: usize, color: bool, utf8: bool) -> Style {
        Style { color, utf8, width }
    }

    #[test]
    fn locale_decides_glyphs_in_setlocale_order() {
        let env = |pairs: &'static [(&'static str, &'static str)]| {
            move |name: &str| {
                pairs
                    .iter()
                    .find(|(key, _)| *key == name)
                    .map(|(_, value)| std::ffi::OsString::from(value))
            }
        };
        assert!(utf8_locale_from(env(&[("LANG", "en_US.UTF-8")])));
        assert!(utf8_locale_from(env(&[
            ("LC_CTYPE", "C.utf8"),
            ("LANG", "C")
        ])));
        assert!(!utf8_locale_from(env(&[
            ("LC_ALL", "C"),
            ("LANG", "en_US.UTF-8")
        ])));
        assert!(utf8_locale_from(env(&[
            ("LC_ALL", ""),
            ("LANG", "de_DE.Utf-8")
        ])));
        assert!(!utf8_locale_from(env(&[])));
        for glyph_kind in [
            Glyph::Ok,
            Glyph::Fail,
            Glyph::Dot,
            Glyph::Ellipsis,
            Glyph::Branch,
            Glyph::Last,
            Glyph::Pipe,
        ] {
            assert!(glyph(glyph_kind, false).is_ascii(), "{glyph_kind:?}");
            assert!(!glyph(glyph_kind, true).is_ascii(), "{glyph_kind:?}");
        }
    }

    #[test]
    fn table_aligns_columns_and_clips_the_widest_to_the_terminal() {
        let mut table = Table::new(&["plugin", "state", "reason"]);
        table.row(
            Some(state_mark("loaded", true)),
            vec![
                Cell::plain("git-prompt"),
                Cell::plain("loaded"),
                Cell::plain(""),
            ],
        );
        table.row(
            Some(state_mark("failed", true)),
            vec![
                Cell::plain("nvm"),
                Cell::plain("failed"),
                Cell::plain("missing command: node and several other words"),
            ],
        );
        let wide = table.render(&style(80, false, true));
        assert_eq!(wide[0], "  plugin      state   reason");
        assert_eq!(wide[1], "✓ git-prompt  loaded");
        assert_eq!(
            wide[2],
            "✗ nvm         failed  missing command: node and several other words"
        );
        let mut ascii = Table::new(&["plugin", "state", "reason"]);
        ascii.row(
            Some(state_mark("failed", false)),
            vec![
                Cell::plain("nvm"),
                Cell::plain("failed"),
                Cell::plain("missing command: node and several other words"),
            ],
        );
        let narrow = ascii.render(&style(40, false, false));
        assert!(
            narrow.iter().all(|line| line.chars().count() <= 40),
            "{narrow:?}"
        );
        assert_eq!(narrow[1], "x nvm     failed  missing command: no...");
        assert!(narrow.iter().all(|line| line.is_ascii()));
        assert!(narrow.iter().all(|line| !line.contains('\x1b')));
        let colored = table.render(&style(80, true, true));
        assert!(colored[1].contains("\x1b[32m✓\x1b[0m"));
    }

    #[test]
    fn optional_columns_drop_before_others_clip() {
        let mut table = Table::new(&["plugin", "load", "reason"]).optional(2);
        table.row(
            None,
            vec![
                Cell::plain("gamma"),
                Cell::plain("first prompt"),
                Cell::plain("missing command: tool"),
            ],
        );
        assert_eq!(
            table.render(&style(80, false, true)),
            [
                "  plugin  load          reason",
                "  gamma   first prompt  missing command: tool"
            ]
        );
        assert_eq!(
            table.render(&style(24, false, true)),
            ["  plugin  load", "  gamma   first prompt"]
        );
    }

    #[test]
    fn right_aligned_columns_pad_on_the_left() {
        let mut table = Table::new(&["plugin", "time"]).align_right(1);
        table.row(None, vec![Cell::plain("a"), Cell::plain("2.7 ms")]);
        table.row(None, vec![Cell::plain("bb"), Cell::plain("-")]);
        assert_eq!(
            table.render(&style(80, false, true)),
            ["  plugin    time", "  a       2.7 ms", "  bb           -"]
        );
    }

    #[test]
    fn tree_draws_branches_with_an_ascii_fallback() {
        let nodes = vec![
            Node::leaf("functions", "one two three", Paint::Plain),
            Node {
                label: "hooks".into(),
                children: vec![Node::leaf("prompt", "", Paint::Plain)],
                ..Node::default()
            },
        ];
        assert_eq!(
            tree(&nodes, &style(80, false, true)),
            ["├─ functions  one two three", "└─ hooks", "   └─ prompt"]
        );
        let ascii = tree(&nodes, &style(24, false, false));
        assert_eq!(
            ascii,
            [
                "|- functions  one two",
                "|             three",
                "`- hooks",
                "   `- prompt"
            ]
        );
        assert!(tree(&nodes, &style(80, true, true))[0].contains("\x1b[2m├─ \x1b[0m"));
    }

    #[test]
    fn badges_color_only_when_enabled() {
        assert_eq!(badge("failed", false), "failed");
        assert_eq!(badge("failed", true), "\x1b[31mfailed\x1b[0m");
        assert_eq!(badge("loaded", true), "\x1b[32mloaded\x1b[0m");
        assert_eq!(badge("waiting", true), "\x1b[33mwaiting\x1b[0m");
        assert_eq!(badge("unloaded", true), "\x1b[2munloaded\x1b[0m");
        for state in [
            "loaded", "ready", "waiting", "disabled", "failed", "active", "pending", "unloaded",
        ] {
            assert_eq!(badge(state, false), state);
        }
        assert_eq!(shorten("abcdef", 4, true), "abc…");
        assert_eq!(shorten("abcdef", 2, false), "ab");
        assert_eq!(wrap("one two three", 7), ["one two", "three"]);
        assert_eq!(wrap("/usr/local/bin x", 6), ["/usr/l", "ocal/b", "in x"]);
        let block = kv_block(
            &[("source", "a b c d".into()), ("pin", "x".into())],
            &style(17, false, true),
        );
        assert_eq!(block, ["  source  a b c d", "  pin     x"]);
    }

    #[test]
    fn titles_move_their_facts_below_when_narrow() {
        assert_eq!(
            title_lines(
                "plugins",
                "5 plugins · snapshot 71b6016",
                &style(80, false, true)
            ),
            ["plugins  5 plugins · snapshot 71b6016"]
        );
        assert_eq!(
            title_lines(
                "plugins",
                "5 plugins - snapshot 71b6016 - outside shell",
                &style(30, false, false)
            ),
            [
                "plugins",
                "  5 plugins - snapshot 71b6016",
                "  outside shell"
            ]
        );
    }

    #[test]
    fn definitions_wrap_and_fall_below_their_term_when_narrow() {
        let rows = vec![
            (
                "--jobs N".to_owned(),
                "parallel fetches (default 4)".to_owned(),
            ),
            ("--check".to_owned(), "preview Git moves".to_owned()),
        ];
        assert_eq!(
            definitions(&rows, &style(80, false, true)),
            [
                "  --jobs N  parallel fetches (default 4)",
                "  --check   preview Git moves"
            ]
        );
        assert_eq!(
            definitions(&rows, &style(30, false, true)),
            [
                "  --jobs N  parallel fetches",
                "            (default 4)",
                "  --check   preview Git moves"
            ]
        );
        assert_eq!(
            definitions(&rows, &style(20, false, true))[..2],
            ["  --jobs N", "    parallel fetches"]
        );
        assert_eq!(
            hanging("usage: binit update [--check | --stage] [--jobs N]", 13, 30),
            [
                "usage: binit update [--check |",
                "             --stage] [--jobs",
                "             N]"
            ]
        );
    }

    #[test]
    fn dumb_terminals_get_no_escapes_and_motion_reduces_on_request() {
        let env = |pairs: &'static [(&'static str, &'static str)]| {
            move |name: &str| {
                pairs
                    .iter()
                    .find(|(key, _)| *key == name)
                    .map(|(_, value)| std::ffi::OsString::from(value))
            }
        };
        assert!(ansi_from(true, env(&[("TERM", "xterm-256color")])));
        assert!(!ansi_from(true, env(&[("TERM", "dumb")])));
        assert!(!ansi_from(true, env(&[("TERM", "")])));
        assert!(!ansi_from(true, env(&[])));
        assert!(!ansi_from(false, env(&[("TERM", "xterm-256color")])));

        assert!(reduced_motion_from(env(&[("BINIT_REDUCED_MOTION", "1")])));
        assert!(reduced_motion_from(env(&[("BINIT_REDUCED_MOTION", "yes")])));
        assert!(!reduced_motion_from(env(&[("BINIT_REDUCED_MOTION", "0")])));
        assert!(!reduced_motion_from(env(&[("BINIT_REDUCED_MOTION", "")])));
        assert!(!reduced_motion_from(env(&[])));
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
