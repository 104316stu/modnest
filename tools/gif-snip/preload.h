// Keeps the Snipping Tool's program files in memory, so it opens quickly even right after logging in.
// It quits every time it's closed and loads about 50 MB again on the next use; when Windows has dropped those
// files from memory (after a restart, or when RAM is short) that has to come from disk. The files are only
// placed in Windows' standby cache: that memory stays available to any program that needs it.
#pragma once
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define PSAPI_VERSION 2
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <string>
#include <vector>

namespace preload {

constexpr wchar_t KEY[] = L"Software\\GIF Snip";
constexpr wchar_t VALUE[] = L"SnippingToolFiles";
constexpr DWORD EVERY = 5 * 60 * 1000;

inline bool exists(const std::wstring &f) { return GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES; }

// The installed Snipping Tool's program folder. The Store keeps it in the registry; it changes with each update.
inline std::wstring programFolder() {
    static constexpr wchar_t PACKAGES[] = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages";
    std::wstring best;
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, PACKAGES, 0, KEY_READ, &key)) return best;
    wchar_t name[256];
    DWORD n = 256;
    for (DWORD i = 0; !RegEnumKeyExW(key, i, name, &n, nullptr, nullptr, nullptr, nullptr); i++, n = 256) {
        const std::wstring s = name;
        if (!s.starts_with(L"Microsoft.ScreenSketch_") || !s.ends_with(L"__8wekyb3d8bbwe")) continue;
        wchar_t root[1024];
        DWORD size = sizeof root;
        if (RegGetValueW(key, name, L"PackageRootFolder", RRF_RT_REG_SZ, nullptr, root, &size)) continue;
        if (const std::wstring dir = std::wstring(root) + L"\\SnippingTool\\"; exists(dir + L"SnippingTool.exe")) best = dir;
    }
    RegCloseKey(key);
    return best;
}

// Remembers which Store files a running Snipping Tool really uses, its shared libraries included.
inline void learn(DWORD pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!p) return;
    std::vector<HMODULE> mods(1024);
    DWORD bytes = 0;
    std::wstring list;
    if (EnumProcessModulesEx(p, mods.data(), DWORD(mods.size() * sizeof(HMODULE)), &bytes, LIST_MODULES_ALL)) {
        mods.resize(std::min<size_t>(mods.size(), bytes / sizeof(HMODULE)));
        wchar_t path[1024];
        for (HMODULE m : mods)
            if (GetModuleFileNameExW(p, m, path, 1024) && wcsstr(path, L"\\WindowsApps\\")) (list += path) += L'\0';
    }
    CloseHandle(p);
    if (list.empty()) return;
    list += L'\0';
    RegSetKeyValueW(HKEY_CURRENT_USER, KEY, VALUE, REG_MULTI_SZ, list.data(), DWORD(list.size() * sizeof(wchar_t)));
}

inline std::vector<std::wstring> files() {
    std::vector<std::wstring> out;
    const std::wstring dir = programFolder();
    if (dir.empty()) return out;
    DWORD size = 0;
    if (!RegGetValueW(HKEY_CURRENT_USER, KEY, VALUE, RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &size)) {
        std::vector<wchar_t> b(size / sizeof(wchar_t) + 2);
        bool current = false;
        if (!RegGetValueW(HKEY_CURRENT_USER, KEY, VALUE, RRF_RT_REG_MULTI_SZ, nullptr, b.data(), &size))
            for (const wchar_t *p = b.data(); *p; p += wcslen(p) + 1) {
                out.push_back(p);
                current |= !_wcsnicmp(p, dir.c_str(), dir.size());
            }
        if (current) return out;
        out.clear();   // the Snipping Tool was updated since; use its folder until it's been opened again
    }
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((dir + L"*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring n = f.cFileName;
        if (n.ends_with(L".dll") || n.ends_with(L".exe")) out.push_back(dir + n);
    } while (FindNextFileW(h, &f));
    FindClose(h);
    return out;
}

// Asks Windows to bring one program file into memory, mapped the way the program loader maps it (plain
// file reads are cached separately and wouldn't help). Nothing in it runs. Returns the bytes covered.
inline size_t load(const std::wstring &path) {
    size_t total = 0;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 0;
    if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr)) {
        if (void *view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) {
            MEMORY_BASIC_INFORMATION q;
            std::vector<WIN32_MEMORY_RANGE_ENTRY> parts;
            for (char *a = static_cast<char *>(view); VirtualQuery(a, &q, sizeof q) && q.AllocationBase == view; a += q.RegionSize)
                if (q.State == MEM_COMMIT) { parts.push_back({q.BaseAddress, q.RegionSize}); total += q.RegionSize; }
            if (parts.empty() || !PrefetchVirtualMemory(GetCurrentProcess(), parts.size(), parts.data(), 0)) total = 0;
            UnmapViewOfFile(view);
        }
        CloseHandle(m);
    }
    CloseHandle(f);
    return total;
}

inline void forget() { RegDeleteTreeW(HKEY_CURRENT_USER, KEY); }

// Runs for as long as the app does. `again` wakes it early (after sleep).
inline void keep(HANDLE again) {
    for (;;) {
        for (auto &f : files()) load(f);
        WaitForSingleObject(again, EVERY);
    }
}

}   // namespace preload
