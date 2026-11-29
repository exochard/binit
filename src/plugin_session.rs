use crate::{Result, terminal_ui, valid_digest, valid_name};
use std::collections::{BTreeMap, BTreeSet};
use std::io::Write;

pub(super) struct Session<'a> {
    generation: &'a str,
    plugins: BTreeMap<&'a str, (&'a str, &'a str, &'a str)>,
}

impl<'a> Session<'a> {
    pub(super) fn parse(bytes: &'a [u8]) -> Result<Self> {
        let input = std::str::from_utf8(bytes)?;
        let mut fields = input
            .strip_suffix('\0')
            .ok_or("incomplete plugin session")?
            .split('\0');
        let generation = fields
            .next()
            .filter(|value| valid_digest(value))
            .ok_or("invalid shell generation")?;
        let mut plugins = BTreeMap::new();
        while let Some(id) = fields.next() {
            let (Some(state), Some(load), Some(reason)) =
                (fields.next(), fields.next(), fields.next())
            else {
                return Err("incomplete plugin session row".into());
            };
            if !valid_name(id) || reason.len() > 1024 || state.len() > 32 || load.len() > 32 {
                return Err("invalid plugin session row".into());
            }
            if plugins.insert(id, (state, load, reason)).is_some() {
                return Err("duplicate plugin session row".into());
            }
        }
        Ok(Self {
            generation,
            plugins,
        })
    }

    pub(super) fn write_json<'next>(
        &self,
        output: &mut impl Write,
        next_generation: Option<&str>,
        installed: impl IntoIterator<Item = (&'next str, bool, &'next str)>,
    ) -> Result<()> {
        use serde_json::{Value, json};
        let mut rows = BTreeMap::<&str, (Value, Value)>::new();
        for (&id, &(state, load, reason)) in &self.plugins {
            rows.entry(id).or_default().0 = json!({"state": state, "load": load, "reason": reason});
        }
        for (id, enabled, load) in installed {
            rows.entry(id).or_default().1 = json!({"enabled": enabled, "load": load});
        }
        let plugins: Vec<_> = rows
            .into_iter()
            .map(|(id, (current, next))| json!({"id": id, "current": current, "next": next}))
            .collect();
        serde_json::to_writer_pretty(
            &mut *output,
            &json!({
                "schema": 1, "current_generation": self.generation,
                "next_generation": next_generation, "plugins": plugins,
            }),
        )?;
        writeln!(output)?;
        Ok(())
    }

    pub(super) fn write<'next>(
        &self,
        output: &mut impl Write,
        next_generation: Option<&str>,
        installed: impl IntoIterator<Item = (&'next str, bool, &'next str)>,
        width: usize,
        color: bool,
    ) -> Result<()> {
        let installed: BTreeMap<_, _> = installed
            .into_iter()
            .map(|(id, enabled, load)| (id, (enabled, load)))
            .collect();
        let names: BTreeSet<&str> = self
            .plugins
            .keys()
            .copied()
            .chain(installed.keys().copied())
            .collect();
        let width = width.max(24);
        let wide = width >= 74;
        let meta = match next_generation {
            None => "no next snapshot selected".to_owned(),
            Some(id) if id != self.generation => format!(
                "{} {} different snapshots ({} -> {})",
                terminal_ui::plural(names.len(), "plugin", "plugins"),
                terminal_ui::DOT,
                terminal_ui::short_id(self.generation),
                terminal_ui::short_id(id),
            ),
            Some(id) => format!(
                "{} {} snapshot {}",
                terminal_ui::plural(names.len(), "plugin", "plugins"),
                terminal_ui::DOT,
                terminal_ui::short_id(id),
            ),
        };
        writeln!(output, "{}", terminal_ui::heading("plugins", &meta, color))?;
        if names.is_empty() {
            writeln!(output, "  {}", terminal_ui::dim("no plugins", color))?;
            return Ok(());
        }
        if wide {
            let header = format!(
                "  {:<21} {:<13} {:<12} trigger",
                "plugin", "this shell", "next shell"
            );
            writeln!(output, "{}", terminal_ui::dim(&header, color))?;
        }
        for id in names {
            let current = self.plugins.get(id).copied();
            let next = installed.get(id).copied();
            let (state, live_load, reason) = current.unwrap_or(("", "", ""));
            let live_label = match state {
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
            };
            let next_label = match next {
                None if next_generation.is_none() => "none",
                Some((true, _)) => "enabled",
                Some((false, _)) => "disabled",
                None => "removed",
            };
            let next_load = next.map_or("", |(_, load)| load);
            let trigger =
                if !live_load.is_empty() && !next_load.is_empty() && live_load != next_load {
                    format!(
                        "{} / {}",
                        terminal_ui::load_label(live_load),
                        terminal_ui::load_label(next_load)
                    )
                } else {
                    terminal_ui::load_label(if live_load.is_empty() {
                        next_load
                    } else {
                        live_load
                    })
                    .into()
                };
            let failed = matches!(state, "failed" | "unavailable" | "blocked");
            let glyph = if failed {
                terminal_ui::err(terminal_ui::FAIL, color)
            } else if state == "loaded" {
                terminal_ui::ok(terminal_ui::OK, color)
            } else {
                terminal_ui::dim(terminal_ui::DOT, color)
            };
            if wide && id.len() <= 21 && 51 + trigger.len() <= width {
                let live_col = format!("{live_label:<13}");
                let live_styled = if failed {
                    terminal_ui::err(&live_col, color)
                } else if state == "loaded" {
                    terminal_ui::ok(&live_col, color)
                } else {
                    terminal_ui::dim(&live_col, color)
                };
                let next_col = format!("{next_label:<12}");
                let next_styled = if next_label == "removed" {
                    terminal_ui::highlight(&next_col, color)
                } else {
                    terminal_ui::dim(&next_col, color)
                };
                writeln!(
                    output,
                    "{glyph} {id:<21} {live_styled} {next_styled} {}",
                    terminal_ui::accent(&trigger, color)
                )?;
            } else {
                writeln!(output, "{glyph} {}", terminal_ui::bold(id, color))?;
                wrap(
                    output,
                    width,
                    "  ",
                    &format!("{live_label} here · {next_label} next · {trigger}"),
                    |line| line.to_owned(),
                )?;
            }
            if !reason.is_empty() {
                let safe: String = reason
                    .chars()
                    .map(|c| if c.is_control() { ' ' } else { c })
                    .collect();
                wrap(output, width, "  ", &safe, |line| {
                    terminal_ui::err(line, color)
                })?;
            }
            if failed || next.is_none() {
                wrap(output, width, "  ", &format!("binit report {id}"), |line| {
                    terminal_ui::dim(line, color)
                })?;
            } else if current.is_none() || matches!(next, Some((false, _))) {
                wrap(
                    output,
                    width,
                    "  ",
                    &format!("binit inspect {id}"),
                    |line| terminal_ui::dim(line, color),
                )?;
            }
        }
        writeln!(output)?;
        writeln!(
            output,
            "{}",
            terminal_ui::dim("details  binit report ID · binit inspect ID", color)
        )?;
        Ok(())
    }
}

/// Wraps plain `value` to `width` columns and styles each wrapped line, so
/// escape codes never count as width or get split.
fn wrap(
    output: &mut impl Write,
    width: usize,
    indent: &str,
    value: &str,
    style: impl Fn(&str) -> String,
) -> std::io::Result<()> {
    let room = width.saturating_sub(indent.len()).max(1);
    let mut lines: Vec<String> = Vec::new();
    let mut line = String::new();
    let mut column = 0;
    for word in value.split_whitespace() {
        let size = word.chars().count();
        if column > 0 && column + size + 1 > room {
            lines.push(std::mem::take(&mut line));
            column = 0;
        }
        if column > 0 {
            line.push(' ');
            column += 1;
        }
        for character in word.chars() {
            if column == room {
                lines.push(std::mem::take(&mut line));
                column = 0;
            }
            line.push(character);
            column += 1;
        }
    }
    if line.is_empty() && lines.is_empty() {
        return writeln!(output);
    }
    lines.push(line);
    for line in lines {
        writeln!(output, "{indent}{}", style(&line))?;
    }
    Ok(())
}
