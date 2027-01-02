//! Sits between Claude and the real server (studio-mcp-plus-core.bin, same folder), both over stdio as
//! one JSON-RPC message per line. Everything passes through untouched, except:
//! - screenshots (proxy): a minimized Studio doesn't draw the 3D world, only the game UI. The core only
//!   notices that when the whole picture is blank, so any HUD hides the problem. Before every screenshot,
//!   minimized Studio windows are put back behind all other windows (no focus), and minimized again when
//!   shots stop.
//! - extra tools (tools): added to `tools/list` and answered here, some by calling the core's own tools:
//!   update_place, experience_info, restart_servers, publish_place, start_studio, studio_windows and
//!   studio_screenshot.
//! - permission changes (approve): if the client can't show the core's approval form, it is shown as a
//!   Windows Yes/No box.
mod approve;
mod proxy;
mod tools;
mod win;

use std::process::{Command, Stdio};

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
        Err(e) => {
            eprintln!("studio-mcp-plus: can't start {}: {e}", core.display());
            std::process::exit(1)
        }
    };
    win::dpi_aware();
    proxy::run(child.stdin.take().unwrap(), child.stdout.take().unwrap());
    std::process::exit(child.wait().ok().and_then(|s| s.code()).unwrap_or(0));
}
