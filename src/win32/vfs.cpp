#include "win32/win32_common.hpp"
#include "lifted/comm2_decls.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace comm2 {

namespace {

std::mutex g_vfs_mtx;

struct OpenFile {
    FILE*       fp = nullptr;
    std::string path;
    bool        writable = false;
};

struct FindHandle {
    std::vector<fs::directory_entry> matches;
    size_t index = 0;
};

std::unordered_map<uint32_t, OpenFile>   g_files;
std::unordered_map<uint32_t, FindHandle> g_finds;
uint32_t g_next_file_handle = 0x00010000u;
uint32_t g_next_find_handle = 0x00020000u;

// Virtual CWD for GetCurrentDirectoryA / SetCurrentDirectoryA (Windows-style under g_game_dir)
std::string g_virtual_cwd = "C:\\COMM2";

bool iequals_ascii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool wildcard_match_ci(const char* pat, const char* str) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            if (!*pat) return true;
            for (const char* s = str; *s; ++s) {
                if (wildcard_match_ci(pat, s)) return true;
            }
            return false;
        } else if (*pat == '?') {
            if (!*str) return false;
            ++pat; ++str;
        } else {
            if (!*str) return false;
            if (std::tolower(static_cast<unsigned char>(*pat)) !=
                std::tolower(static_cast<unsigned char>(*str))) {
                return false;
            }
            ++pat; ++str;
        }
    }
    return *str == '\0';
}

// Strip virtual CWD prefix (e.g. "C:\COMM2\" or "/sdcard/.../files/") and split into segments
std::vector<std::string> split_normalized_path(const std::string& raw) {
    std::string s = raw;
    std::replace(s.begin(), s.end(), '\\', '/');

    // If path starts with g_game_dir or g_save_dir, strip that prefix to get relative path
    auto strip_prefix_ci = [](std::string& str, const std::string& pref) {
        if (pref.empty()) return false;
        std::string p = pref;
        std::replace(p.begin(), p.end(), '\\', '/');
        while (!p.empty() && p.back() == '/') p.pop_back();
        if (str.size() >= p.size() && iequals_ascii(str.substr(0, p.size()), p)) {
            if (str.size() == p.size() || str[p.size()] == '/') {
                str = str.substr(p.size());
                return true;
            }
        }
        return false;
    };

    if (!strip_prefix_ci(s, g_game_dir) && !strip_prefix_ci(s, g_save_dir)) {
        // Strip virtual drive prefix "C:/" and optional "COMM2/"
        if (s.size() >= 2 && s[1] == ':') s = s.substr(2);
        while (!s.empty() && s.front() == '/') s.erase(s.begin());
        if (s.size() >= 6 && iequals_ascii(s.substr(0, 6), "comm2/")) {
            s = s.substr(6);
        } else if (iequals_ascii(s, "comm2")) {
            s.clear();
        }
    }
    while (!s.empty() && s.front() == '/') s.erase(s.begin());

    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t slash = s.find('/', pos);
        std::string seg = (slash == std::string::npos) ? s.substr(pos) : s.substr(pos, slash - pos);
        if (!seg.empty() && seg != ".") {
            if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(seg);
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return parts;
}

// Directory case-insensitive lookup cache to speed up repeated DATA/ opens
bool resolve_ci_under(const fs::path& root, const std::vector<std::string>& parts, fs::path& out, bool allow_missing_leaf) {
    std::error_code ec;
    fs::path cur = root;
    for (size_t i = 0; i < parts.size(); ++i) {
        const bool is_last = (i + 1 == parts.size());
        fs::path direct = cur / parts[i];
        if (fs::exists(direct, ec)) {
            cur = direct;
            continue;
        }
        bool found = false;
        if (fs::is_directory(cur, ec)) {
            for (const auto& entry : fs::directory_iterator(cur, ec)) {
                std::string name = entry.path().filename().string();
                if (iequals_ascii(name, parts[i])) {
                    cur = entry.path();
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            if (is_last && allow_missing_leaf) {
                cur = cur / parts[i];
                out = cur;
                return true;
            }
            return false;
        }
    }
    out = cur;
    return true;
}

bool is_output_path(const std::vector<std::string>& parts) {
    if (parts.empty()) return false;
    return iequals_ascii(parts[0], "output");
}

#pragma pack(push, 1)
struct GuestWin32FindDataA {
    uint32_t dwFileAttributes;
    uint32_t ftCreationTime[2];
    uint32_t ftLastAccessTime[2];
    uint32_t ftLastWriteTime[2];
    uint32_t nFileSizeHigh;
    uint32_t nFileSizeLow;
    uint32_t dwReserved0;
    uint32_t dwReserved1;
    char     cFileName[260];
    char     cAlternateFileName[14];
    uint16_t _pad;
};
#pragma pack(pop)
static_assert(sizeof(GuestWin32FindDataA) == 320, "WIN32_FIND_DATAA size mismatch");
static_assert(offsetof(GuestWin32FindDataA, cFileName) == 44, "WIN32_FIND_DATAA.cFileName offset mismatch");

void fill_find_data(Cpu& cpu, uint32_t dst_va, const fs::directory_entry& e) {
    GuestWin32FindDataA fd{};
    std::error_code ec;
    bool is_dir = e.is_directory(ec);
    fd.dwFileAttributes = is_dir ? 0x10u : 0x80u;
    if (!is_dir) {
        uint64_t sz = e.file_size(ec);
        fd.nFileSizeHigh = static_cast<uint32_t>(sz >> 32);
        fd.nFileSizeLow  = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
    }
    std::string name = e.path().filename().string();
    std::strncpy(fd.cFileName, name.c_str(), sizeof(fd.cFileName) - 1);
    Guest::ensure_committed(dst_va, sizeof(fd));
    std::memcpy(cpu.mem + dst_va, &fd, sizeof(fd));
}

} // namespace

void vfs_init(const std::string& game_dir, const std::string& save_dir) {
    g_game_dir = game_dir;
    g_save_dir = save_dir.empty() ? game_dir : save_dir;
    std::error_code ec;
    fs::create_directories(fs::path(g_save_dir) / "OUTPUT" / "CAPTURAS", ec);
    C2_LOGI("VFS initialized: game_dir='%s' save_dir='%s'", g_game_dir.c_str(), g_save_dir.c_str());
}

std::string vfs_resolve_read(const std::string& win_path) {
    if (win_path.empty()) return {};
    std::error_code ec;
    // Direct exact path check first (host absolute path)
    if ((win_path[0] == '/' || (win_path.size() > 2 && win_path[1] == ':')) && fs::exists(win_path, ec)) {
        return win_path;
    }
    auto parts = split_normalized_path(win_path);
    if (parts.empty()) return g_game_dir;

    fs::path resolved;
    // OUTPUT\ files check writable save_dir first, then game_dir
    if (is_output_path(parts)) {
        if (resolve_ci_under(fs::path(g_save_dir), parts, resolved, false)) {
            return resolved.string();
        }
        if (g_game_dir != g_save_dir && resolve_ci_under(fs::path(g_game_dir), parts, resolved, false)) {
            return resolved.string();
        }
        return {};
    }
    if (resolve_ci_under(fs::path(g_game_dir), parts, resolved, false)) {
        return resolved.string();
    }
    if (g_save_dir != g_game_dir && resolve_ci_under(fs::path(g_save_dir), parts, resolved, false)) {
        return resolved.string();
    }
    return {};
}

std::string vfs_resolve_write(const std::string& win_path) {
    if (win_path.empty()) return {};
    auto parts = split_normalized_path(win_path);
    if (parts.empty()) return {};
    fs::path base = fs::path(g_save_dir);
    fs::path resolved;
    if (!resolve_ci_under(base, parts, resolved, true)) {
        fs::path cur = base;
        for (size_t i = 0; i + 1 < parts.size(); ++i) cur /= parts[i];
        resolved = cur / parts.back();
    }
    std::error_code ec;
    if (resolved.has_parent_path()) fs::create_directories(resolved.parent_path(), ec);
    return resolved.string();
}

bool vfs_close_handle(uint32_t h) {
    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    auto it = g_files.find(h);
    if (it != g_files.end()) {
        if (it->second.fp) std::fclose(it->second.fp);
        g_files.erase(it);
        return true;
    }
    return false;
}

// -----------------------------------------------------------------------------
// Win32 File I/O Shims
// -----------------------------------------------------------------------------
void win32_CreateFileA(Cpu& cpu) {
    std::string raw_path = read_guest_str(cpu, arg32(cpu, 0));
    uint32_t access = arg32(cpu, 1);
    uint32_t disp   = arg32(cpu, 4);

    bool want_write = (access & 0x40000000u) != 0 || disp == 1 || disp == 2 || disp == 4 || disp == 5;
    std::string host_path;
    const char* mode = "rb";

    if (disp == 2) { // CREATE_ALWAYS
        host_path = vfs_resolve_write(raw_path);
        mode = "w+b";
    } else if (disp == 1) { // CREATE_NEW
        host_path = vfs_resolve_write(raw_path);
        std::error_code ec;
        if (fs::exists(host_path, ec)) {
            g_last_error = 80; // ERROR_FILE_EXISTS
            ret_stdcall(cpu, 7, 0xFFFFFFFFu);
            return;
        }
        mode = "w+b";
    } else if (disp == 4) { // OPEN_ALWAYS
        host_path = vfs_resolve_read(raw_path);
        if (host_path.empty()) {
            host_path = vfs_resolve_write(raw_path);
            mode = "w+b";
        } else {
            mode = want_write ? "r+b" : "rb";
        }
    } else { // OPEN_EXISTING (3) or TRUNCATE_EXISTING (5)
        host_path = vfs_resolve_read(raw_path);
        if (host_path.empty()) {
            g_last_error = 2; // ERROR_FILE_NOT_FOUND
            ret_stdcall(cpu, 7, 0xFFFFFFFFu);
            return;
        }
        if (disp == 5) mode = "w+b";
        else if (want_write) mode = "r+b";
    }

    FILE* fp = std::fopen(host_path.c_str(), mode);
    if (!fp && want_write && disp == 3) {
        fp = std::fopen(host_path.c_str(), "rb");
    }
    if (!fp) {
        g_last_error = 2;
        ret_stdcall(cpu, 7, 0xFFFFFFFFu);
        return;
    }

    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    uint32_t h = g_next_file_handle++;
    g_files[h] = OpenFile{fp, host_path, want_write};
    g_last_error = 0;

    std::string up = raw_path;
    std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c){ return static_cast<char>(std::toupper(c)); });
    if (up.find(".PCK") != std::string::npos || up.find(".Y64") != std::string::npos ||
        up.find("COMM2.CFG") != std::string::npos || up.find("PERFILES") != std::string::npos ||
        up.find(".SAV") != std::string::npos) {
        C2_LOGI("CreateFileA('%s', disp=%u) -> 0x%X ('%s')", raw_path.c_str(), disp, h, host_path.c_str());
    }
    ret_stdcall(cpu, 7, h);
}

void win32_ReadFile(Cpu& cpu) {
    uint32_t h       = arg32(cpu, 0);
    uint32_t buf_va  = arg32(cpu, 1);
    uint32_t to_read = arg32(cpu, 2);
    uint32_t out_va  = arg32(cpu, 3);

    FILE* fp = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vfs_mtx);
        auto it = g_files.find(h);
        if (it != g_files.end()) fp = it->second.fp;
    }
    if (!fp) {
        if (out_va) cpu.wr32(out_va, 0);
        g_last_error = 6;
        ret_stdcall(cpu, 5, 0);
        return;
    }
    Guest::ensure_committed(buf_va, to_read);
    size_t got = std::fread(cpu.mem + buf_va, 1, to_read, fp);
    if (out_va) cpu.wr32(out_va, static_cast<uint32_t>(got));
    ret_stdcall(cpu, 5, 1);
}

void win32_WriteFile(Cpu& cpu) {
    uint32_t h        = arg32(cpu, 0);
    uint32_t buf_va   = arg32(cpu, 1);
    uint32_t to_write = arg32(cpu, 2);
    uint32_t out_va   = arg32(cpu, 3);

    if (h == 0x1001u || h == 0x1002u) {
        if (to_write > 0 && buf_va) {
            std::string msg(reinterpret_cast<const char*>(cpu.mem + buf_va), to_write);
            while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
            if (!msg.empty()) C2_LOGI("[GAME] %s", msg.c_str());
        }
        if (out_va) cpu.wr32(out_va, to_write);
        ret_stdcall(cpu, 5, 1);
        return;
    }

    FILE* fp = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vfs_mtx);
        auto it = g_files.find(h);
        if (it != g_files.end()) fp = it->second.fp;
    }
    if (!fp) {
        if (out_va) cpu.wr32(out_va, 0);
        ret_stdcall(cpu, 5, 0);
        return;
    }
    Guest::ensure_committed(buf_va, to_write);
    size_t wrote = std::fwrite(cpu.mem + buf_va, 1, to_write, fp);
    if (out_va) cpu.wr32(out_va, static_cast<uint32_t>(wrote));
    ret_stdcall(cpu, 5, 1);
}

void win32_SetFilePointer(Cpu& cpu) {
    uint32_t h      = arg32(cpu, 0);
    int32_t  dist   = argi32(cpu, 1);
    uint32_t hi_va  = arg32(cpu, 2);
    uint32_t method = arg32(cpu, 3);

    FILE* fp = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_vfs_mtx);
        auto it = g_files.find(h);
        if (it != g_files.end()) fp = it->second.fp;
    }
    if (!fp) {
        ret_stdcall(cpu, 4, 0xFFFFFFFFu);
        return;
    }
    int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
    int64_t offset = dist;
    if (hi_va) {
        int32_t hi = static_cast<int32_t>(cpu.rd32(hi_va));
        offset = (static_cast<int64_t>(hi) << 32) | static_cast<uint32_t>(dist);
    }
#ifdef _WIN32
    _fseeki64(fp, offset, whence);
    int64_t pos = _ftelli64(fp);
#else
    fseeko(fp, static_cast<off_t>(offset), whence);
    int64_t pos = static_cast<int64_t>(ftello(fp));
#endif
    if (hi_va) cpu.wr32(hi_va, static_cast<uint32_t>(pos >> 32));
    ret_stdcall(cpu, 4, static_cast<uint32_t>(pos & 0xFFFFFFFFu));
}

void win32_SetEndOfFile(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    auto it = g_files.find(h);
    if (it != g_files.end() && it->second.fp) {
        std::fflush(it->second.fp);
        ret_stdcall(cpu, 1, 1);
        return;
    }
    ret_stdcall(cpu, 1, 0);
}

void win32_FlushFileBuffers(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    auto it = g_files.find(h);
    if (it != g_files.end() && it->second.fp) {
        std::fflush(it->second.fp);
    }
    ret_stdcall(cpu, 1, 1);
}

void win32_CopyFileA(Cpu& cpu) {
    std::string src_raw = read_guest_str(cpu, arg32(cpu, 0));
    std::string dst_raw = read_guest_str(cpu, arg32(cpu, 1));
    uint32_t fail_if_exists = arg32(cpu, 2);
    std::string src = vfs_resolve_read(src_raw);
    std::string dst = vfs_resolve_write(dst_raw);
    if (src.empty() || dst.empty()) { ret_stdcall(cpu, 3, 0); return; }
    std::error_code ec;
    auto opt = fail_if_exists ? fs::copy_options::none : fs::copy_options::overwrite_existing;
    bool ok = fs::copy_file(src, dst, opt, ec);
    ret_stdcall(cpu, 3, ok ? 1u : 0u);
}

void win32_CreateDirectoryA(Cpu& cpu) {
    std::string raw = read_guest_str(cpu, arg32(cpu, 0));
    std::string p = vfs_resolve_write(raw);
    std::error_code ec;
    fs::create_directories(p, ec);
    ret_stdcall(cpu, 2, 1);
}

void win32_GetFileAttributesA(Cpu& cpu) {
    std::string raw = read_guest_str(cpu, arg32(cpu, 0));
    std::string p = vfs_resolve_read(raw);
    if (p.empty()) {
        g_last_error = 2;
        ret_stdcall(cpu, 1, 0xFFFFFFFFu);
        return;
    }
    std::error_code ec;
    bool is_dir = fs::is_directory(p, ec);
    ret_stdcall(cpu, 1, is_dir ? 0x10u : 0x80u);
}

void win32_SetFileAttributesA(Cpu& cpu) {
    ret_stdcall(cpu, 2, 1);
}

void win32_FindFirstFileA(Cpu& cpu) {
    std::string raw = read_guest_str(cpu, arg32(cpu, 0));
    uint32_t fd_va = arg32(cpu, 1);

    auto parts = split_normalized_path(raw);
    std::string pattern = parts.empty() ? "*" : parts.back();
    if (!parts.empty()) parts.pop_back();

    FindHandle fh;
    std::vector<std::string> seen_lower;
    auto scan_root = [&](const fs::path& root) {
        fs::path dir_path = root;
        if (!parts.empty()) {
            if (!resolve_ci_under(root, parts, dir_path, false)) return;
        }
        std::error_code ec;
        if (!fs::is_directory(dir_path, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir_path, ec)) {
            std::string name = entry.path().filename().string();
            if (wildcard_match_ci(pattern.c_str(), name.c_str())) {
                std::string lo = name;
                std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
                if (std::find(seen_lower.begin(), seen_lower.end(), lo) == seen_lower.end()) {
                    seen_lower.push_back(lo);
                    fh.matches.push_back(entry);
                }
            }
        }
    };

    scan_root(fs::path(g_save_dir));
    if (g_game_dir != g_save_dir) scan_root(fs::path(g_game_dir));

    if (fh.matches.empty()) {
        g_last_error = 2;
        ret_stdcall(cpu, 2, 0xFFFFFFFFu);
        return;
    }

    fill_find_data(cpu, fd_va, fh.matches[0]);
    fh.index = 1;
    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    uint32_t h = g_next_find_handle++;
    g_finds[h] = std::move(fh);
    ret_stdcall(cpu, 2, h);
}

void win32_FindNextFileA(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0), fd_va = arg32(cpu, 1);
    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    auto it = g_finds.find(h);
    if (it == g_finds.end() || it->second.index >= it->second.matches.size()) {
        g_last_error = 18; // ERROR_NO_MORE_FILES
        ret_stdcall(cpu, 2, 0);
        return;
    }
    fill_find_data(cpu, fd_va, it->second.matches[it->second.index++]);
    ret_stdcall(cpu, 2, 1);
}

void win32_FindClose(Cpu& cpu) {
    uint32_t h = arg32(cpu, 0);
    std::lock_guard<std::mutex> lock(g_vfs_mtx);
    g_finds.erase(h);
    ret_stdcall(cpu, 1, 1);
}

void win32_GetCurrentDirectoryA(Cpu& cpu) {
    uint32_t sz = arg32(cpu, 0), buf = arg32(cpu, 1);
    uint32_t n = write_guest_str(cpu, buf, g_virtual_cwd.c_str(), sz);
    ret_stdcall(cpu, 2, n);
}

void win32_SetCurrentDirectoryA(Cpu& cpu) {
    std::string dir = read_guest_str(cpu, arg32(cpu, 0));
    if (!dir.empty()) {
        if (dir.size() >= 2 && dir[1] == ':') g_virtual_cwd = dir;
        else g_virtual_cwd = "C:\\COMM2\\" + dir;
    }
    ret_stdcall(cpu, 1, 1);
}

void win32_GetFullPathNameA(Cpu& cpu) {
    std::string raw = read_guest_str(cpu, arg32(cpu, 0));
    uint32_t sz = arg32(cpu, 1), buf = arg32(cpu, 2), pfile = arg32(cpu, 3);
    std::string full = raw;
    if (full.size() < 2 || full[1] != ':') {
        full = g_virtual_cwd + "\\" + raw;
    }
    uint32_t n = write_guest_str(cpu, buf, full.c_str(), sz);
    if (pfile && buf) {
        size_t pos = full.find_last_of("\\/");
        uint32_t off = (pos == std::string::npos) ? 0u : static_cast<uint32_t>(pos + 1);
        cpu.wr32(pfile, buf + off);
    }
    ret_stdcall(cpu, 4, n);
}

void win32_GetModuleFileNameA(Cpu& cpu) {
    uint32_t buf = arg32(cpu, 1), sz = arg32(cpu, 2);
    std::string s = g_virtual_cwd + "\\comm2.exe";
    uint32_t n = write_guest_str(cpu, buf, s.c_str(), sz);
    ret_stdcall(cpu, 3, n);
}

void win32_GetDriveTypeA(Cpu& cpu) {
    ret_stdcall(cpu, 1, 3u); // DRIVE_FIXED
}

void win32_FileTimeToLocalFileTime(Cpu& cpu) {
    uint32_t src = arg32(cpu, 0), dst = arg32(cpu, 1);
    if (src && dst) cpu.wr64(dst, cpu.rd64(src));
    ret_stdcall(cpu, 2, 1);
}

void win32_FileTimeToSystemTime(Cpu& cpu) {
    uint32_t dst = arg32(cpu, 1);
    if (dst) {
        Guest::ensure_committed(dst, 16);
        std::memset(cpu.mem + dst, 0, 16);
        cpu.wr16(dst + 0, 2001);
        cpu.wr16(dst + 2, 10);
        cpu.wr16(dst + 6, 2);
    }
    ret_stdcall(cpu, 2, 1);
}

} // namespace comm2
