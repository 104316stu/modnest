//! Reads a program's own icon from its .exe (the PNG icons Windows shows for it), so a game that isn't on
//! Steam can show its real icon from the copy installed on this PC.
use std::path::{Path, PathBuf};

fn u16_at(b: &[u8], o: usize) -> Option<u16> {
    Some(u16::from_le_bytes(b.get(o..o + 2)?.try_into().ok()?))
}
fn u32_at(b: &[u8], o: usize) -> Option<u32> {
    Some(u32::from_le_bytes(b.get(o..o + 4)?.try_into().ok()?))
}

/// The largest PNG icon in a Windows .exe's resources.
pub fn largest_png(exe: &[u8]) -> Option<Vec<u8>> {
    let pe = u32_at(exe, 0x3c)? as usize;
    if exe.get(pe..pe + 4)? != b"PE\0\0" {
        return None;
    }
    let coff = pe + 4;
    let sections = u16_at(exe, coff + 2)? as usize;
    let opt = coff + 20;
    let opt_size = u16_at(exe, coff + 16)? as usize;
    let dirs = match u16_at(exe, opt)? {
        0x20b => opt + 112, // PE32+
        0x10b => opt + 96,  // PE32
        _ => return None,
    };
    let res_rva = u32_at(exe, dirs + 2 * 8)? as usize; // data directory 2: resources
    // Section table: turns addresses in memory (RVAs) into positions in the file.
    let table = opt + opt_size;
    let to_file = |rva: usize| -> Option<usize> {
        (0..sections).find_map(|i| {
            let s = table + i * 40;
            let (vsize, vaddr, raw) = (u32_at(exe, s + 8)? as usize, u32_at(exe, s + 12)? as usize, u32_at(exe, s + 20)? as usize);
            (rva >= vaddr && rva < vaddr + vsize.max(1)).then(|| rva - vaddr + raw)
        })
    };
    let root = to_file(res_rva)?;
    // A resource directory: (id or name, offset), offsets relative to the resource root.
    let entries = |dir: usize| -> Vec<(u32, u32)> {
        let n = u16_at(exe, dir + 12).unwrap_or(0) as usize + u16_at(exe, dir + 14).unwrap_or(0) as usize;
        (0..n.min(4096)).filter_map(|i| Some((u32_at(exe, dir + 16 + i * 8)?, u32_at(exe, dir + 20 + i * 8)?))).collect()
    };
    const RT_ICON: u32 = 3;
    let (_, icons) = entries(root).into_iter().find(|(id, off)| *id == RT_ICON && off & 0x8000_0000 != 0)?;
    let mut best: Option<(u32, Vec<u8>)> = None;
    for (_, by_id) in entries(root + (icons & 0x7fff_ffff) as usize) {
        if by_id & 0x8000_0000 == 0 {
            continue;
        }
        for (_, by_lang) in entries(root + (by_id & 0x7fff_ffff) as usize) {
            if by_lang & 0x8000_0000 != 0 {
                continue;
            }
            let data = root + by_lang as usize;
            let (rva, size) = (u32_at(exe, data)? as usize, u32_at(exe, data + 4)? as usize);
            let at = to_file(rva)?;
            let blob = exe.get(at..at + size)?;
            if blob.starts_with(b"\x89PNG\r\n\x1a\n") {
                let w = u32::from_be_bytes(blob.get(16..20)?.try_into().ok()?);
                if best.as_ref().map(|(bw, _)| w > *bw).unwrap_or(true) {
                    best = Some((w, blob.to_vec()));
                }
            }
        }
    }
    best.map(|(_, b)| b)
}

/// The icon of `exe` as a PNG file (extracted once into a temp folder, again when the exe changes).
pub fn icon_file(exe: &Path) -> Option<PathBuf> {
    let meta = std::fs::metadata(exe).ok()?;
    let stamp = meta.modified().ok()?.duration_since(std::time::UNIX_EPOCH).ok()?.as_secs();
    let name = format!("{}-{}-{stamp}.png", exe.file_stem()?.to_string_lossy(), meta.len());
    let out = std::env::temp_dir().join("modnest-icons").join(name);
    if !out.exists() {
        let png = largest_png(&std::fs::read(exe).ok()?)?;
        std::fs::create_dir_all(out.parent()?).ok()?;
        std::fs::write(&out, png).ok()?;
    }
    Some(out)
}
