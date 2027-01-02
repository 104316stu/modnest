//! The two pipes: client -> core and core -> client, and the calls our own tools make to the core.
use crate::{approve, tools, win};
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};
use std::io::{BufRead, BufReader, Write};
use std::process::{ChildStdin, ChildStdout};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering::SeqCst};
use std::sync::mpsc::{self, RecvTimeoutError, Sender};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const SHOTS: [&str; 3] = ["screen_capture", "screen_compare", "video_capture"];
pub const WARM_UP: Duration = Duration::from_millis(1500); // time Studio needs to draw again
const IDLE: Duration = Duration::from_secs(20); // no shots for this long: minimize again
const WRONG: &str = "): off-screen (hidden by another session)";
const OWN_ID: &str = "smp-front-"; // ids of the calls we make to the core ourselves
const CALL_TIMEOUT: Duration = Duration::from_secs(120);

/// Minimized windows put back for screenshots.
#[derive(Default)]
pub struct Shots {
    pub raised: Vec<win::Raised>,
    pub last: Option<Instant>,
    recording: bool,
}

pub struct Front {
    out: Mutex<std::io::Stdout>,
    core: Mutex<Option<ChildStdin>>,
    pub shots: Mutex<Shots>,
    waiting: Mutex<HashMap<String, Sender<Value>>>,
    next_id: AtomicU64,
    /// ids of the client's `tools/list` requests that still need our tools added
    lists: Mutex<HashSet<String>>,
    /// names of our tools that the core has too: the core keeps those
    taken: Mutex<HashSet<String>>,
    /// the client can't show approval forms, so we do
    owns_approvals: AtomicBool,
    busy: AtomicUsize,
}

/// One whole message. Lines from different threads never mix.
fn write_line(w: &mut impl Write, line: &[u8]) -> std::io::Result<()> {
    w.write_all(line)?;
    if !line.ends_with(b"\n") {
        w.write_all(b"\n")?;
    }
    w.flush()
}

fn contains(hay: &[u8], needle: &str) -> bool {
    let n = needle.as_bytes();
    hay.windows(n.len()).any(|w| w[0] == n[0] && w == n)
}

/// `contains` for something that can only be near the start or the end of a message (its id).
fn near_ends(line: &[u8], needle: &str) -> bool {
    const EDGE: usize = 256;
    if line.len() <= EDGE * 2 {
        contains(line, needle)
    } else {
        contains(&line[..EDGE], needle) || contains(&line[line.len() - EDGE..], needle)
    }
}

impl Front {
    pub fn to_client(&self, line: &[u8]) -> std::io::Result<()> {
        write_line(&mut *self.out.lock().unwrap(), line)
    }

    pub fn to_core(&self, line: &[u8]) -> std::io::Result<()> {
        match self.core.lock().unwrap().as_mut() {
            Some(w) => write_line(w, line),
            None => Err(std::io::ErrorKind::BrokenPipe.into()),
        }
    }

    /// Calls one of the core's tools. Ok is its result text, Err its error text or why there is none.
    pub fn call_core(&self, name: &str, arguments: Value) -> Result<String, String> {
        self.call_core_for(name, arguments, CALL_TIMEOUT)
    }

    /// `call_core` for something that may take longer than usual.
    pub fn call_core_for(&self, name: &str, arguments: Value, timeout: Duration) -> Result<String, String> {
        let id = format!("{OWN_ID}{}", self.next_id.fetch_add(1, SeqCst));
        let (tx, rx) = mpsc::channel();
        self.waiting.lock().unwrap().insert(id.clone(), tx);
        let msg = json!({"jsonrpc":"2.0","id":id,"method":"tools/call","params":{"name":name,"arguments":arguments}});
        let reply = match self.to_core(msg.to_string().as_bytes()) {
            Ok(()) => rx.recv_timeout(timeout),
            Err(_) => Err(RecvTimeoutError::Disconnected),
        };
        self.waiting.lock().unwrap().remove(&id);
        match reply {
            Ok(v) => result_text(&v),
            Err(RecvTimeoutError::Timeout) => Err(format!(
                "{name} did not answer within {} s. It may still have happened: check before trying again.",
                timeout.as_secs()
            )),
            Err(RecvTimeoutError::Disconnected) => Err(format!("The Studio server stopped before answering {name}.")),
        }
    }

    /// A line from the client. None: handled here, don't forward it.
    fn from_client(self: &Arc<Self>, line: Vec<u8>) -> Option<Vec<u8>> {
        if !contains(&line, "\"initialize\"") && !contains(&line, "tools") {
            return Some(line);
        }
        if let Some(video) = shot(&line) {
            let mut st = self.shots.lock().unwrap();
            if let Some(on) = video {
                st.recording = on;
            }
            st.last = Some(Instant::now());
            let new = win::raise_all();
            if !new.is_empty() {
                st.raised.extend(new);
                std::thread::sleep(WARM_UP);
            }
            return Some(line);
        }
        let Ok(mut msg) = serde_json::from_slice::<Value>(&line) else { return Some(line) };
        match msg.get("method").and_then(Value::as_str) {
            Some("initialize") => {
                if add_elicitation(&mut msg) {
                    self.owns_approvals.store(true, SeqCst);
                    return Some(format!("{msg}\n").into_bytes());
                }
            }
            Some("tools/list") if msg.pointer("/params/cursor").is_none() => {
                if let Some(id) = msg.get("id") {
                    self.lists.lock().unwrap().insert(id.to_string());
                }
            }
            Some("tools/call") => {
                if let Some((id, name, args)) = own_call(&msg, &self.taken.lock().unwrap()) {
                    self.run_tool(id, name, args);
                    return None;
                }
            }
            _ => {}
        }
        Some(line)
    }

    fn run_tool(self: &Arc<Self>, id: Value, name: String, args: Value) {
        let front = self.clone();
        front.busy.fetch_add(1, SeqCst);
        std::thread::spawn(move || {
            let done = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| tools::call(&front, &name, &args)))
                .unwrap_or_else(|_| Err(format!("{name} failed inside studio-mcp-plus.")));
            let (content, failed) = match done {
                Ok(content) => (content, false),
                Err(text) => (vec![json!({"type":"text","text":text})], true),
            };
            let reply = json!({"jsonrpc":"2.0","id":id,"result":{"content":content,"isError":failed}});
            let _ = front.to_client(reply.to_string().as_bytes());
            front.busy.fetch_sub(1, SeqCst);
        });
    }

    /// A line from the core. None: it was for us, don't forward it.
    fn from_core(&self, line: Vec<u8>, approvals: &Sender<Value>) -> Option<Vec<u8>> {
        if near_ends(&line, OWN_ID) {
            if let Ok(msg) = serde_json::from_slice::<Value>(&line) {
                let ours = msg.get("id").and_then(Value::as_str).filter(|id| id.starts_with(OWN_ID));
                if let (Some(id), None) = (ours.map(str::to_owned), msg.get("method")) {
                    // no one waiting any more (timed out): drop it, the client never asked
                    if let Some(tx) = self.waiting.lock().unwrap().remove(&id) {
                        let _ = tx.send(msg);
                    }
                    return None;
                }
            }
        }
        if self.owns_approvals.load(SeqCst) && line.len() < 65536 && contains(&line, "elicitation/create") {
            if let Ok(msg) = serde_json::from_slice::<Value>(&line) {
                if msg.get("method").and_then(Value::as_str) == Some("elicitation/create") && msg.get("id").is_some() {
                    let _ = approvals.send(msg);
                    return None;
                }
            }
        }
        if !self.lists.lock().unwrap().is_empty() && contains(&line, "\"id\"") && (contains(&line, "\"tools\"") || contains(&line, "\"error\"")) {
            if let Ok(mut msg) = serde_json::from_slice::<Value>(&line) {
                let listed = msg.get("method").is_none()
                    && msg.get("id").is_some_and(|id| self.lists.lock().unwrap().remove(&id.to_string()));
                if listed {
                    if let Some(taken) = add_tools(&mut msg, tools::definitions()) {
                        *self.taken.lock().unwrap() = taken;
                        return Some(format!("{msg}\n").into_bytes());
                    }
                }
            }
        }
        if line.len() < 65536 && contains(&line, WRONG) {
            return Some(fix_status(String::from_utf8_lossy(&line).into_owned(), &win::minimized_pids()).into_bytes());
        }
        Some(line)
    }
}

/// Runs until the core closes its output.
pub fn run(core_in: ChildStdin, core_out: ChildStdout) {
    let front = Arc::new(Front {
        out: Mutex::new(std::io::stdout()),
        core: Mutex::new(Some(core_in)),
        shots: Default::default(),
        waiting: Default::default(),
        next_id: Default::default(),
        lists: Default::default(),
        taken: Default::default(),
        owns_approvals: Default::default(),
        busy: Default::default(),
    });
    let approvals = approve::start(front.clone());

    let f = front.clone();
    std::thread::spawn(move || loop {
        std::thread::sleep(Duration::from_secs(1));
        let mut st = f.shots.lock().unwrap();
        if !st.recording && st.last.is_some_and(|t| t.elapsed() > IDLE) {
            st.last = None;
            st.raised.drain(..).for_each(win::lower);
        }
    });

    let f = front.clone();
    std::thread::spawn(move || {
        let mut input = BufReader::new(std::io::stdin());
        let mut line = Vec::new();
        while matches!(input.read_until(b'\n', &mut line), Ok(n) if n > 0) {
            if let Some(forward) = f.from_client(std::mem::take(&mut line)) {
                if f.to_core(&forward).is_err() {
                    break;
                }
            }
        }
        f.core.lock().unwrap().take(); // Claude is gone: the core sees the end of input and stops too
        f.shots.lock().unwrap().raised.drain(..).for_each(win::lower);
    });

    let mut input = BufReader::new(core_out);
    let mut line = Vec::new();
    while matches!(input.read_until(b'\n', &mut line), Ok(n) if n > 0) {
        if let Some(forward) = front.from_core(std::mem::take(&mut line), &approvals) {
            if front.to_client(&forward).is_err() {
                break;
            }
        }
    }
    // tell waiting tools the core is gone, and give them a moment to say so
    front.waiting.lock().unwrap().clear();
    let until = Instant::now() + Duration::from_secs(2);
    while front.busy.load(SeqCst) > 0 && Instant::now() < until {
        std::thread::sleep(Duration::from_millis(20));
    }
}

/// The text of a `tools/call` response, as Err if it is an error.
fn result_text(v: &Value) -> Result<String, String> {
    if let Some(e) = v.get("error") {
        return Err(e.get("message").and_then(Value::as_str).unwrap_or("unknown error").to_string());
    }
    let parts = v.pointer("/result/content").and_then(Value::as_array);
    let text: Vec<&str> = parts.into_iter().flatten().filter_map(|c| c.get("text")?.as_str()).collect();
    let text = text.join("\n");
    match v.pointer("/result/isError").and_then(Value::as_bool) {
        Some(true) => Err(text),
        _ => Ok(text),
    }
}

/// Declares `elicitation` in an `initialize` request that lacks it. True if it did.
fn add_elicitation(msg: &mut Value) -> bool {
    let Some(params) = msg.get_mut("params").and_then(Value::as_object_mut) else { return false };
    let caps = params.entry("capabilities").or_insert_with(|| json!({}));
    let Some(caps) = caps.as_object_mut() else { return false };
    if caps.contains_key("elicitation") {
        return false;
    }
    caps.insert("elicitation".into(), json!({}));
    true
}

/// Appends our tools to a `tools/list` response. Returns the names the core already has.
fn add_tools(msg: &mut Value, ours: Vec<Value>) -> Option<HashSet<String>> {
    let tools = msg.pointer_mut("/result/tools")?.as_array_mut()?;
    let have: HashSet<String> = tools.iter().filter_map(|t| Some(t.get("name")?.as_str()?.to_string())).collect();
    let mut taken = HashSet::new();
    for tool in ours {
        let name = tool["name"].as_str().unwrap_or_default().to_string();
        if have.contains(&name) {
            taken.insert(name);
        } else {
            tools.push(tool);
        }
    }
    Some(taken)
}

/// (id, name, arguments) if this request calls one of our tools.
fn own_call(msg: &Value, taken: &HashSet<String>) -> Option<(Value, String, Value)> {
    if msg.get("method")?.as_str()? != "tools/call" {
        return None;
    }
    let name = msg.pointer("/params/name")?.as_str()?;
    if !tools::NAMES.contains(&name) || taken.contains(name) {
        return None;
    }
    let args = msg.pointer("/params/arguments").cloned().unwrap_or_else(|| json!({}));
    Some((msg.get("id")?.clone(), name.to_string(), args))
}

/// (is a screenshot call, Some(started?) for video)
fn shot(line: &[u8]) -> Option<Option<bool>> {
    let v: Value = serde_json::from_slice(line).ok()?;
    if v.get("method")?.as_str()? != "tools/call" {
        return None;
    }
    let name = v.pointer("/params/name")?.as_str()?;
    if !SHOTS.contains(&name) {
        return None;
    }
    Some(if name == "video_capture" { v.pointer("/params/arguments/is_start").and_then(|b| b.as_bool()) } else { None })
}

/// The core calls a minimized window "hidden by another session": say what it really is.
fn fix_status(line: String, minimized: &[u32]) -> String {
    let mut s = line;
    for p in minimized {
        s = s.replace(&format!("(process {p}{WRONG}"), &format!("(process {p}): minimized"));
    }
    s
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn finds_shots() {
        let call = |n: &str, a: &str| shot(format!(r#"{{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{{"name":"{n}","arguments":{a}}}}}"#).as_bytes());
        assert_eq!(call("screen_capture", "{}"), Some(None));
        assert_eq!(call("video_capture", r#"{"is_start":true}"#), Some(Some(true)));
        assert_eq!(call("execute_luau", r#"{"code":"screen_capture"}"#), None);
        assert_eq!(shot(b"garbage"), None);
    }
    #[test]
    fn names_minimized() {
        let s = "- A (process 34): off-screen (hidden by another session)\\n- B (process 5): off-screen (hidden by another session)".to_string();
        assert_eq!(fix_status(s, &[34]), "- A (process 34): minimized\\n- B (process 5): off-screen (hidden by another session)");
    }
    #[test]
    fn declares_elicitation_only_when_missing() {
        let mut m = json!({"id":1,"method":"initialize","params":{"protocolVersion":"x","capabilities":{"roots":{}}}});
        assert!(add_elicitation(&mut m));
        assert_eq!(m.pointer("/params/capabilities"), Some(&json!({"roots":{},"elicitation":{}})));
        let mut none = json!({"id":1,"method":"initialize","params":{}});
        assert!(add_elicitation(&mut none));
        assert_eq!(none.pointer("/params/capabilities"), Some(&json!({"elicitation":{}})));
        let mut own = json!({"id":1,"method":"initialize","params":{"capabilities":{"elicitation":{"form":{}}}}});
        let before = own.clone();
        assert!(!add_elicitation(&mut own));
        assert_eq!(own, before);
    }
    #[test]
    fn adds_tools_after_the_cores() {
        let mut m = json!({"id":2,"result":{"tools":[{"name":"b","x":1},{"name":"studio_windows"}]}});
        let taken = add_tools(&mut m, vec![json!({"name":"studio_windows"}), json!({"name":"publish_place"})]).unwrap();
        assert_eq!(m["result"]["tools"], json!([{"name":"b","x":1},{"name":"studio_windows"},{"name":"publish_place"}]));
        assert_eq!(taken, HashSet::from(["studio_windows".to_string()]));
        assert_eq!(add_tools(&mut json!({"id":2,"error":{}}), vec![]), None);
    }
    #[test]
    fn recognises_our_calls() {
        let call = |m: &str, n: &str| json!({"id":7,"method":m,"params":{"name":n,"arguments":{"a":1}}});
        let none = HashSet::new();
        assert_eq!(own_call(&call("tools/call", "publish_place"), &none), Some((json!(7), "publish_place".into(), json!({"a":1}))));
        assert_eq!(own_call(&call("tools/call", "execute_luau"), &none), None);
        assert_eq!(own_call(&call("prompts/get", "publish_place"), &none), None);
        assert_eq!(own_call(&call("tools/call", "publish_place"), &HashSet::from(["publish_place".into()])), None);
        for t in tools::definitions() {
            assert!(tools::NAMES.contains(&t["name"].as_str().unwrap()));
        }
        assert_eq!(tools::definitions().len(), tools::NAMES.len());
    }
    #[test]
    fn reads_results() {
        assert_eq!(result_text(&json!({"result":{"content":[{"type":"text","text":"a"}],"isError":false}})), Ok("a".into()));
        assert_eq!(result_text(&json!({"result":{"content":[{"type":"text","text":"b"}],"isError":true}})), Err("b".into()));
        assert_eq!(result_text(&json!({"error":{"code":1,"message":"c"}})), Err("c".into()));
    }
}
