//! The tools this layer adds.
use crate::proxy::{Front, WARM_UP};
use crate::win;
use base64::Engine;
use serde_json::{json, Map, Value};
use std::path::PathBuf;
use std::sync::mpsc;
use std::time::{Duration, Instant, SystemTime};

pub const NAMES: [&str; 7] = ["create_place", "update_place", "experience_info", "restart_servers", "start_studio", "studio_windows", "studio_screenshot"];

const PLACE_WRITE: &str = "universe.place:write";
const PLACE_READ: &str = "universe.place:read";
const UNIVERSE_READ: &str = "universe:read";
const UNIVERSE_WRITE: &str = "universe:write";
const DETAILED_PLACES: usize = 20;
const STUDIO_WAIT: Duration = Duration::from_secs(90);

/// The content of a tool result, or the error text.
type Done = Result<Vec<Value>, String>;

fn text(s: impl Into<String>) -> Done {
    Ok(vec![json!({"type":"text","text":s.into()})])
}

pub fn definitions() -> Vec<Value> {
    let int = |d: &str| json!({"type":"integer","description":d});
    let string = |d: &str| json!({"type":"string","description":d});
    let boolean = |d: &str| json!({"type":"boolean","description":d});
    let studio = || string("Studio to send the Roblox request through (from list_roblox_studios).");
    let universe = || int("Experience (universe) id.");
    let name = || string("New place name.");
    let description = || string("New place description.");
    let size = || int("New maximum players per server.");
    let tool = |n: &str, d: &str, props: Value, required: &[&str], read_only: bool, destructive: bool| {
        json!({
            "name": n,
            "description": d,
            "inputSchema": {"type":"object","properties":props,"required":required,"additionalProperties":false},
            "annotations": {"readOnlyHint": read_only, "destructiveHint": destructive},
        })
    };
    vec![
        tool(
            "create_place",
            "Adds a new place to the live experience on Roblox, as a copy of a template place (pass the experience's own place to copy the game). Publishes nothing and doesn't change the start place. The new place stays in the experience. Each successful call adds another one, so never repeat it without checking experience_info. Optionally names it. Needs the Open Cloud permission universe.place:write.",
            json!({"studio_id":studio(),"universe_id":universe(),"template_place_id":int("Place to copy."),
                "copy":{"type":"string","enum":["saved","published"],"description":"saved (default): latest saved content. published: latest published version."},
                "name":name(),"description":description(),"server_size":size()}),
            &["studio_id", "universe_id", "template_place_id"],
            false,
            false,
        ),
        tool(
            "update_place",
            "Changes a place's name, description and/or server size on the live experience, at once and without publishing. Roblox refuses while that place is open in Team Create. Needs the Open Cloud permission universe.place:write.",
            json!({"studio_id":studio(),"universe_id":universe(),"place_id":int("Place to change."),"name":name(),"description":description(),"server_size":size()}),
            &["studio_id", "universe_id", "place_id"],
            false,
            true,
        ),
        tool(
            "experience_info",
            "Reads the open experience: name, visibility, and each place's id, name and server size, which one is the start place and which is open. Changes nothing. Roblox asks for no permission for these reads; if it refuses one anyway, the result says so and holds what Studio itself knows.",
            json!({"studio_id":studio()}),
            &["studio_id"],
            true,
            false,
        ),
        tool(
            "restart_servers",
            "Restarts the live game's servers. This DISCONNECTS LIVE PLAYERS. By default Roblox restarts only servers running older versions; close_all_versions restarts up-to-date ones too. Needs the Open Cloud permission universe:write.",
            json!({"studio_id":studio(),"universe_id":universe(),
                "place_ids":{"type":"array","items":{"type":"integer"},"description":"Only these places. Leave out for all."},
                "close_all_versions":boolean("Also restart servers already on the latest version."),
                "bleed_off_servers":boolean("Let servers run for a while before closing them."),
                "bleed_off_minutes":int("With bleed_off_servers: how long, 1 to 60.")}),
            &["studio_id", "universe_id"],
            false,
            true,
        ),
        tool(
            "start_studio",
            "Opens Roblox Studio on its start page (no place) on this PC and returns its studio_id. Does nothing if Studio is already running, unless another is true. Never closes or restarts a Studio. No permission needed.",
            json!({"another":boolean("Open one more even if Studio is running."),"minimized":boolean("Minimize it once it is up (default true).")}),
            &[],
            false,
            false,
        ),
        tool(
            "studio_windows",
            "Lists every window of every Roblox Studio on this PC, dialogs included: use it to see whether a dialog is blocking Studio. Changes nothing. No permission needed.",
            json!({}),
            &[],
            true,
            false,
        ),
        tool(
            "studio_screenshot",
            "Takes a picture of a whole Studio window or dialog (not just the 3D view), even when covered by other windows. A minimized window is un-minimized behind the others without focus, and minimized again later. Changes nothing in the game. No permission needed.",
            json!({"hwnd":int("Window from studio_windows. Leave out for the only Studio's main window."),"max_width":int("Scale down if wider (default 1600).")}),
            &[],
            true,
            false,
        ),
    ]
}

pub fn call(front: &Front, name: &str, args: &Value) -> Done {
    let args = known_arguments(name, args)?;
    match name {
        "create_place" => create_place(front, &args),
        "update_place" => update_place(front, &args),
        "experience_info" => experience_info(front, &args),
        "restart_servers" => {
            let (request, studio) = (restart_request(&args)?, studio_id(&args)?);
            cloud(front, studio, &request)?;
            text("Roblox accepted the restart. Players on the affected servers get disconnected.")
        }
        "start_studio" => start_studio(front, &args),
        "studio_windows" => studio_windows(),
        "studio_screenshot" => studio_screenshot(front, &args),
        _ => Err(format!("Unknown tool {name}.")),
    }
}

// ---- arguments ----

/// A misspelt optional argument must not be silently dropped (restart_servers would restart everything).
fn known_arguments(name: &str, args: &Value) -> Result<Map<String, Value>, String> {
    let mut map = match args {
        Value::Object(m) => m.clone(),
        Value::Null => Map::new(),
        _ => return Err("The arguments must be an object.".into()),
    };
    let def = definitions().into_iter().find(|d| d["name"] == name).ok_or("Unknown tool.")?;
    if let Some(bad) = map.keys().find(|k| def["inputSchema"]["properties"].get(k.as_str()).is_none()) {
        return Err(format!("{name} has no argument \"{bad}\"."));
    }
    map.retain(|_, v| !v.is_null());
    Ok(map)
}

type Args = Map<String, Value>;

fn number(v: &Value) -> Option<u64> {
    v.as_u64().or_else(|| v.as_str()?.parse().ok()).filter(|n| *n > 0)
}
fn opt_number(a: &Args, key: &str) -> Result<Option<u64>, String> {
    a.get(key).map(|v| number(v).ok_or(format!("{key} must be a positive whole number."))).transpose()
}
fn need_number(a: &Args, key: &str) -> Result<u64, String> {
    opt_number(a, key)?.ok_or(format!("{key} is required."))
}
fn opt_bool(a: &Args, key: &str) -> Result<Option<bool>, String> {
    a.get(key).map(|v| v.as_bool().ok_or(format!("{key} must be true or false."))).transpose()
}
fn opt_string<'a>(a: &'a Args, key: &str) -> Result<Option<&'a str>, String> {
    a.get(key).map(|v| v.as_str().ok_or(format!("{key} must be text."))).transpose()
}
fn studio_id(a: &Args) -> Result<&str, String> {
    opt_string(a, "studio_id")?.ok_or("studio_id is required (from list_roblox_studios).".into())
}

// ---- Open Cloud ----

struct Request {
    method: &'static str,
    endpoint: String,
    body: Option<Value>,
    scope: &'static str,
    /// false for endpoints Roblox documents as needing no scope: naming one the owner hasn't granted
    /// would make the core refuse before asking Roblox
    declare: bool,
}

#[derive(Debug, PartialEq)]
struct Refused {
    status: Option<u16>,
    message: String,
}

fn cloud(front: &Front, studio: &str, r: &Request) -> Result<Value, String> {
    cloud_raw(front, studio, r).map_err(|e| e.message)
}

fn cloud_raw(front: &Front, studio: &str, r: &Request) -> Result<Value, Refused> {
    let mut args = json!({"studio_id":studio,"method":r.method,"endpoint":r.endpoint});
    if r.declare {
        args["scopes"] = json!([r.scope]);
    }
    if let Some(body) = &r.body {
        args["body"] = json!(body.to_string());
    }
    let (text, failed) = match front.call_core("open_cloud_invoke", args) {
        Ok(t) => (t, false),
        Err(t) => (t, true),
    };
    read_reply(&text, failed, r.scope)
}

/// The HTTP status in "POST https://… -> 200 OK".
fn status(reply: &str) -> Option<u16> {
    let first = reply.lines().next()?;
    first.rsplit_once(" -> ")?.1.split_whitespace().next()?.parse().ok()
}

/// A missing permission: Roblox's 403, or the core refusing to make a token for the scope.
fn denied(status: Option<u16>, reply: &str) -> bool {
    let blocked = reply.contains("WAF Blocked") || reply.replace(' ', "").contains("\"code\":9009");
    (status == Some(403) && !blocked) || reply.contains("Scope not authorized") || reply.contains("has not been granted")
}

/// The JSON of a successful reply (null if it has none).
fn read_reply(reply: &str, failed: bool, scope: &str) -> Result<Value, Refused> {
    let code = status(reply);
    if !failed && code.is_some_and(|c| (200..300).contains(&c)) {
        let body = reply.split_once("\n\n").map_or("", |(_, b)| b);
        return Ok(serde_json::from_str(body.trim()).unwrap_or(Value::Null));
    }
    let mut message = reply.trim().to_string();
    if denied(code, reply) {
        if reply.contains("Resources not authorized") {
            message.push_str("\nIf get_permissions already shows it as allowed, Roblox is refusing this experience to the token, and asking again won't help.");
        }
        message.push_str(&format!(
            "\nAsk for it with request_permission_change (permission \"open-cloud:{scope}\"): the owner gets an Allow/Deny box."
        ));
    }
    Err(Refused { status: code, message })
}

// ---- places ----

/// (updateMask, body) for the fields given.
fn update_mask(a: &Args) -> Result<Option<(String, Value)>, String> {
    let mut body = Map::new();
    if let Some(name) = opt_string(a, "name")? {
        if name.trim().is_empty() {
            return Err("name can't be empty.".into());
        }
        body.insert("displayName".into(), name.into());
    }
    if let Some(description) = opt_string(a, "description")? {
        body.insert("description".into(), description.into());
    }
    if let Some(size) = opt_number(a, "server_size")? {
        body.insert("serverSize".into(), size.into());
    }
    if body.is_empty() {
        return Ok(None);
    }
    let mask = body.keys().cloned().collect::<Vec<_>>().join(",");
    Ok(Some((mask, Value::Object(body))))
}

fn patch_place(front: &Front, studio: &str, universe: u64, place: u64, mask: &str, body: Value) -> Result<(), String> {
    let request = Request {
        method: "PATCH",
        endpoint: format!("/cloud/v2/universes/{universe}/places/{place}?updateMask={mask}"),
        body: Some(body),
        scope: PLACE_WRITE,
        declare: true,
    };
    match cloud_raw(front, studio, &request) {
        Ok(_) => Ok(()),
        Err(e) if e.status == Some(409) => Err(format!(
            "Roblox won't change place {place} while it is open in a Team Create session (409). Close it in every Studio, then try again."
        )),
        Err(e) => Err(e.message),
    }
}

fn update_place(front: &Front, a: &Args) -> Done {
    let (studio, universe, place) = (studio_id(a)?, need_number(a, "universe_id")?, need_number(a, "place_id")?);
    let (mask, body) = update_mask(a)?.ok_or("Give at least one of name, description, server_size.")?;
    patch_place(front, studio, universe, place, &mask, body)?;
    text(format!("Updated {mask} of place {place}."))
}

fn create_request(a: &Args) -> Result<Request, String> {
    let universe = need_number(a, "universe_id")?;
    let template = need_number(a, "template_place_id")?;
    let saved = match opt_string(a, "copy")?.unwrap_or("saved") {
        "saved" => true,
        "published" => false,
        _ => return Err("copy must be \"saved\" or \"published\".".into()),
    };
    Ok(Request {
        method: "POST",
        endpoint: format!("/universes/v1/user/universes/{universe}/places"),
        body: Some(json!({"templatePlaceId":template,"anyLatestVersion":saved})),
        scope: PLACE_WRITE,
        declare: true,
    })
}

fn create_place(front: &Front, a: &Args) -> Done {
    // check everything first: once the place exists, a bad argument can't take it back
    let (studio, request, rename) = (studio_id(a)?, create_request(a)?, update_mask(a)?);
    let universe = need_number(a, "universe_id")?;
    let reply = cloud(front, studio, &request)?;
    let place = reply.get("placeId").and_then(number).ok_or(format!(
        "Roblox accepted the request but sent no placeId ({reply}). Check experience_info before trying again."
    ))?;
    let version = if opt_string(a, "copy")? == Some("published") { "published" } else { "saved" };
    let mut out = format!(
        "Created place {place} in experience {universe}: a copy of the latest {version} version of place {}. Nothing was published and the start place is unchanged.",
        need_number(a, "template_place_id")?
    );
    if let Some((mask, body)) = rename {
        // an error here must not look like "no place was created"
        match patch_place(front, studio, universe, place, &mask, body) {
            Ok(()) => out.push_str(&format!("\nSet its {mask}.")),
            Err(e) => out.push_str(&format!("\nThe place exists, but setting its {mask} failed (use update_place, don't create again): {e}")),
        }
    }
    text(out)
}

const PLACES_LUAU: &str = r#"
local Http = game:GetService("HttpService")
local places = {}
if game.GameId ~= 0 then
    local pages = game:GetService("AssetService"):GetGamePlacesAsync()
    while true do
        for _, p in pages:GetCurrentPage() do
            table.insert(places, { id = p.PlaceId, name = p.Name })
        end
        if pages.IsFinished then break end
        pages:AdvanceToNextPageAsync()
    end
end
return Http:JSONEncode({ gameId = game.GameId, placeId = game.PlaceId, places = places })
"#;

fn get(endpoint: String, scope: &'static str) -> Request {
    Request { method: "GET", endpoint, body: None, scope, declare: false }
}

fn experience_info(front: &Front, a: &Args) -> Done {
    let studio = studio_id(a)?;
    let raw = front.call_core("execute_luau", json!({"studio_id":studio,"datamodel_type":"Edit","code":PLACES_LUAU}))?;
    let here: Value = serde_json::from_str(raw.trim()).map_err(|_| format!("Studio didn't return the place list: {raw}"))?;
    let universe = here.get("gameId").and_then(number).ok_or("The open place isn't published to Roblox, so it has no experience.")?;
    let open = here["placeId"].as_u64();

    let mut problems = Vec::new();
    let info = cloud(front, studio, &get(format!("/cloud/v2/universes/{universe}"), UNIVERSE_READ))
        .unwrap_or_else(|e| {
            problems.push(format!("Experience name, visibility and start place are unknown: {e}"));
            Value::Null
        });
    let root = info["rootPlace"].as_str().and_then(|p| p.rsplit('/').next()?.parse::<u64>().ok());

    let listed = here["places"].as_array().cloned().unwrap_or_default();
    let mut places = Vec::new();
    let mut readable = true;
    for (i, place) in listed.iter().enumerate() {
        let id = place["id"].as_u64().unwrap_or_default();
        let mut detail = Value::Null;
        if readable && i < DETAILED_PLACES {
            match cloud(front, studio, &get(format!("/cloud/v2/universes/{universe}/places/{id}"), PLACE_READ)) {
                Ok(v) => detail = v,
                Err(e) => {
                    // the next ones would fail the same way
                    readable = false;
                    problems.push(format!("Server sizes are unknown: {e}"));
                }
            }
        }
        places.push(json!({
            "id": id,
            "name": detail.get("displayName").unwrap_or(&place["name"]),
            "serverSize": detail["serverSize"],
            "root": root.map(|r| r == id),
            "open": open == Some(id),
        }));
    }
    let mut out = json!({
        "universeId": universe,
        "name": info["displayName"],
        "visibility": info["visibility"],
        "rootPlaceId": root,
        "places": places,
    })
    .to_string();
    if listed.len() > DETAILED_PLACES {
        out.push_str(&format!("\nServer sizes were only read for the first {DETAILED_PLACES} places."));
    }
    for p in problems {
        out.push('\n');
        out.push_str(&p);
    }
    text(out)
}

fn restart_request(a: &Args) -> Result<Request, String> {
    let universe = need_number(a, "universe_id")?;
    let mut body = Map::new();
    if let Some(ids) = a.get("place_ids") {
        let ids: Option<Vec<u64>> = ids.as_array().and_then(|l| l.iter().map(number).collect());
        let ids = ids.filter(|l| !l.is_empty()).ok_or("place_ids must be a list of place ids (leave it out for all places).")?;
        body.insert("placeIds".into(), json!(ids));
    }
    if let Some(b) = opt_bool(a, "close_all_versions")? {
        body.insert("closeAllVersions".into(), b.into());
    }
    if let Some(b) = opt_bool(a, "bleed_off_servers")? {
        body.insert("bleedOffServers".into(), b.into());
    }
    if let Some(m) = opt_number(a, "bleed_off_minutes")? {
        if m > 60 {
            return Err("bleed_off_minutes must be 1 to 60.".into());
        }
        body.insert("bleedOffDurationMinutes".into(), m.into());
    }
    Ok(Request {
        method: "POST",
        endpoint: format!("/cloud/v2/universes/{universe}:restartServers"),
        body: Some(Value::Object(body)),
        scope: UNIVERSE_WRITE,
        declare: true,
    })
}

// ---- Studio on this PC ----

fn newest_studio() -> Result<PathBuf, String> {
    let local = std::env::var_os("LOCALAPPDATA").ok_or("LOCALAPPDATA is not set.")?;
    let versions = PathBuf::from(local).join("Roblox").join("Versions");
    std::fs::read_dir(&versions)
        .into_iter()
        .flatten()
        .flatten()
        .map(|d| d.path().join("RobloxStudioBeta.exe"))
        .filter_map(|p| Some((p.metadata().and_then(|m| m.modified()).ok()?, p)))
        .max_by_key(|(t, _): &(SystemTime, PathBuf)| *t)
        .map(|(_, p)| p)
        .ok_or("Roblox Studio isn't installed (no RobloxStudioBeta.exe under Roblox\\Versions).".into())
}

fn studio_ids(front: &Front) -> Result<Vec<String>, String> {
    let raw = front.call_core("list_roblox_studios", json!({}))?;
    let v: Value = serde_json::from_str(raw.trim()).map_err(|_| format!("Unreadable Studio list: {raw}"))?;
    let list = v["studios"].as_array().ok_or(format!("Unreadable Studio list: {raw}"))?;
    Ok(list.iter().filter_map(|s| s["id"].as_str().map(str::to_string)).collect())
}

fn start_studio(front: &Front, a: &Args) -> Done {
    let another = opt_bool(a, "another")?.unwrap_or(false);
    let minimized = opt_bool(a, "minimized")?.unwrap_or(true);
    let running = win::studio_pids()?;
    if !another && !running.is_empty() {
        return text(format!(
            "Nothing started: Roblox Studio is already running (PID {}). Use list_roblox_studios for its studio_id, or pass another=true.",
            running.iter().map(u32::to_string).collect::<Vec<_>>().join(", ")
        ));
    }
    let exe = newest_studio()?;
    let before = studio_ids(front)?;
    let pid = win::start_detached(&exe, minimized)?;
    let until = Instant::now() + STUDIO_WAIT;
    let mut last_error = String::new();
    while Instant::now() < until {
        std::thread::sleep(Duration::from_secs(2));
        match studio_ids(front) {
            Ok(now) => {
                if let Some(id) = now.into_iter().find(|id| !before.contains(id)) {
                    let minimized = minimized && win::minimize(pid);
                    let hint = "call open_place with this studio_id to open a place";
                    return text(json!({"studio_id":id,"pid":pid,"minimized":minimized,"hint":hint}).to_string());
                }
            }
            Err(e) => last_error = format!(" Last error: {e}"),
        }
    }
    Err(format!(
        "Started Studio (PID {pid}) but it did not connect within {} s. Check studio_windows for a dialog before starting another.{last_error}",
        STUDIO_WAIT.as_secs()
    ))
}

fn studio_windows() -> Done {
    let list: Vec<Value> = win::studio_windows()
        .into_iter()
        .map(|w| {
            json!({"pid":w.pid,"hwnd":w.hwnd,"title":w.title,"class":w.class,"visible":w.visible,"minimized":w.minimized,
                "foreground":w.foreground,"rect":w.rect,"owner":w.owner})
        })
        .collect();
    text(json!({ "windows": list }).to_string())
}

/// Each Studio's main window: visible, not owned, preferably titled "… Roblox Studio", then the largest.
fn main_windows(all: Vec<win::Window>) -> Vec<win::Window> {
    let mut best: std::collections::BTreeMap<u32, win::Window> = Default::default();
    let rank = |w: &win::Window| {
        let area = (w.rect[2] - w.rect[0]) as i64 * (w.rect[3] - w.rect[1]) as i64;
        (w.title.ends_with("Roblox Studio"), area)
    };
    for w in all.into_iter().filter(|w| w.visible && w.owner == 0 && !w.title.is_empty()) {
        if best.get(&w.pid).is_none_or(|b| rank(&w) > rank(b)) {
            best.insert(w.pid, w);
        }
    }
    best.into_values().collect()
}

fn studio_screenshot(front: &Front, a: &Args) -> Done {
    let max_width = opt_number(a, "max_width")?.unwrap_or(1600).clamp(100, 16384) as u32;
    let all = win::studio_windows();
    let hwnd = match opt_number(a, "hwnd")? {
        Some(h) => all
            .iter()
            .find(|w| w.hwnd == h as isize)
            .map(|w| w.hwnd)
            .ok_or("That hwnd is not a window of a Roblox Studio (see studio_windows).")?,
        None => {
            let main = main_windows(all);
            match main.as_slice() {
                [only] => only.hwnd,
                [] => return Err("No Roblox Studio window found.".into()),
                several => {
                    let choices: Vec<String> = several.iter().map(|w| format!("hwnd {} (PID {}): {}", w.hwnd, w.pid, w.title)).collect();
                    return Err(format!("Several Studios are open. Pass hwnd:\n{}", choices.join("\n")));
                }
            }
        }
    };
    {
        let mut shots = front.shots.lock().unwrap();
        shots.last = Some(Instant::now());
        if let Some(raised) = win::raise_if_minimized(hwnd) {
            shots.raised.push(raised);
            std::thread::sleep(WARM_UP);
        }
    }
    // PrintWindow waits for Studio, which may be busy for a long time
    let (tx, rx) = mpsc::channel();
    std::thread::spawn(move || tx.send(win::capture(hwnd)));
    let (w, h, rgb) = rx.recv_timeout(Duration::from_secs(30)).map_err(|_| "Studio did not draw within 30 s.")??;
    let (width, height, rgb) = shrink(w, h, rgb, max_width);
    let data = base64::engine::general_purpose::STANDARD.encode(encode_png(width, height, &rgb)?);
    let mut size = format!("{width} x {height}");
    if width != w {
        size.push_str(&format!(" (window is {w} x {h})"));
    }
    Ok(vec![json!({"type":"image","data":data,"mimeType":"image/png"}), json!({"type":"text","text":size})])
}

/// Averages RGB pixels down to at most `max` wide, keeping the aspect.
fn shrink(w: u32, h: u32, rgb: Vec<u8>, max: u32) -> (u32, u32, Vec<u8>) {
    if w <= max {
        return (w, h, rgb);
    }
    let (nw, nh) = (max, ((h as u64 * max as u64 / w as u64) as u32).max(1));
    let mut out = Vec::with_capacity(nw as usize * nh as usize * 3);
    let span = |i: u32, old: u32, new: u32| {
        let from = (i as u64 * old as u64 / new as u64) as usize;
        let to = ((i as u64 + 1) * old as u64 / new as u64) as usize;
        from..to.max(from + 1)
    };
    for y in 0..nh {
        for x in 0..nw {
            let (mut sum, mut n) = ([0u32; 3], 0);
            for sy in span(y, h, nh) {
                for sx in span(x, w, nw) {
                    let p = &rgb[(sy * w as usize + sx) * 3..];
                    (0..3).for_each(|c| sum[c] += p[c] as u32);
                    n += 1;
                }
            }
            out.extend(sum.map(|s| (s / n) as u8));
        }
    }
    (nw, nh, out)
}

fn encode_png(w: u32, h: u32, rgb: &[u8]) -> Result<Vec<u8>, String> {
    let mut out = Vec::new();
    let mut enc = png::Encoder::new(&mut out, w, h);
    enc.set_color(png::ColorType::Rgb);
    enc.set_depth(png::BitDepth::Eight);
    enc.write_header()
        .and_then(|mut writer| writer.write_image_data(rgb).and_then(|_| writer.finish()))
        .map_err(|e| format!("PNG encoding failed: {e}"))?;
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    fn args(v: Value) -> Args {
        v.as_object().unwrap().clone()
    }
    #[test]
    fn reads_place_id() {
        let reply = "POST https://apis.roblox.com/universes/v1/user/universes/1/places -> 200 OK\n\n{\"placeId\":123456789012345}";
        let v = read_reply(reply, false, PLACE_WRITE).unwrap();
        assert_eq!(v.get("placeId").and_then(number), Some(123456789012345));
    }
    #[test]
    fn says_how_to_get_a_permission() {
        let ask = "\nAsk for it with request_permission_change (permission \"open-cloud:universe.place:write\"): the owner gets an Allow/Deny box.";
        let forbidden = "POST https://apis.roblox.com/x -> 403 Forbidden\nThe token lacks permission for this endpoint. ...\n\n{\"errors\":[{\"code\":0,\"message\":\"Scope not authorized.\"}]}";
        let e = read_reply(forbidden, true, PLACE_WRITE).unwrap_err();
        assert_eq!(e.status, Some(403));
        assert!(e.message.ends_with(ask));
        // what the core says for a scope the owner hasn't granted: no request is sent
        let ungranted = "Could not acquire an Open Cloud access token: Scope 'universe.place:write' has not been granted. Ask the creator to grant the required scope in the Assistant MCP Permissions settings, then retry.";
        assert!(read_reply(ungranted, true, PLACE_WRITE).unwrap_err().message.ends_with(ask));
        let resources = "POST https://apis.roblox.com/x -> 403 Forbidden\n\n{\"errors\":[{\"code\":0,\"message\":\"Resources not authorized.\"}]}";
        let message = read_reply(resources, true, PLACE_WRITE).unwrap_err().message;
        assert!(message.contains("asking again won't help") && message.ends_with(ask));
        let waf = "POST https://apis.roblox.com/x -> 403 Forbidden\n\n{\"code\":9009,\"message\":\"WAF Blocked Request\"}";
        assert!(!read_reply(waf, true, PLACE_WRITE).unwrap_err().message.contains("Ask for it"));
        // an id with those digits is not the block code
        let id = "PATCH https://apis.roblox.com/universes/9009 -> 403 Forbidden\n\n{}";
        assert!(read_reply(id, true, PLACE_WRITE).unwrap_err().message.ends_with(ask));
        let conflict = read_reply("PATCH https://apis.roblox.com/x -> 409 Conflict\n\n{}", false, PLACE_WRITE).unwrap_err();
        assert_eq!(conflict.status, Some(409));
        assert!(!conflict.message.contains("Ask for it"));
    }
    #[test]
    fn builds_update_mask() {
        let (mask, body) = update_mask(&args(json!({"server_size":8,"name":"A","place_id":1}))).unwrap().unwrap();
        assert_eq!(mask, "displayName,serverSize");
        assert_eq!(body, json!({"displayName":"A","serverSize":8}));
        assert_eq!(update_mask(&args(json!({"description":""}))).unwrap().unwrap().0, "description");
        assert!(update_mask(&args(json!({}))).unwrap().is_none());
        assert!(update_mask(&args(json!({"name":" "}))).is_err());
        assert!(update_mask(&args(json!({"server_size":0}))).is_err());
    }
    #[test]
    fn builds_create_request() {
        let r = create_request(&args(json!({"universe_id":5,"template_place_id":9}))).unwrap();
        assert_eq!((r.method, r.endpoint.as_str(), r.scope), ("POST", "/universes/v1/user/universes/5/places", PLACE_WRITE));
        assert_eq!(r.body, Some(json!({"templatePlaceId":9,"anyLatestVersion":true})));
        let r = create_request(&args(json!({"universe_id":5,"template_place_id":9,"copy":"published"}))).unwrap();
        assert_eq!(r.body, Some(json!({"templatePlaceId":9,"anyLatestVersion":false})));
        assert!(create_request(&args(json!({"universe_id":5,"template_place_id":9,"copy":"live"}))).is_err());
    }
    #[test]
    fn builds_restart_request() {
        let r = restart_request(&args(json!({"universe_id":5}))).unwrap();
        assert_eq!((r.method, r.endpoint.as_str(), r.scope), ("POST", "/cloud/v2/universes/5:restartServers", UNIVERSE_WRITE));
        assert_eq!(r.body, Some(json!({})));
        let all = json!({"universe_id":5,"place_ids":[1,2],"close_all_versions":true,"bleed_off_servers":true,"bleed_off_minutes":60});
        assert_eq!(
            restart_request(&args(all)).unwrap().body,
            Some(json!({"placeIds":[1,2],"closeAllVersions":true,"bleedOffServers":true,"bleedOffDurationMinutes":60}))
        );
        for bad in [json!({"place_ids":[]}), json!({"place_ids":["x"]}), json!({"bleed_off_minutes":61}), json!({"close_all_versions":"yes"})] {
            let mut a = args(json!({"universe_id":5}));
            a.extend(args(bad));
            assert!(restart_request(&a).is_err());
        }
        assert!(known_arguments("restart_servers", &json!({"universe_id":5,"placeIds":[1]})).is_err());
    }
    #[test]
    fn shrinks_by_averaging() {
        let (w, h, rgb) = shrink(4, 2, [[0u8; 3], [100; 3], [10; 3], [20; 3]].concat().repeat(2), 2);
        assert_eq!((w, h, rgb), (2, 1, vec![50, 50, 50, 15, 15, 15]));
    }
}
