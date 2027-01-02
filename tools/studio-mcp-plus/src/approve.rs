//! Permission changes: the core asks its client with a form (`elicitation/create`). For a client that
//! can't show one, it becomes a Windows Yes/No box.
//!
//! THE RULE: nothing in this program may accept on the user's behalf. "accept" comes from a human
//! pressing Yes in the box and from nowhere else: no flag, setting, environment variable or test hook.
use crate::proxy::Front;
use crate::win;
use serde_json::{json, Value};
use std::sync::mpsc::{self, Sender};
use std::sync::Arc;
use std::time::{Duration, Instant};

const LONGEST: u64 = 180;
/// A Yes sooner than this is a key already being typed when the box took the focus, not an answer.
const TOO_FAST: Duration = Duration::from_secs(1);

/// One box at a time, in the order asked.
pub fn start(front: Arc<Front>) -> Sender<Value> {
    let (tx, rx) = mpsc::channel::<Value>();
    std::thread::spawn(move || {
        for request in rx {
            let result = match text(&request) {
                Some(text) => {
                    let shown = Instant::now();
                    let button = win::ask("Roblox Studio permission (asked by Claude)", &text, timeout());
                    answer(button, shown.elapsed())
                }
                None => json!({"action":"cancel"}),
            };
            let reply = json!({"jsonrpc":"2.0","id":request["id"],"result":result});
            let _ = front.to_core(reply.to_string().as_bytes());
        }
    });
    tx
}

/// What the box says, or None for a form a Yes/No box can't show faithfully.
fn text(request: &Value) -> Option<String> {
    let params = request.get("params")?;
    if params.get("mode").is_some_and(|m| m != "form") {
        return None;
    }
    let fields = params.pointer("/requestedSchema/properties");
    if fields.is_some_and(|f| f.as_object().is_none_or(|f| !f.is_empty())) {
        return None;
    }
    let message = params.get("message")?.as_str()?;
    // a taller box would run off the screen, and a NUL would cut the text short
    if message.len() > 4000 || message.lines().count() > 40 || message.contains('\0') {
        return None;
    }
    Some(format!("{message}\n\nAllow this?"))
}

/// The environment can only shorten the wait.
fn timeout() -> Duration {
    seconds(std::env::var("STUDIO_MCP_PLUS_DIALOG_SECONDS").ok().as_deref())
}

fn seconds(set: Option<&str>) -> Duration {
    Duration::from_secs(set.and_then(|s| s.trim().parse::<u64>().ok()).map_or(LONGEST, |s| s.clamp(5, LONGEST)))
}

/// The answer for the button that closed the box (anything but Yes or No: timed out or failed).
fn answer(button: win::Button, after: Duration) -> Value {
    match button {
        win::Button::Yes if after >= TOO_FAST => json!({"action":"accept","content":{}}),
        win::Button::No => json!({"action":"decline"}),
        _ => json!({"action":"cancel"}),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use win::Button;
    #[test]
    fn only_yes_accepts() {
        let later = Duration::from_secs(3);
        assert_eq!(answer(Button::Yes, later)["action"], "accept");
        assert_eq!(answer(Button::No, later)["action"], "decline");
        assert_eq!(answer(Button::Neither, later)["action"], "cancel");
        assert_eq!(answer(Button::Yes, Duration::from_millis(200))["action"], "cancel");
    }
    #[test]
    fn shows_only_empty_forms() {
        let req = |p: Value| json!({"id":0,"method":"elicitation/create","params":p});
        assert_eq!(text(&req(json!({"message":"m","mode":"form","requestedSchema":{"properties":{},"type":"object"}}))).as_deref(), Some("m\n\nAllow this?"));
        assert!(text(&req(json!({"message":"m"}))).is_some());
        assert!(text(&req(json!({"message":"m","requestedSchema":{"properties":{"n":{"type":"string"}}}}))).is_none());
        assert!(text(&req(json!({"message":"m","mode":"url"}))).is_none());
        assert!(text(&req(json!({"message":"x\n".repeat(60)}))).is_none());
    }
    #[test]
    fn environment_only_shortens() {
        assert_eq!(seconds(None).as_secs(), 180);
        assert_eq!(seconds(Some("8")).as_secs(), 8);
        assert_eq!(seconds(Some("1")).as_secs(), 5);
        assert_eq!(seconds(Some("99999")).as_secs(), 180);
        assert_eq!(seconds(Some("soon")).as_secs(), 180);
    }
}
