//! Sits between Claude and the real server (studio-mcp-plus-core.bin, same folder).
//! A minimized Studio doesn't draw the 3D world, only the game UI. The core only notices that when the
//! whole picture is blank, so any HUD hides the problem. Here: before every screenshot, minimized Studio
//! windows are put back behind all other windows (no focus), and minimized again when shots stop.
//! Everything else passes through untouched.
use std::io::{BufRead, BufReader, Write};
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const SHOTS: [&str; 3] = ["screen_capture", "screen_compare", "video_capture"];
const WARM_UP: Duration = Duration::from_millis(1500); // time Studio needs to draw again
const IDLE: Duration = Duration::from_secs(20); // no shots for this long: minimize again
const WRONG: &str = "): off-screen (hidden by another session)";

mod win {
    use windows_sys::Win32::Foundation::{CloseHandle, HWND, LPARAM};
    use windows_sys::Win32::System::Threading::{OpenProcess, QueryFullProcessImageNameW, PROCESS_QUERY_LIMITED_INFORMATION};
    use windows_sys::Win32::UI::WindowsAndMessaging::*;

    /// A window we un-minimized, and how it was before.
    pub struct Raised { hwnd: isize, before: WINDOWPLACEMENT }

    unsafe extern "system" fn collect(h: HWND, out: LPARAM) -> i32 {
        if IsWindowVisible(h) != 0 && IsIconic(h) != 0 && GetWindow(h, GW_OWNER).is_null() {
            (*(out as *mut Vec<HWND>)).push(h);
        }
        1
    }
    fn pid(h: HWND) -> u32 {
        let mut p = 0;
        unsafe { GetWindowThreadProcessId(h, &mut p) };
        p
    }
    fn is_studio(pid: u32) -> bool {
        unsafe {
            let p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid);
            if p.is_null() { return false; }
            let (mut buf, mut n) = ([0u16; 1024], 1024u32);
            let ok = QueryFullProcessImageNameW(p, 0, buf.as_mut_ptr(), &mut n);
            CloseHandle(p);
            ok != 0 && String::from_utf16_lossy(&buf[..n as usize]).to_lowercase().ends_with("\\robloxstudiobeta.exe")
        }
    }
    fn minimized() -> Vec<HWND> {
        let mut all: Vec<HWND> = Vec::new();
        unsafe { EnumWindows(Some(collect), &mut all as *mut _ as LPARAM) };
        all.retain(|h| is_studio(pid(*h)));
        all
    }
    pub fn minimized_pids() -> Vec<u32> { minimized().into_iter().map(pid).collect() }

    pub fn raise_all() -> Vec<Raised> {
        let mut out = Vec::new();
        for h in minimized() {
            unsafe {
                let mut before: WINDOWPLACEMENT = std::mem::zeroed();
                before.length = std::mem::size_of::<WINDOWPLACEMENT>() as u32;
                if GetWindowPlacement(h, &mut before) == 0 { continue; }
                ShowWindowAsync(h, SW_SHOWNOACTIVATE);
                SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                out.push(Raised { hwnd: h as isize, before });
            }
        }
        out
    }
    pub fn lower(mut r: Raised) {
        let h = r.hwnd as HWND;
        unsafe {
            // leave it alone if the user is using it, or already minimized or closed it
            if IsWindow(h) == 0 || IsIconic(h) != 0 || pid(GetForegroundWindow()) == pid(h) { return; }
            r.before.showCmd = SW_SHOWMINNOACTIVE as u32;
            r.before.flags |= WPF_ASYNCWINDOWPLACEMENT;
            SetWindowPlacement(h, &r.before);
        }
    }
}

#[derive(Default)]
struct State { raised: Vec<win::Raised>, last: Option<Instant>, recording: bool }

/// (is a screenshot call, Some(started?) for video)
fn shot(line: &[u8]) -> Option<Option<bool>> {
    let v: serde_json::Value = serde_json::from_slice(line).ok()?;
    if v.get("method")?.as_str()? != "tools/call" { return None; }
    let name = v.pointer("/params/name")?.as_str()?;
    if !SHOTS.contains(&name) { return None; }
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

fn main() {
    let core = std::env::current_exe().unwrap().with_file_name("studio-mcp-plus-core.bin");
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    let mut cmd = Command::new(&core);
    cmd.args(&args);
    if !args.is_empty() {
        let code = cmd.status().map(|s| s.code().unwrap_or(1)).unwrap_or(1);
        std::process::exit(code);
    }
    let mut child = match cmd.stdin(Stdio::piped()).stdout(Stdio::piped()).spawn() {
        Ok(c) => c,
        Err(e) => { eprintln!("studio-mcp-plus: can't start {}: {e}", core.display()); std::process::exit(1) }
    };
    let (mut to_core, from_core) = (child.stdin.take().unwrap(), child.stdout.take().unwrap());
    let state = Arc::new(Mutex::new(State::default()));

    let s = state.clone();
    std::thread::spawn(move || loop {
        std::thread::sleep(Duration::from_secs(1));
        let mut st = s.lock().unwrap();
        if !st.recording && st.last.is_some_and(|t| t.elapsed() > IDLE) {
            st.last = None;
            st.raised.drain(..).for_each(win::lower);
        }
    });

    std::thread::spawn(move || {
        let mut input = BufReader::new(std::io::stdin());
        let mut line = Vec::new();
        while matches!(input.read_until(b'\n', &mut line), Ok(n) if n > 0) {
            if let Some(video) = shot(&line) {
                let mut st = state.lock().unwrap();
                if let Some(on) = video { st.recording = on; }
                st.last = Some(Instant::now());
                let new = win::raise_all();
                if !new.is_empty() {
                    st.raised.extend(new);
                    std::thread::sleep(WARM_UP);
                }
            }
            if to_core.write_all(&line).and_then(|_| to_core.flush()).is_err() { break; }
            line.clear();
        }
        drop(to_core); // Claude is gone: the core sees the end of input and stops too
        state.lock().unwrap().raised.drain(..).for_each(win::lower);
    });

    let mut out = std::io::stdout();
    let mut input = BufReader::new(from_core);
    let mut line = Vec::new();
    while matches!(input.read_until(b'\n', &mut line), Ok(n) if n > 0) {
        if line.len() < 65536 && line.windows(WRONG.len()).any(|w| w == WRONG.as_bytes()) {
            line = fix_status(String::from_utf8_lossy(&line).into_owned(), &win::minimized_pids()).into_bytes();
        }
        if out.write_all(&line).and_then(|_| out.flush()).is_err() { break; }
        line.clear();
    }
    std::process::exit(child.wait().ok().and_then(|s| s.code()).unwrap_or(0));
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
}
