# studio-mcp-plus: the front layer

`studio-mcp-plus.exe` sits between Claude and the real server (`studio-mcp-plus-core.bin`, whose source
isn't in this repo). Messages pass through both ways; the layer adds the following.

## Abilities added in 0.4.0

| Ability | What it does | Open Cloud permission |
| --- | --- | --- |
| `update_place` | Changes a place's name, description or server size on the live experience. | `universe.place:write` |
| `experience_info` | Reads the experience's name, visibility and places. | none (Roblox documents these reads as needing no scope) |
| `restart_servers` | Restarts the live game's servers. **Disconnects live players.** | `universe:write` |
| `publish_place` | Saves and publishes the open place, or writes it over another place of the same experience (`save_only` skips publishing). | `asset:write` (Studio permission) |
| `start_studio` | Opens Studio on its start page. Never closes or restarts one. | none |
| `studio_windows` | Lists every Studio window and dialog. | none |
| `studio_screenshot` | Takes a picture of a Studio window or dialog. | none |
| approval box | Shows the server's permission requests as a Windows Yes/No box, for clients (such as Claude Code) that can't. | none |

Screenshots of a minimized Studio (since 0.3.3) still show the 3D world.

## Not possible from here

- Adding a place to an experience: Roblox refuses Studio's access for that call (tested 2 January 2027). Add it in Creator Hub or with File > Publish As > "Add as a new place".

## The approval rule

Nothing in this program may accept on the user's behalf. A permission is allowed only when a person
presses Yes in the box.

- No is preselected. Closing by time-out cancels (3 minutes; `STUDIO_MCP_PLUS_DIALOG_SECONDS` can only
  shorten it, down to 5).
- A Yes within the first second counts as a cancel: it is a key that was already being typed.
- Only plain allow/deny requests are shown. Anything else is cancelled without a box.
- A client that can show the server's approval form itself keeps doing so: the layer stays out of it.

## Building

Run `build.ps1`. It downloads the 0.3.2 release to get the core, builds this program with
`cargo build --release --locked` and puts both in `dist\studio-mcp-plus`. Tests: `cargo test`.
