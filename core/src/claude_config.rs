//! Points one entry of Claude Code's MCP server list (`mcpServers` at the top of `~/.claude.json`) at a
//! program ModNest installed, and puts the original back on uninstall.
//!
//! The file is large and Claude Code rewrites it often, so this edits the text of that one value only:
//! everything else stays byte-for-byte as it was, and the result is checked by parsing it again.
use anyhow::{anyhow, bail, Context, Result};
use serde_json::Value;
use std::path::{Path, PathBuf};

/// Where Claude Code keeps its settings. `MODNEST_CLAUDE_CONFIG` overrides it; while `MODNEST_DATA_DIR`
/// is set (tests, a copy of the data) it defaults to a file inside that folder, never the real one.
pub fn config_path() -> Option<PathBuf> {
    if let Some(p) = std::env::var_os("MODNEST_CLAUDE_CONFIG") {
        return Some(p.into());
    }
    if let Some(d) = std::env::var_os("MODNEST_DATA_DIR") {
        return Some(PathBuf::from(d).join("claude.json"));
    }
    std::env::var_os("USERPROFILE").map(|h| PathBuf::from(h).join(".claude.json"))
}

/// Byte range of one JSON value starting at `i` (after whitespace).
fn value_end(t: &[u8], mut i: usize) -> Result<usize> {
    match t.get(i) {
        Some(b'"') => string_end(t, i),
        Some(b'{') | Some(b'[') => {
            let mut depth = 0usize;
            while i < t.len() {
                match t[i] {
                    b'"' => {
                        i = string_end(t, i)?;
                        continue;
                    }
                    b'{' | b'[' => depth += 1,
                    b'}' | b']' => {
                        depth -= 1;
                        if depth == 0 {
                            return Ok(i + 1);
                        }
                    }
                    _ => {}
                }
                i += 1;
            }
            bail!("unclosed object")
        }
        Some(_) => {
            while i < t.len() && !matches!(t[i], b',' | b'}' | b']') && !t[i].is_ascii_whitespace() {
                i += 1;
            }
            Ok(i)
        }
        None => bail!("unexpected end"),
    }
}

/// End (exclusive) of the string starting with the quote at `i`.
fn string_end(t: &[u8], mut i: usize) -> Result<usize> {
    i += 1;
    while i < t.len() {
        match t[i] {
            b'\\' => i += 2,
            b'"' => return Ok(i + 1),
            _ => i += 1,
        }
    }
    bail!("unclosed string")
}

fn skip_ws(t: &[u8], mut i: usize) -> usize {
    while i < t.len() && t[i].is_ascii_whitespace() {
        i += 1;
    }
    i
}

struct Member {
    key: String,
    key_start: usize,
    value_start: usize,
    value_end: usize,
}

/// The members of the object whose `{` is at `open`, and the index of its `}`.
fn members(text: &str, open: usize) -> Result<(Vec<Member>, usize)> {
    let t = text.as_bytes();
    if t.get(open) != Some(&b'{') {
        bail!("not an object");
    }
    let mut out = Vec::new();
    let mut i = skip_ws(t, open + 1);
    if t.get(i) == Some(&b'}') {
        return Ok((out, i));
    }
    loop {
        if t.get(i) != Some(&b'"') {
            bail!("expected a key");
        }
        let key_end = string_end(t, i)?;
        let key: String = serde_json::from_str(&text[i..key_end])?;
        let colon = skip_ws(t, key_end);
        if t.get(colon) != Some(&b':') {
            bail!("expected ':'");
        }
        let vs = skip_ws(t, colon + 1);
        let ve = value_end(t, vs)?;
        out.push(Member { key, key_start: i, value_start: vs, value_end: ve });
        let next = skip_ws(t, ve);
        match t.get(next) {
            Some(b',') => i = skip_ws(t, next + 1),
            Some(b'}') => return Ok((out, next)),
            _ => bail!("expected ',' or '}}'"),
        }
    }
}

/// Indentation (spaces/tabs) of the line that contains byte `at`.
fn indent_at(text: &str, at: usize) -> String {
    let line_start = text[..at].rfind('\n').map(|i| i + 1).unwrap_or(0);
    text[line_start..at].chars().take_while(|c| *c == ' ' || *c == '\t').collect()
}

/// `value` pretty-printed, with every line after the first indented by `indent`, joined with `nl`.
fn render(value: &Value, indent: &str, nl: &str) -> String {
    let pretty = serde_json::to_string_pretty(value).unwrap_or_else(|_| "null".into());
    pretty.lines().enumerate().map(|(n, l)| if n == 0 { l.to_string() } else { format!("{indent}{l}") }).collect::<Vec<_>>().join(nl)
}

/// Sets (adds or replaces) `mcpServers.<name>` at the top level of the Claude config text.
/// Nothing else in the text changes. Nested `mcpServers` (per project) are left alone.
pub fn set_server(text: &str, name: &str, value: &Value) -> Result<String> {
    let t = text.as_bytes();
    // Keep the file's own line endings.
    let nl = if text.contains("\r\n") { "\r\n" } else { "\n" };
    let open = skip_ws(t, 0);
    let (top, top_close) = members(text, open).context("~/.claude.json isn't a JSON object")?;
    let out = match top.iter().find(|m| m.key == "mcpServers") {
        Some(servers) => {
            if t.get(servers.value_start) != Some(&b'{') {
                bail!("\"mcpServers\" isn't an object");
            }
            let (list, close) = members(text, servers.value_start)?;
            match list.iter().find(|m| m.key == name) {
                Some(m) => {
                    let ind = indent_at(text, m.key_start);
                    format!("{}{}{}", &text[..m.value_start], render(value, &ind, nl), &text[m.value_end..])
                }
                None => match list.last() {
                    Some(last) => {
                        let ind = indent_at(text, last.key_start);
                        let entry = format!(",{nl}{ind}{}: {}", serde_json::to_string(name)?, render(value, &ind, nl));
                        format!("{}{}{}", &text[..last.value_end], entry, &text[last.value_end..])
                    }
                    None => {
                        let outer = indent_at(text, servers.key_start);
                        let ind = format!("{outer}  ");
                        let body = format!("{{{nl}{ind}{}: {}{nl}{outer}}}", serde_json::to_string(name)?, render(value, &ind, nl));
                        format!("{}{}{}", &text[..servers.value_start], body, &text[close + 1..])
                    }
                },
            }
        }
        None => {
            let ind = top.last().map(|m| indent_at(text, m.key_start)).unwrap_or_else(|| "  ".into());
            let block = format!("{}: {{{nl}{ind}  {}: {}{nl}{ind}}}", serde_json::to_string("mcpServers")?, serde_json::to_string(name)?, render(value, &format!("{ind}  "), nl));
            match top.last() {
                Some(last) => format!("{},{nl}{ind}{block}{}", &text[..last.value_end], &text[last.value_end..]),
                None => format!("{}{nl}{ind}{block}{nl}{}", &text[..top_close], &text[top_close..]),
            }
        }
    };
    // Check: the new text parses, has the entry, and nothing else changed.
    let mut want: Value = serde_json::from_str(text)?;
    want.as_object_mut().ok_or_else(|| anyhow!("not an object"))?.entry("mcpServers").or_insert_with(|| Value::Object(Default::default()));
    want["mcpServers"][name] = value.clone();
    let got: Value = serde_json::from_str(&out).context("edit produced invalid JSON")?;
    if got != want {
        bail!("edit changed more than mcpServers.{name}");
    }
    Ok(out)
}

/// The current `mcpServers.<name>` entry, if any.
pub fn get_server(text: &str, name: &str) -> Option<Value> {
    serde_json::from_str::<Value>(text).ok()?.get("mcpServers")?.get(name).cloned()
}

/// Reads the file, sets the entry, keeps a one-time backup (`.claude.json.modnest-backup`), writes through a
/// temporary file and checks the result. A missing file is created with just this entry.
pub fn write_server(path: &Path, name: &str, value: &Value) -> Result<()> {
    let read = || match std::fs::read_to_string(path) {
        Ok(t) => Ok(Some(t)),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(None),
        Err(e) => Err(e).with_context(|| format!("Could not read {}", path.display())),
    };
    // Claude Code saves this file often. If it saved while we were editing, start again from its version
    // so its change isn't lost.
    for _ in 0..5 {
        let before = read()?;
        let text = before.clone().unwrap_or_else(|| "{}\n".to_string());
        let new = set_server(&text, name, value)?;
        if new == text {
            return Ok(());
        }
        if before.is_some() {
            let backup = PathBuf::from(format!("{}.modnest-backup", path.display()));
            if !backup.exists() {
                std::fs::copy(path, &backup).context("Could not back up the Claude config")?;
            }
        }
        let tmp = PathBuf::from(format!("{}.modnest-tmp", path.display()));
        std::fs::write(&tmp, &new).context("Could not write the Claude config")?;
        if read()? != before {
            let _ = std::fs::remove_file(&tmp);
            std::thread::sleep(std::time::Duration::from_millis(150));
            continue;
        }
        std::fs::rename(&tmp, path).context("Could not replace the Claude config")?;
        if read_server(path, name).as_ref() == Some(value) {
            return Ok(());
        }
    }
    bail!("Claude Code kept changing its settings file, so ModNest couldn't update it. Try again in a moment.")
}

pub fn read_server(path: &Path, name: &str) -> Option<Value> {
    get_server(&std::fs::read_to_string(path).ok()?, name)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    const SAMPLE: &str = r#"{
  "numStartups": 1,
  "tips": "put \"mcpServers\" here {not really}",
  "projects": {
    "C:/x": {
      "mcpServers": {
        "Roblox_Studio": {"type": "stdio", "command": "decoy"}
      }
    }
  },
  "mcpServers": {
    "Roblox_Studio": {
      "type": "stdio",
      "command": "cmd.exe",
      "args": [
        "/c",
        "cd /d %LOCALAPPDATA%\\Roblox && .\\mcp.bat"
      ],
      "env": {}
    },
    "other": {
      "type": "stdio",
      "command": "x"
    }
  },
  "last": [1, 2, {"a": "]"}]
}
"#;

    fn ours() -> Value {
        json!({"type": "stdio", "command": "C:\\Users\\me\\AppData\\Local\\Roblox\\ModNest\\studio-mcp-plus\\studio-mcp-plus.exe", "args": [], "env": {}})
    }

    #[test]
    fn replaces_only_the_top_level_entry() {
        let out = set_server(SAMPLE, "Roblox_Studio", &ours()).unwrap();
        assert_eq!(get_server(&out, "Roblox_Studio"), Some(ours()));
        let v: Value = serde_json::from_str(&out).unwrap();
        assert_eq!(v["projects"]["C:/x"]["mcpServers"]["Roblox_Studio"]["command"], "decoy");
        assert_eq!(v["mcpServers"]["other"]["command"], "x");
        // text before and after the entry is untouched
        let start = SAMPLE.find("\"mcpServers\": {\n    \"Roblox_Studio\"").unwrap();
        assert_eq!(&out[..start], &SAMPLE[..start]);
        assert!(out.ends_with("    \"other\": {\n      \"type\": \"stdio\",\n      \"command\": \"x\"\n    }\n  },\n  \"last\": [1, 2, {\"a\": \"]\"}]\n}\n"));
    }

    #[test]
    fn round_trips_back_to_the_original_value() {
        let orig = get_server(SAMPLE, "Roblox_Studio").unwrap();
        let out = set_server(SAMPLE, "Roblox_Studio", &ours()).unwrap();
        let back = set_server(&out, "Roblox_Studio", &orig).unwrap();
        assert_eq!(serde_json::from_str::<Value>(&back).unwrap(), serde_json::from_str::<Value>(SAMPLE).unwrap());
    }

    #[test]
    fn adds_a_missing_entry_or_list() {
        let without = SAMPLE.replace("\"Roblox_Studio\": {\n      \"type\": \"stdio\",\n      \"command\": \"cmd.exe\",\n      \"args\": [\n        \"/c\",\n        \"cd /d %LOCALAPPDATA%\\\\Roblox && .\\\\mcp.bat\"\n      ],\n      \"env\": {}\n    },\n    ", "");
        assert!(get_server(&without, "Roblox_Studio").is_none());
        let out = set_server(&without, "Roblox_Studio", &ours()).unwrap();
        assert_eq!(get_server(&out, "Roblox_Studio"), Some(ours()));

        let out = set_server("{\n  \"a\": 1\n}\n", "Roblox_Studio", &ours()).unwrap();
        assert_eq!(get_server(&out, "Roblox_Studio"), Some(ours()));
        let out = set_server("{}", "Roblox_Studio", &ours()).unwrap();
        assert_eq!(get_server(&out, "Roblox_Studio"), Some(ours()));
        let out = set_server("{\"mcpServers\": {}}", "Roblox_Studio", &ours()).unwrap();
        assert_eq!(get_server(&out, "Roblox_Studio"), Some(ours()));
    }

    #[test]
    fn refuses_broken_files() {
        assert!(set_server("{\"a\": ", "Roblox_Studio", &ours()).is_err());
        assert!(set_server("[1]", "Roblox_Studio", &ours()).is_err());
        assert!(set_server("{\"mcpServers\": 5}", "Roblox_Studio", &ours()).is_err());
    }

    /// Read-only check against a real file: REAL_CLAUDE_JSON=<path> cargo test -p modnest-core real_file -- --ignored
    #[test]
    #[ignore]
    fn real_file() {
        let p = std::env::var("REAL_CLAUDE_JSON").expect("set REAL_CLAUDE_JSON");
        let text = std::fs::read_to_string(p).unwrap();
        let out = set_server(&text, "Roblox_Studio", &ours()).unwrap();
        assert_eq!(get_server(&out, "Roblox_Studio"), Some(ours()));
        let nl = if text.contains("\r\n") { "\r\n" } else { "\n" };
        let size = |v: &Value| render(v, "    ", nl).len() as i64;
        assert_eq!(out.len() as i64 - text.len() as i64, size(&ours()) - get_server(&text, "Roblox_Studio").map(|v| size(&v)).unwrap_or(0));
    }

    #[test]
    fn keeps_windows_line_endings_and_restores_exact_bytes() {
        let crlf = SAMPLE.replace('\n', "\r\n");
        let orig = get_server(&crlf, "Roblox_Studio").unwrap();
        let out = set_server(&crlf, "Roblox_Studio", &ours()).unwrap();
        assert!(!out.replace("\r\n", "").contains('\n'));
        assert_eq!(set_server(&out, "Roblox_Studio", &orig).unwrap(), crlf);
        let out = set_server(SAMPLE, "Roblox_Studio", &ours()).unwrap();
        assert_eq!(set_server(&out, "Roblox_Studio", &orig).unwrap(), SAMPLE);
    }
}
