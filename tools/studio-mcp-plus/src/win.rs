//! Everything that talks to Windows.
use std::os::windows::ffi::OsStrExt;
use std::path::Path;
use std::time::Duration;
use windows_sys::Win32::Foundation::{CloseHandle, HWND, INVALID_HANDLE_VALUE, LPARAM, RECT};
use windows_sys::Win32::Graphics::Gdi::*;
use windows_sys::Win32::Storage::Xps::PrintWindow;
use windows_sys::Win32::System::Diagnostics::ToolHelp::*;
use windows_sys::Win32::System::Threading::*;
use windows_sys::Win32::UI::HiDpi::{SetProcessDpiAwarenessContext, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2};
use windows_sys::Win32::UI::WindowsAndMessaging::*;

const STUDIO: &str = "robloxstudiobeta.exe";
const PW_RENDERFULLCONTENT: u32 = 2;

/// Without this Windows reports scaled sizes and screenshots come out cropped.
pub fn dpi_aware() {
    unsafe { SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) };
}

fn wide(s: &std::ffi::OsStr) -> Vec<u16> {
    s.encode_wide().chain([0]).collect()
}

unsafe extern "system" fn collect(h: HWND, out: LPARAM) -> i32 {
    (*(out as *mut Vec<HWND>)).push(h);
    1
}
fn top_windows() -> Vec<HWND> {
    let mut all: Vec<HWND> = Vec::new();
    unsafe { EnumWindows(Some(collect), &mut all as *mut _ as LPARAM) };
    all
}
fn pid(h: HWND) -> u32 {
    let mut p = 0;
    unsafe { GetWindowThreadProcessId(h, &mut p) };
    p
}
fn is_studio(pid: u32) -> bool {
    unsafe {
        let p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid);
        if p.is_null() {
            return false;
        }
        let (mut buf, mut n) = ([0u16; 1024], 1024u32);
        let ok = QueryFullProcessImageNameW(p, 0, buf.as_mut_ptr(), &mut n);
        CloseHandle(p);
        ok != 0 && String::from_utf16_lossy(&buf[..n as usize]).to_lowercase().ends_with(&format!("\\{STUDIO}"))
    }
}

/// Every running Studio process, with or without windows.
pub fn studio_pids() -> Result<Vec<u32>, String> {
    let mut found = Vec::new();
    unsafe {
        let snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if snap == INVALID_HANDLE_VALUE {
            return Err("Windows would not list the processes.".into());
        }
        let mut e: PROCESSENTRY32W = std::mem::zeroed();
        e.dwSize = std::mem::size_of::<PROCESSENTRY32W>() as u32;
        let mut more = Process32FirstW(snap, &mut e);
        while more != 0 {
            let end = e.szExeFile.iter().position(|c| *c == 0).unwrap_or(e.szExeFile.len());
            if String::from_utf16_lossy(&e.szExeFile[..end]).to_lowercase() == STUDIO {
                found.push(e.th32ProcessID);
            }
            more = Process32NextW(snap, &mut e);
        }
        CloseHandle(snap);
    }
    Ok(found)
}

// ---- minimized windows, for screenshots ----

/// A window we un-minimized, and how it was before.
pub struct Raised {
    hwnd: isize,
    before: WINDOWPLACEMENT,
}

fn minimized() -> Vec<HWND> {
    let mut all = top_windows();
    all.retain(|&h| unsafe { IsWindowVisible(h) != 0 && IsIconic(h) != 0 && GetWindow(h, GW_OWNER).is_null() } && is_studio(pid(h)));
    all
}
pub fn minimized_pids() -> Vec<u32> {
    minimized().into_iter().map(pid).collect()
}

/// Puts a minimized window back, behind the others and without focus.
fn raise(h: HWND) -> Option<Raised> {
    unsafe {
        let mut before: WINDOWPLACEMENT = std::mem::zeroed();
        before.length = std::mem::size_of::<WINDOWPLACEMENT>() as u32;
        if GetWindowPlacement(h, &mut before) == 0 {
            return None;
        }
        ShowWindowAsync(h, SW_SHOWNOACTIVATE);
        SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        Some(Raised { hwnd: h as isize, before })
    }
}
pub fn raise_all() -> Vec<Raised> {
    minimized().into_iter().filter_map(raise).collect()
}
pub fn raise_if_minimized(hwnd: isize) -> Option<Raised> {
    let h = hwnd as HWND;
    if unsafe { IsIconic(h) } == 0 {
        return None;
    }
    raise(h)
}
pub fn lower(mut r: Raised) {
    let h = r.hwnd as HWND;
    unsafe {
        // leave it alone if the user is using it, or already minimized or closed it
        if IsWindow(h) == 0 || IsIconic(h) != 0 || pid(GetForegroundWindow()) == pid(h) {
            return;
        }
        r.before.showCmd = SW_SHOWMINNOACTIVE as u32;
        r.before.flags |= WPF_ASYNCWINDOWPLACEMENT;
        SetWindowPlacement(h, &r.before);
    }
}

// ---- looking at windows ----

pub struct Window {
    pub pid: u32,
    pub hwnd: isize,
    pub title: String,
    pub class: String,
    pub visible: bool,
    pub minimized: bool,
    pub foreground: bool,
    /// left, top, right, bottom
    pub rect: [i32; 4],
    pub owner: isize,
}

/// Every top-level window of every Studio process, dialogs included.
pub fn studio_windows() -> Vec<Window> {
    let front = unsafe { GetForegroundWindow() };
    let mut studios = std::collections::HashMap::new();
    top_windows()
        .into_iter()
        .filter_map(|h| {
            let p = pid(h);
            if !*studios.entry(p).or_insert_with(|| is_studio(p)) {
                return None;
            }
            unsafe {
                let mut title = [0u16; 512];
                let t = GetWindowTextW(h, title.as_mut_ptr(), title.len() as i32).max(0) as usize;
                let mut class = [0u16; 256];
                let c = GetClassNameW(h, class.as_mut_ptr(), class.len() as i32).max(0) as usize;
                let mut r: RECT = std::mem::zeroed();
                GetWindowRect(h, &mut r);
                Some(Window {
                    pid: p,
                    hwnd: h as isize,
                    title: String::from_utf16_lossy(&title[..t]),
                    class: String::from_utf16_lossy(&class[..c]),
                    visible: IsWindowVisible(h) != 0,
                    minimized: IsIconic(h) != 0,
                    foreground: h == front,
                    rect: [r.left, r.top, r.right, r.bottom],
                    owner: GetWindow(h, GW_OWNER) as isize,
                })
            }
        })
        .collect()
}

/// (width, height, RGB bytes) of a window as it draws itself, even if covered or off-screen.
pub fn capture(hwnd: isize) -> Result<(u32, u32, Vec<u8>), String> {
    let h = hwnd as HWND;
    unsafe {
        if IsHungAppWindow(h) != 0 {
            return Err("That Studio window is not responding.".into());
        }
        let mut r: RECT = std::mem::zeroed();
        if GetWindowRect(h, &mut r) == 0 {
            return Err("That window is gone.".into());
        }
        let (w, height) = (r.right - r.left, r.bottom - r.top);
        if w <= 0 || height <= 0 || w > 16384 || height > 16384 {
            return Err(format!("That window has no picture to take ({w} x {height})."));
        }
        let mut info: BITMAPINFO = std::mem::zeroed();
        info.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -height; // top row first
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        let dc = CreateCompatibleDC(std::ptr::null_mut());
        let mut bits = std::ptr::null_mut();
        let bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &mut bits, std::ptr::null_mut(), 0);
        if bitmap.is_null() {
            DeleteDC(dc);
            return Err("Windows would not make a bitmap for the screenshot.".into());
        }
        let old = SelectObject(dc, bitmap);
        let ok = PrintWindow(h, dc, PW_RENDERFULLCONTENT);
        GdiFlush();
        let bgra = std::slice::from_raw_parts(bits as *const u8, w as usize * height as usize * 4);
        let rgb = bgra.chunks_exact(4).flat_map(|p| [p[2], p[1], p[0]]).collect();
        SelectObject(dc, old);
        DeleteObject(bitmap);
        DeleteDC(dc);
        if ok == 0 {
            return Err("Windows could not capture that window.".into());
        }
        Ok((w as u32, height as u32, rgb))
    }
}

// ---- starting Studio ----

/// Starts a program on its own: it gets none of our handles and outlives us. Returns its PID.
pub fn start_detached(exe: &Path, minimized: bool) -> Result<u32, String> {
    let app = wide(exe.as_os_str());
    unsafe {
        let mut si: STARTUPINFOW = std::mem::zeroed();
        si.cb = std::mem::size_of::<STARTUPINFOW>() as u32;
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = if minimized { SW_SHOWMINNOACTIVE } else { SW_SHOWNORMAL } as u16;
        let mut pi: PROCESS_INFORMATION = std::mem::zeroed();
        let base = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
        // break away from the job we may be in, if it lets us, so closing Claude leaves Studio open
        for flags in [base | CREATE_BREAKAWAY_FROM_JOB, base] {
            let ok = CreateProcessW(app.as_ptr(), std::ptr::null_mut(), std::ptr::null(), std::ptr::null(), 0, flags, std::ptr::null(), std::ptr::null(), &si, &mut pi);
            if ok != 0 {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return Ok(pi.dwProcessId);
            }
        }
    }
    Err(format!("Windows would not start Studio: {}", std::io::Error::last_os_error()))
}

/// Minimizes a Studio's main window without taking focus: Studio ignores the wish it was started with.
/// True once it is minimized.
pub fn minimize(process: u32) -> bool {
    let main = || top_windows().into_iter().filter(move |&h| pid(h) == process && unsafe { IsWindowVisible(h) != 0 && GetWindow(h, GW_OWNER).is_null() });
    main().for_each(|h| unsafe {
        ShowWindowAsync(h, SW_SHOWMINNOACTIVE);
    });
    std::thread::sleep(Duration::from_millis(500));
    let mut any = false;
    main().all(|h| {
        any = true;
        unsafe { IsIconic(h) != 0 }
    }) && any
}

// ---- the approval box ----

#[derive(Clone, Copy, Debug)]
pub enum Button {
    Yes,
    No,
    /// timed out, or the box could not be shown
    Neither,
}

#[link(name = "user32")]
extern "system" {
    fn MessageBoxTimeoutW(hwnd: HWND, text: *const u16, caption: *const u16, kind: u32, language: u16, milliseconds: u32) -> i32;
}

/// A Yes/No box on top of everything, No preselected.
pub fn ask(title: &str, text: &str, timeout: Duration) -> Button {
    let (title, text) = (wide(title.as_ref()), wide(text.as_ref()));
    let kind = MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SYSTEMMODAL | MB_SETFOREGROUND | MB_TOPMOST;
    match unsafe { MessageBoxTimeoutW(std::ptr::null_mut(), text.as_ptr(), title.as_ptr(), kind, 0, timeout.as_millis() as u32) } {
        IDYES => Button::Yes,
        IDNO => Button::No,
        _ => Button::Neither,
    }
}
